// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The wait / token pass (design 6.3) and its checker.
 *
 * Model (what the hardware-passed kernels write; ISA reference 1.4, hardware fact):
 *  - a producer sets a token number t in the flags word, bits 20..23 (rld: 1..7, one per read;
 *    lddev: 8 = 0x800000). A consumer waits with the bit 23 + t of ITS flags word
 *    (token 1: 0x1000000, token 2: 0x2000000, ... token 8: 0x80000000).
 *  - the first instruction that reads a register written by a pending producer waits for that
 *    token, and afterwards every producer of that token counts as retired (g3_ld_imm: one wait
 *    covers a batch of loads). The last load of a batch carries bit 37 (0x2000000000), as in the
 *    kernels g3_ld_imm / g3_buf8 (first 0x1800000, middle 0x800000, last 0x2000800000).
 *  - `end` waits for everything that is pending. S2: a push (op602) takes the pending tokens 1 and 8 into its own wait
 *    field (hardware kernels have op602 with 0x1000000 and 0x80000000); everything else that is control flow
 *    (603, 597, 598, 599, 478, 482, 595) has never carried a wait bit in a hardware kernel, so nothing may be
 *    pending there: that is an error (a token produced inside a scope must be consumed inside it). The state runs
 *    through the blocks in layout order: after a push nothing is pending, so sibling scopes do not interact.
 *  - rld tokens rotate through 1..7 (skipping tokens that still have a pending producer), so the
 *    second rld of a kernel gets token 2 (kernel g5_sr_tid_x).
 * The pass expects operand-1 words that hold only the base flags of the table.
 */
#include <stdlib.h>
#include <string.h>
#include "agx3_ir.h"

#define TOK_LOAD 8
#define WAIT_BIT(t) (1ull << (23 + (t)))
#define LAST_BIT (1ull << 37)
#define MAXPEND 64

/* S6: bit 37 marks the last lddev of a waited batch (kernels g3_ld_imm / g3_buf8). The proven stack reload (ktabx kernel 223) is a token-8 producer WITHOUT it,
 * so a reload never carries or needs the bit: it goes to the last non-reload producer of the batch (none: no bit). Whether the hardware needs it for a mixed batch is
 * unknown (docs/BACKEND.md S6, "open"). */
static struct agx3_instr *last_bit_holder(struct agx3_instr *const *p, unsigned n)
{
   for (unsigned q = n; q-- > 0;)
      if (p[q]->id != 14982)
         return p[q];
   return NULL;
}

struct pend {
   struct agx3_instr *p[MAXPEND];
   unsigned vreg[MAXPEND];
   unsigned tup[MAXPEND][4];      /* listing mode: every register of a tuple destination */
   unsigned ntup[MAXPEND];
   unsigned n;
};

struct rcb {
   unsigned reads[AGX3_MAX_OPS * 4], nreads;
   unsigned dst[AGX3_MAX_OPS], ndst;
   unsigned dtup[AGX3_MAX_OPS][4], dn[AGX3_MAX_OPS];
   bool phys;
};

static void rcb_cb(struct agx3_instr *i, unsigned opi, bool is_dst, bool is_data, void *p)
{
   (void)is_data;
   struct rcb *r = p;
   const struct agx3_op *o = &i->ops[opi];
   if (is_dst) {
      r->dn[r->ndst] = 0;
      if (r->phys)
         for (unsigned j = 0; j < (o->ntup ? o->ntup : 1) && j < 4; j++)
            r->dtup[r->ndst][r->dn[r->ndst]++] = o->v + o->off + j;
      r->dst[r->ndst++] = o->v;
   } else if (r->phys) {
      for (unsigned j = 0; j < (o->ntup ? o->ntup : 1) && j < 4; j++)
         r->reads[r->nreads++] = o->v + o->off + j;
   } else
      r->reads[r->nreads++] = o->v;
}

static bool is_cf(unsigned id)
{
   return id == 602 || id == 706;      /* the ids that flush pending tokens into their wait field */
}

/* ids at which nothing may be pending (no hardware precedent for wait bits there) */
static bool is_cf_nowait(unsigned id)
{
   return id == 603 || id == 597 || id == 598 || id == 599 || id == 593 || id == 478 || id == 482 || id == 595;
}

static bool flushable(unsigned id, unsigned t)
{
   return id == 706 || t == 1 || t == TOK_LOAD;
}

/* fix pass 1 (--precedent=strict): a push never takes the token-8 wait into its own wait field (op602 #0x80000000 is in no passed kernel; the only push with a wait word that a
 * passed kernel has is `op602 #0x1000000`, token 1). The wait goes onto a proven carrier in front of the push: `op11079 Rx, #0, #0, Rx` (a copy of the destination of a pending
 * device load onto itself; op11079 carries the token-8 wait bit in passed kernels, e.g. g3_ld64) which reads the pending result and so takes the wait by the ordinary rule. */
/* --precedent=replay (analysis result E19.1): `op602 #0x80000000, FLAG0, #n` is proven in Apple's replay kernels (rp2t_loop_guard2, rp2r_rt_isect), so a push with a FLAG0 condition takes the token-8 wait itself and needs no carrier;
 * the FLAGTRUE (loop) push with a wait word is not named by the answer and keeps the carrier. */
static bool carrier_for(struct pend *pd, struct agx3_op *dst)
{
   for (unsigned q = pd->n; q-- > 0;) {
      struct agx3_instr *p = pd->p[q];
      if (p->id == 14982)
         continue;
      for (unsigned k = 0; k < p->nops; k++)
         if (p->ops[k].kind == OPK_DST) {
            if (p->ops[k].half || p->ops[k].off || p->ops[k].ntup)
               break;
            *dst = p->ops[k];
            return true;
         }
   }
   return false;
}

/* section 14: the carrier for an instruction whose wait field is narrower (op12636 encodes the wait on token 1 only): any pending producer of the token, a half or a tuple destination as
 * the whole first register (`op11079 Rx, #0, #0, Rx` reads the pending half / member and so waits; it rewrites Rx with its own value) */
static bool carrier_any(struct pend *pd, struct agx3_op *dst)
{
   for (unsigned q = pd->n; q-- > 0;) {
      struct agx3_instr *p = pd->p[q];
      if (p->id == 14982)
         continue;
      for (unsigned k = 0; k < p->nops; k++)
         if (p->ops[k].kind == OPK_DST) {
            if (p->ops[k].off)
               break;
            *dst = p->ops[k];
            dst->half = 0;
            dst->ntup = 0;
            return true;
         }
   }
   return false;
}

/* E1 (CAPTURE-G-COMPILER.md section 10): uniform staging. `copy U<n>/4 <- R` (op612) produces a token for the uniform word (key UKEY(n)); the texture instruction that reads the window
 * waits for it with its flags word (oracle k1: `copy U0 ... #0x1100000`, `op16349 ..., #0x201100000`). All staging copies pending at once share one token, all texture results pending at once
 * share one token (k8, k11); the last texture instruction of a waited batch carries bit 33 (as lddev carries bit 37); the result token is repeated in the last operand (#token | 0x10). */
#define UKEY(n) (0x40000000u + (n))
#define TEX_LAST_BIT (1ull << 33)
static bool is_tex_producer(unsigned id) { return id == 16257 || id == 16349 || id == 16413 || id == 16445 || id == 15677 || id == 15693 || id == 15581 || id == 15597 || id == 16461; }   /* 15693: the sample with a 16-bit uniform bias operand (section 19) */
/* operand index of the coordinate window / of the result-token repeat: 11 / 12 (13 operands), 12 / 13 for op15693 (14 operands: the bias half U<n>/2 is operand 3) */
static int tex_win(const struct agx3_instr *i) { return (i->id == 15693 || i->id == 15597 || i->id == 16461 || i->id == 16257) ? (i->nops == 14 ? 12 : -1) : i->nops == 13 ? 11 : -1; }
static bool is_ustage(const struct agx3_instr *i) { return ((i->id == 612 && i->nops == 5) || (i->id == 14741 && i->nops == 8) || (i->id == 14745 && i->nops == 9) || (i->id == 14746 && i->nops == 10) || (i->id == 1574 && i->nops == 8)) && i->ops[0].kind == OPK_UNI; }
/* the staged window an instruction reads: (first word, words) */
static bool uwindow(const struct agx3_instr *i, unsigned *u, unsigned *n)
{
   int tw = tex_win(i);
   const struct agx3_op *o = is_tex_producer(i->id) && tw >= 0 ? &i->ops[tw] : i->id == 11840 && i->nops == 10 ? &i->ops[5] : (i->id == 14347 || i->id == 622) && i->nops == 3 ? &i->ops[1] : NULL;   /* 14347: cmsk of the discard frame (INTEGRATION.md 015); 622: depthf U0/8 (section 19) */
   if (!o || o->kind != OPK_UNI)
      return false;
   *u = o->v;
   *n = (unsigned)(o->imm / 4);
   return true;
}
static unsigned rotate_tok(unsigned *next_tok, struct pend *pend)
{
   for (unsigned tries = 0; tries < 7; tries++) {
      unsigned t = *next_tok;
      *next_tok = *next_tok % 7 + 1;
      if (!pend[t].n)
         return t;
   }
   return 0;
}

/* Compute texture kernels (INTEGRATION.md 015): a staging copy / texture instruction takes the LOWEST token that is free once its own waits are applied, Apple's choice in every oracle
 * compute program (cstexread_cs: `copy U0/4 #0x1100000` waits on token 1 and produces token 1, `copy U1/4 #0x2100000`, `op16445 #0x201100000`, the store waits on token 1; FXAAPass2H2CS
 * re-uses 1 / 2 the same way).  The rld tokens keep the rotation (rld X / Y = tokens 1 / 2 in both). */
static unsigned lowest_tok(const struct pend *pend)
{
   for (unsigned t = 1; t <= 7; t++)
      if (!pend[t].n)
         return t;
   return 0;
}


/* S5B-W2 LOOPSTW (opt-in bit): the staging window of an image store (op11840, U<w>/32) is read by the store after it issues.  A loop that stores re-stages the same window in the next iteration
 * (agx3_isel: window 8 * (nimgst % 4), one store site = one window), and nothing waits for the store's read of it: the first store of the first iteration lands with the data of the
 * following iteration's copies, or never (test_cs_uav_store cs_1_thread: texel (0,0) of 4096 reads 0; probe3 w1 / w4 / w5 / w7: the first store of every thread).  Apple's loops wait for token 1
 * at the loop's break test (`op599 #0x1000000, FLAG1, #2` in the oracle's cs_1_thread) and at the push (`op602 #0x1000000`).  Hardware (M5, package 200 + shader override of the compiled
 * program): the break test alone passes (cs_uav_store 3 -> 0), the push alone does not.  So: every break test (op599 / op598) at the own level of a loop that contains a store (at any depth)
 * waits for the token the store repeats in its last-but-one operand. */
static void loop_store_waits(struct agx3_func *f)
{
   unsigned n = 0;
   for (unsigned b = 0; b < f->nblocks; b++)
      n += f->blocks[b].n;
   struct agx3_instr **L = malloc((n + 1) * sizeof *L);
   if (!L)
      return;
   n = 0;
   for (unsigned b = 0; b < f->nblocks; b++)
      for (unsigned k = 0; k < f->blocks[b].n; k++)
         L[n++] = &f->blocks[b].ins[k];
   for (unsigned e = 0; e < n; e++) {                       /* every back edge: op478 #0, @Lk */
      if (L[e]->id != 478 || L[e]->nops < 2 || L[e]->ops[1].kind != OPK_LABEL)
         continue;
      unsigned lab = (unsigned)L[e]->ops[1].v, s = n;
      for (unsigned k = 0; k < e; k++)
         if (L[k]->id == AGX3_ID_LABEL && L[k]->ops[0].v == lab) {
            s = k;
            break;
         }
      if (s == n)
         continue;
      uint64_t tokbits = 0;
      for (unsigned k = s; k < e; k++)
         if (L[k]->id == 11840 && L[k]->nops == 10) {
            unsigned t = (unsigned)(L[k]->ops[6].imm >> 20 & 0xf);
            if (t >= 1 && t <= 7)
               tokbits |= WAIT_BIT(t);
         }
      if (!tokbits)
         continue;
      unsigned depth = 0;                                    /* nested loops inside [s, e): their breaks belong to them */
      for (unsigned k = s; k < e; k++) {
         if (L[k]->id == 602 && L[k]->ops[1].v == AGX3_FLAGTRUE)
            depth++;
         else if (L[k]->id == 478 && depth)
            depth--;
         else if (!depth && (L[k]->id == 599 || L[k]->id == 598))
            L[k]->ops[0].imm |= tokbits;
      }
   }
   free(L);
}

bool agx3_waits(struct agx3_func *f, char *err, size_t errsz)
{
   unsigned next_tok = 1, ust_tok = 0, tex_tok = 0;
   struct pend pend[9];
   memset(pend, 0, sizeof(pend));
   for (unsigned b = 0; b < f->nblocks; b++) {
      struct agx3_block *blk = &f->blocks[b];
      if (!agx3_opts.precedent_off) {                      /* room for the carriers (one per push at most) */
         unsigned need = blk->n + 1;
         for (unsigned k = 0; k < blk->n; k++) {
            need += (is_ustage(&blk->ins[k]) || is_tex_producer(blk->ins[k].id)) * (f->tex8 & AGX3_TEX8_LOADSWAIT ? 2u : 1u);      /* P9HANG.md round 2: a carrier in front of a staging copy / sample (P9DWM.md: two with LOADSWAIT) */
            need += (blk->ins[k].id == 14203 || blk->ins[k].id == 14209 || blk->ins[k].id == 17333 || blk->ins[k].id == 17342 || blk->ins[k].id == 17360) + 8u * (blk->ins[k].id == 12636 || blk->ins[k].id == 12668 || blk->ins[k].id == 12669 || blk->ins[k].id == 10962 || blk->ins[k].id == 10915 || blk->ins[k].id == 10966 || blk->ins[k].id == 10967 || blk->ins[k].id == 602);
         }
         if (blk->cap < need) {
            blk->cap = need + 8;
            blk->ins = realloc(blk->ins, blk->cap * sizeof(*blk->ins));
         }
      }
      for (unsigned k = 0; k < f->blocks[b].n; k++) {
         struct agx3_instr *i = &f->blocks[b].ins[k];
         struct agx3_op cdst;
         if (i->id == 602 && !agx3_opts.precedent_off && !(agx3_opts.precedent_replay && i->ops[1].v != AGX3_FLAGTRUE) && pend[TOK_LOAD].n && carrier_for(&pend[TOK_LOAD], &cdst)) {
            memmove(&blk->ins[k + 1], &blk->ins[k], (blk->n - k) * sizeof(*blk->ins));
            blk->n++;
            struct agx3_instr *c = &blk->ins[k];
            memset(c, 0, sizeof(*c));
            c->id = 11079;
            c->nops = 5;
            c->ops[0] = cdst;
            c->ops[1] = (struct agx3_op){.kind = OPK_IMM, .imm = 0};
            c->ops[2] = (struct agx3_op){.kind = OPK_IMM, .imm = 0};
            c->ops[3] = cdst;
            c->ops[3].kind = OPK_SRC;
            c->ops[4] = (struct agx3_op){.kind = OPK_IMM, .imm = 0x10};      /* the instruction rewrites the register it reads: the read carries #0x10 (convention of the S4 tests), the write keeps the value */
            i = c;
         }
         if ((i->id == 14203 || i->id == 14209 || i->id == 17333 || i->id == 17342 || i->id == 17360) && blk->n < blk->cap) {     /* section 15: op14209 (the based form) and the device stores the same (two waits on op17360 encode as none: roundtrip of the array Load) */
            /* the threadgroup store `op14203 R, #flags, ..., R<i>L` keeps only ONE wait token in the forms the encoder produces (two waits, e.g. tokens 1 + 5 of AverageLuma, give the
             * 10-byte form without any wait: decoded as #0x0). Every further pending token it reads goes onto a carrier in front of it (`op11079 Rx, #0, #0, Rx`: as for a push) */
            struct rcb r0;
            memset(&r0, 0, sizeof r0);
            agx3_foreach_reg(i, rcb_cb, &r0);
            unsigned nt = 0, tc = 0;
            struct agx3_op cdst;
            for (unsigned t = 1; t <= 8; t++) {
               bool rd = false;
               for (unsigned q = 0; q < pend[t].n && !rd; q++)
                  for (unsigned e = 0; e < r0.nreads; e++)
                     if (r0.reads[e] == pend[t].vreg[q])
                        rd = true;
               if (!rd)
                  continue;
               nt++;
               if (!tc && (carrier_for(&pend[t], &cdst) || carrier_any(&pend[t], &cdst)))     /* section 15: a tuple producer (a load read directly after the copy propagation) carries too */
                  tc = t;
            }
            if (nt > 1 && tc) {
               memmove(&blk->ins[k + 1], &blk->ins[k], (blk->n - k) * sizeof(*blk->ins));
               blk->n++;
               struct agx3_instr *c = &blk->ins[k];
               memset(c, 0, sizeof(*c));
               c->id = 11079;
               c->nops = 5;
               c->ops[0] = cdst;
               c->ops[1] = (struct agx3_op){.kind = OPK_IMM, .imm = 0};
               c->ops[2] = (struct agx3_op){.kind = OPK_IMM, .imm = 0};
               c->ops[3] = cdst;
               c->ops[3].kind = OPK_SRC;
               c->ops[4] = (struct agx3_op){.kind = OPK_IMM, .imm = 0x10};
               i = c;
            } else if (nt > 1) {
               snprintf(err, errsz, "block %u instr %u (op%u): two pending tokens and no carrier (the store encodes one wait)", b, k, i->id);
               return false;
            }
         }
         if (i->id == 12636 || i->id == 12668 || i->id == 12669 || i->id == 10962 || i->id == 10915 || i->id == 10966 || i->id == 10967 || (i->id == 602 && !agx3_opts.precedent_off)) {
            /* section 14: op12636 encodes the wait on token 1 only (capg_rows_tga.tsv): every other pending token it reads goes onto a carrier in front of it */
            struct rcb r0;
            memset(&r0, 0, sizeof r0);
            agx3_foreach_reg(i, rcb_cb, &r0);
            /* section 14: a push takes the waits of tokens 1 and 8 only (flushable); any other token still pending there (a thread-id read kept for a later address) goes onto the same
             * carrier instead of refusing the program */
            for (unsigned t = i->id == 12668 || i->id == 12669 || i->id == 10962 || i->id == 10915 || i->id == 10966 || i->id == 10967 ? 1 : 2; t <= 8; t++) {      /* section 17: op12668 has no row with a wait: every token it reads goes onto a carrier */
               if (i->id == 602 && (t == TOK_LOAD || !pend[t].n))
                  continue;
               if ((i->id == 10966 || i->id == 10967) && t < 5)      /* UAVATOM1: the flag word of op10966 / op10967 carries the waits of tokens 1..4 (bits 24..27, capg_rows_csimgatom.tsv); the waits of tokens 5..8 (bits 28..31) are dropped by the encoder: they go onto a carrier */
                  continue;
               if ((i->id == 10962 || i->id == 10915) && !(t == 3 || (t >= 5 && t <= 7)))      /* GG5A: the encoder carries the waits of tokens 1 / 2 / 4 / 8 itself, the others go onto a carrier */
                  continue;
               bool rd = i->id == 602;
               for (unsigned q = 0; q < pend[t].n && !rd; q++)
                  for (unsigned e = 0; e < r0.nreads; e++)
                     if (r0.reads[e] == pend[t].vreg[q])
                        rd = true;
               struct agx3_op cdst;
               if (!rd)
                  continue;
               if (!carrier_any(&pend[t], &cdst) || blk->n >= blk->cap) {
                  snprintf(err, errsz, "block %u instr %u (op%u): token %u pending and no carrier (op12636 encodes the wait on token 1 only, op602 the waits on tokens 1 and 8)", b, k, i->id, t);
                  return false;
               }
               memmove(&blk->ins[k + 1], &blk->ins[k], (blk->n - k) * sizeof(*blk->ins));
               blk->n++;
               struct agx3_instr *c = &blk->ins[k];
               memset(c, 0, sizeof(*c));
               c->id = 11079;
               c->nops = 5;
               c->ops[0] = cdst;
               c->ops[1] = (struct agx3_op){.kind = OPK_IMM, .imm = 0};
               c->ops[2] = (struct agx3_op){.kind = OPK_IMM, .imm = 0};
               c->ops[3] = cdst;
               c->ops[3].kind = OPK_SRC;
               c->ops[4] = (struct agx3_op){.kind = OPK_IMM, .imm = 0x10};
               i = c;               /* the carrier is processed now; the atomic comes round again at k + 1 with this token cleared */
               break;
            }
         }
         /* P9DWM.md (AGX3_TEX8_LOADSWAIT): no device load (token 8) is in flight while a staging copy or a sample issues.  Apple's p9 programs read their constants as preloaded
          * uniforms, so a texture sample never overlaps a constant-buffer load there; ours (LOADSFIRST) issues the ld128s before the pixwait and consumes them after the samples.
          * The first staging copy / sample waits for every pending load: a carrier `op11079 Rx, #0, #0, Rx` on a pending load's destination (the push carrier form), whose token-8
          * wait clears every pending load by the ordinary rule below. */
         if ((f->tex8 & AGX3_TEX8_LOADSWAIT) && (is_ustage(i) || is_tex_producer(i->id)) && pend[TOK_LOAD].n) {
            struct agx3_op cd;
            if (blk->n < blk->cap && (carrier_for(&pend[TOK_LOAD], &cd) || carrier_any(&pend[TOK_LOAD], &cd))) {
               memmove(&blk->ins[k + 1], &blk->ins[k], (blk->n - k) * sizeof(*blk->ins));
               blk->n++;
               struct agx3_instr *c = &blk->ins[k];
               memset(c, 0, sizeof(*c));
               c->id = 11079;
               c->nops = 5;
               c->ops[0] = cd;
               c->ops[1] = (struct agx3_op){.kind = OPK_IMM, .imm = 0};
               c->ops[2] = (struct agx3_op){.kind = OPK_IMM, .imm = 0};
               c->ops[3] = cd;
               c->ops[3].kind = OPK_SRC;
               c->ops[4] = (struct agx3_op){.kind = OPK_IMM, .imm = 0x10};
               i = c;
            } else {
               snprintf(err, errsz, "block %u instr %u (op%u): device loads pending at a staging copy / sample and no carrier for the LOADSWAIT wait", b, k, i->id);
               return false;
            }
         }
         /* P9HANG.md round 2: a staging copy into a window that a pending sample still reads waits for that sample first (Apple's dep8: `op1052 U12/4, #0x0, #0x1100000` waits on the
          * sample that read U12/8); AGX3_TEX8_SERIAL: every staging copy / sample waits for every pending sample (one sample in flight).  The wait goes onto a carrier in front of the
          * instruction (`op11079 Rx, #0, #0, Rx` on the sample's first result register, as for a push), which the ordinary rule below then gives the wait bit. */
         if (is_ustage(i) || (is_tex_producer(i->id) && (f->tex8 & AGX3_TEX8_SERIAL))) {
            unsigned need_t = 0;
            for (unsigned t = 1; t <= 7 && !need_t; t++)
               for (unsigned q = 0; q < pend[t].n && !need_t; q++) {
                  const struct agx3_instr *p = pend[t].p[q];
                  unsigned pu, pn;
                  if (!is_tex_producer(p->id))
                     continue;
                  if (f->tex8 & AGX3_TEX8_SERIAL)
                     need_t = t;
                  else if (is_ustage(i) && !(agx3_opts.tex8 & AGX3_TEX8_NOREUSEWAIT) && uwindow(p, &pu, &pn) && i->ops[0].v >= pu && i->ops[0].v < pu + pn)
                     need_t = t;
               }
            struct agx3_op cd;
            if (need_t && blk->n < blk->cap && carrier_any(&pend[need_t], &cd)) {
               memmove(&blk->ins[k + 1], &blk->ins[k], (blk->n - k) * sizeof(*blk->ins));
               blk->n++;
               struct agx3_instr *c = &blk->ins[k];
               memset(c, 0, sizeof(*c));
               c->id = 11079;
               c->nops = 5;
               c->ops[0] = cd;
               c->ops[1] = (struct agx3_op){.kind = OPK_IMM, .imm = 0};
               c->ops[2] = (struct agx3_op){.kind = OPK_IMM, .imm = 0};
               c->ops[3] = cd;
               c->ops[3].kind = OPK_SRC;
               c->ops[4] = (struct agx3_op){.kind = OPK_IMM, .imm = 0x10};
               i = c;
            } else if (need_t) {
               snprintf(err, errsz, "block %u instr %u (op%u): sample token %u pending and no carrier for its wait", b, k, i->id, need_t);
               return false;
            }
         }
         struct rcb r;
         memset(&r, 0, sizeof r);
         agx3_foreach_reg(i, rcb_cb, &r);
         unsigned fi = agx3_flags_index(i);
         unsigned wu, wn, ustage_waited = 0;
         if (uwindow(i, &wu, &wn))
            for (unsigned q = 0; q < wn && r.nreads < AGX3_MAX_OPS * 4; q++)
               r.reads[r.nreads++] = UKEY(wu + q);
         if (is_cf_nowait(i->id))
            for (unsigned t = 1; t <= 8; t++)
               if (pend[t].n) {
                  snprintf(err, errsz,
                           "block %u instr %u (op%u): token %u is still pending at a control-flow instruction that no hardware kernel "
                           "gives a wait bit (a result must be consumed inside the scope that produced it)", b, k, i->id, t);
                  return false;
               }
         for (unsigned t = 1; t <= 8; t++) {
            bool need = false;
            if (is_cf(i->id) && pend[t].n) {
               if (!flushable(i->id, t)) {
                  snprintf(err, errsz,
                           "block %u instr %u (op%u): token %u is pending at a push; only tokens 1 and 8 have hardware precedent in op602",
                           b, k, i->id, t);
                  return false;
               }
               need = true;
            }
            for (unsigned q = 0; q < pend[t].n && !need; q++)
               for (unsigned e = 0; e < r.nreads; e++)
                  if (r.reads[e] == pend[t].vreg[q])
                     need = true;
            if (!need)
               continue;
            i->ops[fi].imm |= WAIT_BIT(t);
            if (t == TOK_LOAD) {
               struct agx3_instr *lp = last_bit_holder(pend[t].p, pend[t].n);
               if (lp)
                  lp->ops[agx3_flags_index(lp)].imm |= LAST_BIT;
            }
            if (pend[t].n && is_tex_producer(pend[t].p[pend[t].n - 1]->id))
               pend[t].p[pend[t].n - 1]->ops[1].imm |= TEX_LAST_BIT;
            if (pend[t].n && is_ustage(pend[t].p[0]))
               ustage_waited = t;
            pend[t].n = 0;
         }
         if (i->id == 11840 && i->nops == 10 && ustage_waited)        /* the store repeats the token of its window (oracle k3 / k6 / k7: `#0x100010`) */
            i->ops[6].imm = (uint64_t)ustage_waited << 20 | 0x10;
         if (i->id == 14347 && i->nops == 3 && ustage_waited)         /* cmsk repeats the token of its word (CutoutDepthPS / da_ps: `#0x100010`) */
            i->ops[2].imm = (uint64_t)ustage_waited << 20 | 0x10;
         unsigned tok = 0;
         if (agx3_is_producer_load(i->id))
            tok = TOK_LOAD;
         else if (agx3_is_producer_rld(i->id) || is_ustage(i) || is_tex_producer(i->id)) {
            unsigned *batch = is_ustage(i) ? &ust_tok : is_tex_producer(i->id) ? &tex_tok : NULL;
            if (batch && *batch && pend[*batch].n && (is_ustage(i) ? is_ustage(pend[*batch].p[0]) : is_tex_producer(pend[*batch].p[0]->id)))
               tok = *batch;
            else if (batch && (f->cs_pairs || f->ps_discard || f->ps_depth || (f->tex8 & AGX3_TEX8_LOWTOK)))      /* INTEGRATION.md 015: also the discard frame's copy U0 (token 1 in every capture); P9HANG.md round 2: LOWTOK */
               tok = lowest_tok(pend);
            else
               tok = rotate_tok(&next_tok, pend);
            if (!tok && !batch && agx3_is_producer_rld(i->id)) {
               /* LINKAGE2 TOKSHARE (Apple flat8: eight op12704 loads on the tokens 8,8,1..6, the first two share one and a single wait bit covers both): join the newest pending rld batch */
               for (unsigned t = 7; t >= 1 && !tok; t--)
                  if (pend[t].n && agx3_is_producer_rld(pend[t].p[pend[t].n - 1]->id) && !is_ustage(pend[t].p[0]) && !is_tex_producer(pend[t].p[0]->id))
                     tok = t;
            }
            if (!tok) {
               snprintf(err, errsz, "token exhaustion: more than 7 rld / staging / texture results pending");
               return false;
            }
            if (batch)
               *batch = tok;
         }
         if (tok) {
            if (pend[tok].n == MAXPEND) {
               snprintf(err, errsz, "more than %d pending producers", MAXPEND);
               return false;
            }
            i->ops[fi].imm = (i->ops[fi].imm & ~(0xfull << 20)) | ((uint64_t)tok << 20);
            if (is_tex_producer(i->id) && tex_win(i) >= 0)
               i->ops[tex_win(i) + 1].imm = (uint64_t)tok << 20 | (i->ops[tex_win(i) + 1].imm & 0x10);
            pend[tok].p[pend[tok].n] = i;
            pend[tok].vreg[pend[tok].n++] = is_ustage(i) ? UKEY(i->ops[0].v) : r.ndst ? r.dst[0] : ~0u;
         }
      }
   }
   if (f->tex8 & (AGX3_TEX8_LASTB33 | AGX3_TEX8_B6)) {
      /* P9HANG.md round 2: Apple's bits on the texture instructions of a straight-line pixel program (oracle k8 / dep8 / kx8): bit 33 on the last one only, bit 6 on the last implicit-lod sample */
      struct agx3_instr *last = NULL, *last_smp = NULL;
      for (unsigned b = 0; b < f->nblocks; b++)
         for (unsigned k = 0; k < f->blocks[b].n; k++) {
            struct agx3_instr *i = &f->blocks[b].ins[k];
            if (!is_tex_producer(i->id) || tex_win(i) < 0)
               continue;
            if (f->tex8 & AGX3_TEX8_LASTB33)
               i->ops[1].imm &= ~TEX_LAST_BIT;
            last = i;
            if (i->id == 15677 && i->ops[2].kind == OPK_IMM && i->ops[2].imm == 0x21e804u)
               last_smp = i;
         }
      if (last && (f->tex8 & AGX3_TEX8_LASTB33))
         last->ops[1].imm |= TEX_LAST_BIT;
      if (last_smp && last_smp == last && (f->tex8 & AGX3_TEX8_B6))
         last_smp->ops[1].imm |= 0x40;
   }
   loop_store_waits(f);                                      /* S5B-W2: the image store's token at the loop's break tests */
   return true;
}

/* P9HANG.md round 2 (AGX3_TEX8_HOIST): the samples of a straight-line pixel program back to back, as Apple issues them (oracle k8: 8 samples, kx8: 16, then the arithmetic).  A list
 * scheduler over the pre-RA stream: every instruction keeps its register (and staging-word) dependences, instructions that are not plain value producers are fixed points (nothing moves
 * across them: pixwait, the tile store, end, stores), and among the ready instructions the one feeding a texture instruction (a sample, its staging copies, their coordinate arithmetic)
 * goes first, else program order.  A program with control flow or more than AGX3_HOIST_MAX instructions is left alone. */
#define AGX3_HOIST_MAX 1024
struct hdeps {
   unsigned d[AGX3_MAX_OPS * 4 + 32], nd, u[AGX3_MAX_OPS * 4 + 32], nu;
};
static void hd_cb(struct agx3_instr *i, unsigned opi, bool is_dst, bool is_data, void *p)
{
   (void)is_data;
   struct hdeps *h = p;
   const struct agx3_op *o = &i->ops[opi];
   if (is_dst) {
      h->d[h->nd++] = o->v;
      if (o->half)
         h->u[h->nu++] = o->v;       /* a half write keeps the other half: read-modify-write */
   } else
      h->u[h->nu++] = o->v;
}
static bool hoist_fixed(const struct agx3_instr *i)
{
   if (is_tex_producer(i->id) || is_ustage(i))
      return false;
   bool dst = false;
   for (unsigned k = 0; k < i->nops; k++) {
      if (i->ops[k].kind == OPK_FLAG || i->ops[k].kind == OPK_LABEL)
         return true;
      if (i->ops[k].kind == OPK_DST)
         dst = true;
   }
   const struct agx3_opinfo *oi = agx3_opinfo(i->id);
   if (oi && oi->name && (strstr(oi->name, "atom") || !strncmp(oi->name, "st", 2) || strstr(oi->name, "lstcol")))
      return true;                     /* stores / atomics: never moved */
   return !dst || i->id == AGX3_ID_LABEL;
}
static void hdeps_of(struct agx3_instr *i, struct hdeps *h)
{
   memset(h, 0, sizeof *h);
   agx3_foreach_reg(i, hd_cb, h);
   unsigned wu, wn;
   if (is_ustage(i))
      h->d[h->nd++] = UKEY(i->ops[0].v);
   if (uwindow(i, &wu, &wn))
      for (unsigned q = 0; q < wn && h->nu < sizeof h->u / sizeof h->u[0]; q++)
         h->u[h->nu++] = UKEY(wu + q);
   int tw = is_tex_producer(i->id) ? tex_win(i) : -1;
   /* a uniform source of anything else (a CBV pointer, a constant) and of a sample (the bias half U<w+3>/2 of op15693) is ordered against staging copies into the same word; the
    * descriptor operands of a sample (U0/8, U2/8: window - 6, window - 3) name the descriptor arrays, not staged words (Apple stages over them: k8) */
   for (unsigned k = 1; k < i->nops; k++)
      if (i->ops[k].kind == OPK_UNI && (tw < 0 || ((int)k != tw && (int)k != tw - 3 && (int)k != tw - 6)))
            for (unsigned q = 0; q < (i->ops[k].imm >= 8 ? i->ops[k].imm / 4 : 1) && h->nu < sizeof h->u / sizeof h->u[0]; q++)      /* /2 and /4: one word */
               h->u[h->nu++] = UKEY(i->ops[k].v + q);
}
static bool hd_has(const unsigned *a, unsigned n, unsigned v)
{
   for (unsigned k = 0; k < n; k++)
      if (a[k] == v)
         return true;
   return false;
}

/* one range [lo, hi) of the block: at most AGX3_HOIST_BATCH samples, so that the results in flight stay within the registers the staging copy encodes (op612 refuses a source above
 * R63: kx8 hoisted as one batch of 16 needed R70) */
#define AGX3_HOIST_BATCH 8
static void hoist_range(struct agx3_block *blk, unsigned lo, unsigned hi)
{
   unsigned n = hi - lo;
   if (n < 2)
      return;
   struct agx3_instr *in0 = blk->ins + lo;
   struct hdeps *h = calloc(n, sizeof *h);
   unsigned char *pred = calloc((size_t)n * n, 1), *cone = calloc(n, 1), *done = calloc(n, 1), *fixed = calloc(n, 1);
   unsigned *npred = calloc(n, sizeof *npred), *order = calloc(n, sizeof *order);
   struct agx3_instr *ins = malloc(n * sizeof *ins);
   if (!h || !pred || !cone || !done || !fixed || !npred || !order || !ins)
      goto out;
   for (unsigned k = 0; k < n; k++) {
      hdeps_of(&in0[k], &h[k]);
      fixed[k] = hoist_fixed(&in0[k]);
   }
   /* pred[k * n + j] = 1: j must stay before k (j < k); 2: and k reads a value j writes (the cone edge) */
   for (unsigned k = 0; k < n; k++)
      for (unsigned j = 0; j < k; j++) {
         unsigned char e = 0;
         if (fixed[k] || fixed[j])
            e = 1;
         for (unsigned q = 0; q < h[k].nu; q++)
            if (hd_has(h[j].d, h[j].nd, h[k].u[q]))
               e = 2;
         for (unsigned q = 0; q < h[k].nd && !e; q++)
            if (hd_has(h[j].u, h[j].nu, h[k].d[q]) || hd_has(h[j].d, h[j].nd, h[k].d[q]))
               e = 1;
         pred[(size_t)k * n + j] = e;
         npred[k] += e != 0;
      }
   for (unsigned k = n; k-- > 0;) {
      cone[k] = is_tex_producer(in0[k].id);
      for (unsigned m = k + 1; m < n && !cone[k]; m++)
         if (cone[m] && pred[(size_t)m * n + k] == 2 && !fixed[k])
            cone[k] = 1;
   }
   for (unsigned s = 0; s < n; s++) {
      unsigned pick = n;
      for (unsigned k = 0; k < n; k++)
         if (!done[k] && !npred[k] && (pick == n || (cone[k] && !cone[pick])))
            pick = k;
      if (pick == n)
         goto out;                     /* cannot happen (the graph follows program order); leave the range as it was */
      order[s] = pick;
      done[pick] = 1;
      for (unsigned k = pick + 1; k < n; k++)
         if (pred[(size_t)k * n + pick])
            npred[k]--;
   }
   for (unsigned s = 0; s < n; s++)
      ins[s] = in0[order[s]];
   memcpy(in0, ins, n * sizeof *ins);
out:
   free(h); free(pred); free(cone); free(done); free(fixed); free(npred); free(order); free(ins);
}

void agx3_tex_hoist(struct agx3_func *f)
{
   if (f->nblocks != 1 || agx3_func_has_cf(f))
      return;
   struct agx3_block *blk = &f->blocks[0];
   unsigned n = blk->n, ntex = 0;
   if (n < 2 || n > AGX3_HOIST_MAX)
      return;
   for (unsigned k = 0; k < n; k++)
      ntex += is_tex_producer(blk->ins[k].id);
   if (ntex < 2)
      return;
   /* ranges end right after every batch-th sample (in program order) */
   const unsigned batch = agx3_opts.hoist_batch ? agx3_opts.hoist_batch : AGX3_HOIST_BATCH;
   unsigned lo = 0, seen = 0;
   for (unsigned k = 0; k < n; k++)
      if (is_tex_producer(blk->ins[k].id) && ++seen % batch == 0) {
         hoist_range(blk, lo, k + 1);
         lo = k + 1;
      }
   hoist_range(blk, lo, n);
}

/* the research notes T4 (AGX3_TEX8_LOADSFIRST): in a straight-line pixel program every device load (ld128, op13582) moves, together with the instructions that compute what it reads, to the position
 * of the first pixwait / staging copy / sample (the loads end up in program order in front of it).  A load is skipped when an instruction that stays behind and sits between that position and the
 * load conflicts with the moved ones (register or staging-word dependence, a store, an atomic, a flag instruction); only the pixwait itself may be crossed. */
#define AGX3_LD128 13582
#define AGX3_PIXWAIT 14764
void agx3_loads_first(struct agx3_func *f)
{
   if (f->nblocks != 1 || agx3_func_has_cf(f))
      return;
   struct agx3_block *blk = &f->blocks[0];
   const unsigned n = blk->n;
   if (n < 2 || n > AGX3_HOIST_MAX)
      return;
   struct hdeps *h = calloc(n, sizeof *h);
   unsigned char *fixed = calloc(n, 1), *in_s = calloc(n, 1);
   struct agx3_instr *tmp = malloc(n * sizeof *tmp);
   unsigned *ord = malloc(n * sizeof *ord), *nw = malloc(n * sizeof *nw);
   if (!h || !fixed || !in_s || !tmp || !ord || !nw)
      goto out;
   unsigned p = n;
   for (unsigned k = 0; k < n; k++) {
      hdeps_of(&blk->ins[k], &h[k]);
      if (blk->ins[k].id == AGX3_LD128) {   /* the CBV pointer U4/8 is a uniform, the staging copies write the staging window: different storage (P9HANG.md round 3); the load must not drag a copy above the pixwait */
         unsigned w = 0;
         for (unsigned q = 0; q < h[k].nu; q++)
            if (h[k].u[q] < 0x40000000u)
               h[k].u[w++] = h[k].u[q];
         h[k].nu = w;
      }
      fixed[k] = blk->ins[k].id != AGX3_PIXWAIT && hoist_fixed(&blk->ins[k]);
      ord[k] = k;
      if (p == n && (blk->ins[k].id == AGX3_PIXWAIT || is_tex_producer(blk->ins[k].id) || is_ustage(&blk->ins[k])))
         p = k;
   }
   if (p == n)
      goto out;
   for (unsigned L = p + 1; L < n; L++) {
      if (blk->ins[ord[L]].id != AGX3_LD128)
         continue;
      /* S: the load and, inside [p, L), everything it reads from (transitively) */
      memset(in_s, 0, n);
      in_s[L] = 1;
      for (unsigned k = L; k-- > p;)
         for (unsigned m = k + 1; m <= L && !in_s[k]; m++)
            if (in_s[m])
               for (unsigned q = 0; q < h[ord[m]].nu; q++)
                  if (hd_has(h[ord[k]].d, h[ord[k]].nd, h[ord[m]].u[q])) {
                     in_s[k] = 1;
                     break;
                  }
      /* every moved instruction above every instruction that stays behind and sits above it */
      bool ok = true;
      for (unsigned k = p; k <= L && ok; k++) {
         if (!in_s[k])
            continue;
         if (fixed[ord[k]] || is_tex_producer(blk->ins[ord[k]].id) || is_ustage(&blk->ins[ord[k]]))
            ok = false;             /* a load fed by a sample (or a staging copy) stays where it is: no sample / copy moves above the pixwait */
         for (unsigned x = p; x < k && ok; x++) {
            if (in_s[x])
               continue;
            const struct hdeps *a = &h[ord[x]], *b = &h[ord[k]];
            if (fixed[ord[x]])
               ok = false;
            for (unsigned q = 0; q < b->nd && ok; q++)
               if (hd_has(a->u, a->nu, b->d[q]) || hd_has(a->d, a->nd, b->d[q]))
                  ok = false;
            for (unsigned q = 0; q < b->nu && ok; q++)
               if (hd_has(a->d, a->nd, b->u[q]))
                  ok = false;             /* (cannot happen for S members: they would be in S) */
         }
      }
      if (!ok)
         continue;
      unsigned o = 0;
      for (unsigned k = p; k <= L; k++)
         if (in_s[k])
            nw[o++] = ord[k];
      const unsigned ns = o;
      for (unsigned k = p; k <= L; k++)
         if (!in_s[k])
            nw[o++] = ord[k];
      memcpy(&ord[p], nw, o * sizeof *nw);
      p += ns;
   }
   for (unsigned k = 0; k < n; k++)
      tmp[k] = blk->ins[ord[k]];
   memcpy(blk->ins, tmp, n * sizeof *tmp);
out:
   free(h); free(fixed); free(in_s); free(tmp); free(ord); free(nw);
}

/* checks a listing that went through the pass (or a hand-written one): every read of a register
 * written by a still pending producer must carry that token's wait bit; control flow and the
 * end wait for everything; the last load of a waited batch carries bit 37. */
bool agx3_validate_waits(const struct agx3_func *f, char *err, size_t errsz)
{
   struct pend pend[9];
   memset(pend, 0, sizeof(pend));
   for (unsigned b = 0; b < f->nblocks; b++) {
      for (unsigned k = 0; k < f->blocks[b].n; k++) {
         struct agx3_instr *i = (struct agx3_instr *)&f->blocks[b].ins[k];
         struct rcb r;
         memset(&r, 0, sizeof r);
         r.phys = agx3_opts.listing_mode;
         agx3_foreach_reg(i, rcb_cb, &r);
         unsigned fi = agx3_flags_index(i);
         uint64_t fl = i->ops[fi].imm;
         if (is_cf_nowait(i->id))
            for (unsigned t = 1; t <= 8; t++)
               if (pend[t].n) {
                  snprintf(err, errsz, "block %u instr %u (op%u): token %u is still pending at a control-flow instruction", b, k, i->id, t);
                  return false;
               }
         for (unsigned t = 1; t <= 8; t++) {
            bool need = is_cf(i->id) && pend[t].n;
            for (unsigned q = 0; q < pend[t].n && !need; q++)
               for (unsigned e = 0; e < r.nreads; e++) {
                  if (r.reads[e] == pend[t].vreg[q])
                     need = true;
                  for (unsigned j = 0; j < pend[t].ntup[q]; j++)
                     if (r.reads[e] == pend[t].tup[q][j])
                        need = true;
               }
            if (!need)
               continue;
            if (!(fl & WAIT_BIT(t))) {
               snprintf(err, errsz,
                        "block %u instr %u (op%u): reads a result of token %u without its wait bit 0x%llx",
                        b, k, i->id, t, (unsigned long long)WAIT_BIT(t));
               return false;
            }
            struct agx3_instr *lp = t == TOK_LOAD ? last_bit_holder(pend[t].p, pend[t].n) : NULL;
            if (lp) {
               if (!(lp->ops[agx3_flags_index(lp)].imm & LAST_BIT)) {
                  snprintf(err, errsz, "block %u instr %u: last load of a waited batch lacks bit 37", b, k);
                  return false;
               }
            }
            pend[t].n = 0;
         }
         if (agx3_is_producer_load(i->id) || agx3_is_producer_rld(i->id)) {
            unsigned tok = (fl >> 20) & 0xf;
            if (tok < 1 || tok > 8 || (agx3_is_producer_load(i->id) && tok != TOK_LOAD) ||
                (agx3_is_producer_rld(i->id) && tok == TOK_LOAD)) {
               snprintf(err, errsz, "block %u instr %u (op%u): bad token %u", b, k, i->id, tok);
               return false;
            }
            if (pend[tok].n == MAXPEND)
               return false;
            pend[tok].p[pend[tok].n] = i;
            pend[tok].ntup[pend[tok].n] = r.ndst ? r.dn[0] : 0;
            for (unsigned j = 0; r.ndst && j < r.dn[0]; j++)
               pend[tok].tup[pend[tok].n][j] = r.dtup[0][j];
            pend[tok].vreg[pend[tok].n++] = r.ndst ? (r.phys ? r.dtup[0][0] : r.dst[0]) : ~0u;
         }
      }
   }
   return true;
}
