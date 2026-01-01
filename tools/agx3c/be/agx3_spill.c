// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c S6: spilling to the per-thread stack, slot assignment and the spill validator.
 *
 * The driver `agx3_ra` is the S4 allocator (`agx3_ra_once`, agx3_ra.c) inside a loop: when an attempt reports "out of registers" the values to spill are chosen on the
 * pre-allocation IR, the IR is rewritten, and the allocator runs again, until it succeeds (the fixed point) or nothing is left to spill.
 *
 * Choice (pick_spills). On the pre-allocation IR (virtual registers, phi copies still present) the point of highest register pressure is found with the same rules as the
 * allocator's interference graph (a definition conflicts with everything live after it; a device load / QBUILD destination also with its own sources). The candidates are the
 * values live at that point that the instruction there neither reads nor defines. Score = distance to the next use (in layout order, wrapping around a loop when the value
 * is read earlier inside a loop that contains the point) divided by (1 + the sum over all its definitions and reads of 8^loop depth): far away and cold wins. As many values
 * as the point is over the limit are taken; the next round recomputes. A value whose definition is a token producer (device load, rld) is chosen only when nothing else is
 * left (its stack store would have to wait for the load at once). Never spilled: tuples and half-register values, values with a half-register definition.
 * "A loop-carried value is spilled as a whole web": a virtual register has any number of definitions (the phi copies), the rewrite treats all of them alike.
 *
 * Rewrite (apply_spills). For a spilled value v: after EVERY instruction that defines v a store `op615 #slot, #0, #0x80700000, v, #mod`; before every instruction that reads v a
 * reload `op14982 t, #0x800000, #slot, #0, #0x800000` into a fresh register t that replaces v in that instruction. So the stack word is the live copy from the first store on,
 * v itself is read only by its stores, and every reload target lives from its reload to the one instruction that reads it. The operand shapes and the two flags words are those
 * of the hardware-proven round trip (ktabx kernel 223 = rp2x_spill_own; docs/BACKEND.md "S6"). The reload is a token-8 producer like lddev (the consumer waits 0x80000000).
 *
 * Slots. After the allocation succeeded each spilled value (web) gets a stack word: webs that are live at the same time (a store of one while the other still has a reload ahead)
 * get different words, others share (greedy colouring of that interference). Words start at 1 (word 0 is unknown, ANSWER E8); words 4..7 are skipped when the kernel reads
 * u0..u3 (the state block saves them there). frame_words = roundup4(highest word + 1) (Apple: roundup4(1 + slots); ktabx report).
 */
#include <stdlib.h>
#include <string.h>
#include "agx3_live.h"

#define MAX_ROUNDS 600
#define INF_DIST 0x3fffffffu
/* k25 (hardware FAIL 2026-11-21, k25-debug-report.md): a reload of a stack word that its own store wrote 1 instruction earlier returned the word's PREVIOUS content on the
 * device (the store had not landed). Proven safe: store -> reload of the same word 5 instructions apart (k23, hardware PASS). Distances 2..4 have no hardware evidence.
 * Rule: a reader within the gap (agx3_opts.st_ld_gap, default AGX3_ST_LD_GAP_DEFAULT = 4) of its value's store reads the value from its register (the store reads its register at issue, ANSWER E19.6). */
#define ST_LD_GAP (agx3_opts.st_ld_gap)

static void set_vflag(struct agx3_func *f, unsigned v, uint8_t bit)
{
   if (v >= f->vflag_n) {
      unsigned n = f->nvregs + 64;
      f->vflag = realloc(f->vflag, n);
      memset(f->vflag + f->vflag_n, 0, n - f->vflag_n);
      f->vflag_n = n;
   }
   f->vflag[v] |= bit;
}

static bool has_flag(const struct agx3_func *f, unsigned v, uint8_t bit) { return v < f->vflag_n && (f->vflag[v] & bit); }

static unsigned vsize(const struct agx3_func *f, unsigned v) { return agx3_rclass_size(agx3_vreg_class(f, v)); }

static unsigned usable_limit(void) { return agx3_opts.ra_limit && agx3_opts.ra_limit < AGX3_NUM_GPRS ? agx3_opts.ra_limit : AGX3_NUM_GPRS; }

/* ------------------------------------------------------------------------------ choice */
struct occ {
   unsigned *pos;
   unsigned n, cap;
};

static void occ_add(struct occ *o, unsigned pos)
{
   if (o->n == o->cap) {
      o->cap = o->cap ? 2 * o->cap : 4;
      o->pos = realloc(o->pos, o->cap * sizeof(unsigned));
   }
   o->pos[o->n++] = pos;
}

struct cand {
   unsigned v;
   double score;
   bool tokdef;
};

static int cand_cmp(const void *a, const void *b)
{
   const struct cand *x = a, *y = b;
   if (x->tokdef != y->tokdef)
      return x->tokdef ? 1 : -1;
   if (x->score != y->score)
      return x->score < y->score ? 1 : -1;
   return x->v < y->v ? 1 : x->v > y->v ? -1 : 0;
}

struct point {
   unsigned p, blk, idx;
   struct bs live;
   bool valid;
};

/* returns 0 = spilled something, 1 = no point over the limit (the colouring failed although the pressure fits), 2 = over the limit and nothing can be spilled */
static int pick_spills(struct agx3_func *f, unsigned tlim, unsigned *chosen, unsigned *nchosen, char *why, size_t whysz)
{
   unsigned nv = f->nvregs, nb = f->nblocks;
   struct agx3_live L = agx3_compute_liveness(f);
   struct point best = {0, 0, 0, bs_new(nv + 1), false};
   struct bs live = bs_new(nv + 1);
   unsigned *size = calloc(nv + 1, sizeof(unsigned));
   for (unsigned v = 0; v < nv; v++)
      size[v] = vsize(f, v);
   for (unsigned b = 0; b < nb; b++) {
      const struct agx3_block *blk = &f->blocks[b];
      bs_copy(&live, &L.out[b]);
      unsigned cur = 0;
      for (unsigned v = 0; v < nv; v++)
         if (bs_get(&live, v))
            cur += size[v];
      if (cur > best.p) {
         best.p = cur, best.blk = b, best.idx = blk->n, best.valid = true;
         bs_copy(&best.live, &live);
      }
      for (int k = (int)blk->n - 1; k >= 0; k--) {
         const struct agx3_instr *i = &blk->ins[k];
         struct rw r;
         rw_of(i, &r);
         bool load = agx3_is_producer_load(i->id) || i->id == AGX3_ID_QBUILD;
         unsigned extra = 0;
         bool counted[AGX3_MAX_OPS] = {false};
         for (unsigned e = 0; e < r.n; e++) {
            if (!r.e[e].is_dst)
               continue;
            bool dup = false;
            for (unsigned e2 = 0; e2 < e; e2++)
               dup |= r.e[e2].is_dst && r.e[e2].v == r.e[e].v;
            if (!dup && !bs_get(&live, r.e[e].v))
               extra += size[r.e[e].v];
         }
         if (load)
            for (unsigned e = 0; e < r.n; e++) {
               if (r.e[e].is_dst || bs_get(&live, r.e[e].v))
                  continue;
               bool dup = false;
               for (unsigned e2 = 0; e2 < e; e2++)
                  dup |= !r.e[e2].is_dst && r.e[e2].v == r.e[e].v;
               if (!dup)
                  extra += size[r.e[e].v];
            }
         (void)counted;
         if (cur + extra > best.p) {
            best.p = cur + extra, best.blk = b, best.idx = k, best.valid = true;
            bs_copy(&best.live, &live);
         }
         for (unsigned e = 0; e < r.n; e++)
            if (r.e[e].is_dst && bs_get(&live, r.e[e].v)) {
               bs_clr(&live, r.e[e].v);
               cur -= size[r.e[e].v];
            }
         for (unsigned e = 0; e < r.n; e++)
            if (!r.e[e].is_dst && !bs_get(&live, r.e[e].v)) {
               bs_set(&live, r.e[e].v);
               cur += size[r.e[e].v];
            }
         if (cur > best.p) {
            best.p = cur, best.blk = b, best.idx = k, best.valid = true;
            bs_copy(&best.live, &live);
         }
      }
   }
   agx3_free_liveness(&L, nb);
   bs_free(&live);
   *nchosen = 0;
   if (!best.valid || best.p <= 2 * tlim) {
      bs_free(&best.live);
      free(size);
      return 1;
   }
   /* layout positions, loops, occurrences */
   unsigned *bpos = calloc(nb + 1, sizeof(unsigned)), total = 0;
   for (unsigned b = 0; b < nb; b++) {
      bpos[b] = total;
      total += f->blocks[b].n + 1;
   }
   bpos[nb] = total;
   unsigned lh[32], ll[32], nl = agx3_find_loops(f, lh, ll, 32);
   unsigned *depth = calloc(nb + 1, sizeof(unsigned));
   for (unsigned l = 0; l < nl; l++)
      for (unsigned b = lh[l]; b <= ll[l] && b < nb; b++)
         depth[b]++;
   struct occ *reads = calloc(nv + 1, sizeof(struct occ));
   double *cost = calloc(nv + 1, sizeof(double));
   bool *bad = calloc(nv + 1, 1), *tokdef = calloc(nv + 1, 1);
   for (unsigned b = 0; b < nb; b++)
      for (unsigned k = 0; k < f->blocks[b].n; k++) {
         const struct agx3_instr *i = &f->blocks[b].ins[k];
         struct rw r;
         rw_of(i, &r);
         double w = 1;
         for (unsigned d = 0; d < depth[b] && d < 6; d++)
            w *= 8;
         for (unsigned e = 0; e < r.n; e++) {
            unsigned v = r.e[e].v;
            const struct agx3_op *o = &i->ops[r.e[e].opi];
            cost[v] += w;
            if (!r.e[e].is_dst)
               occ_add(&reads[v], bpos[b] + k);
            else if (agx3_is_producer_load(i->id) || agx3_is_producer_rld(i->id))
               tokdef[v] = true;
            if (o->half || o->ntup > 1 || o->off)
               bad[v] = true;
         }
      }
   unsigned P = bpos[best.blk] + best.idx;
   bool *excl = calloc(nv + 1, 1);
   if (best.idx < f->blocks[best.blk].n) {
      struct rw r;
      rw_of(&f->blocks[best.blk].ins[best.idx], &r);
      for (unsigned e = 0; e < r.n; e++)
         excl[r.e[e].v] = true;
   }
   struct cand *cands = malloc((nv + 1) * sizeof(*cands));
   unsigned nc = 0;
   for (unsigned v = 0; v < nv; v++) {
      if (!bs_get(&best.live, v) || excl[v] || bad[v] || agx3_vreg_class(f, v) != RC_R32 || has_flag(f, v, VF_SPILLED | VF_RELOAD))
         continue;
      unsigned next = INF_DIST;
      for (unsigned q = 0; q < reads[v].n; q++)
         if (reads[v].pos[q] > P) {
            next = reads[v].pos[q] - P;
            break;
         }
      for (unsigned l = 0; l < nl; l++) {
         if (!(lh[l] <= best.blk && best.blk <= ll[l]))
            continue;
         unsigned s0 = bpos[lh[l]], e0 = bpos[ll[l] + 1];
         for (unsigned q = 0; q < reads[v].n; q++)
            if (reads[v].pos[q] >= s0 && reads[v].pos[q] < P) {
               unsigned d = (e0 - P) + (reads[v].pos[q] - s0);
               if (d < next)
                  next = d;
               break;
            }
      }
      cands[nc].v = v;
      cands[nc].tokdef = tokdef[v];
      cands[nc].score = (double)next / (1.0 + cost[v]);
      nc++;
   }
   qsort(cands, nc, sizeof(*cands), cand_cmp);
   unsigned excess = (best.p - 2 * tlim + 1) / 2;
   unsigned take = excess < nc ? excess : nc;
   if (take < 1)
      take = nc ? 1 : 0;
   for (unsigned q = 0; q < take; q++)
      chosen[(*nchosen)++] = cands[q].v;
   int rc = 0;
   if (!*nchosen) {
      snprintf(why, whysz, "%u 32-bit registers are needed at block %u instruction %u (the instruction's own operands and results, or values that cannot be spilled: "
               "tuples, half registers, reload targets), %u usable", (best.p + 1) / 2, best.blk, best.idx, tlim);
      rc = 2;
   }
   free(cands);
   free(excl);
   for (unsigned v = 0; v <= nv; v++)
      free(reads[v].pos);
   free(reads);
   free(cost);
   free(bad);
   free(tokdef);
   free(depth);
   free(bpos);
   bs_free(&best.live);
   free(size);
   return rc;
}

/* ------------------------------------------------------------------------------ rewrite */
static void fill_store(struct agx3_instr *i, unsigned web)
{
   memset(i, 0, sizeof *i);
   i->id = AGX3_ID_STSTACK;
   i->nops = 5;
   i->ops[0] = OP_I(web);                       /* placeholder: the stack word is chosen after the allocation */
   i->ops[1] = OP_I(0);
   i->ops[1].reg = web + 1;
   i->ops[2] = OP_I(AGX3_STORE_FLAGS);
   i->ops[3] = OP_S(web);
   i->ops[4] = OP_I(0);
}

static void fill_reload(struct agx3_instr *i, unsigned t, unsigned web)
{
   memset(i, 0, sizeof *i);
   i->id = AGX3_ID_LDSTACK;
   i->nops = 5;
   i->ops[0] = OP_D(t);
   i->ops[1] = OP_I(AGX3_RELOAD_FLAGS);
   i->ops[2] = OP_I(web);
   i->ops[3] = OP_I(0);
   i->ops[3].reg = web + 1;
   i->ops[4] = OP_I(AGX3_RELOAD_FLAGS);
}

/* ------------------------------------------------------------------------------ store -> reload distance across blocks (k25)
 * A reload of web v at position k of block b is HAZARDOUS when some executed path puts a store of v at most ST_LD_GAP instructions before it: inside the block (position k - d) or, when
 * the block start is reached within the gap, at the tail of a predecessor block (a loop exit right after the store at the end of the loop body, a back edge, a join). Distance
 * counts executed instructions of one simdgroup, as the interpreter's Machine.stack_gap does. */
static unsigned st_web(const struct agx3_instr *i) { return i->ops[1].reg ? i->ops[1].reg - 1 : i->ops[3].v; }
static unsigned ld_web(const struct agx3_instr *i) { return i->ops[3].reg ? i->ops[3].reg - 1 : ~0u; }

/* instructions that the allocator may still remove (phi copies coalesced to `Rx = Rx`, agx3_ra.c is_copy) count 0: a distance that holds only because of them is not a distance */
static unsigned wt(const struct agx3_instr *i)
{
   bool copy = i->id == 11079 && i->nops == 5 && i->ops[0].kind == OPK_DST && i->ops[3].kind == OPK_SRC && !i->ops[0].half && !i->ops[3].half && i->ops[1].imm == 0 && i->ops[2].imm == 0;
   return copy || i->id == AGX3_ID_LABEL || i->id == AGX3_ID_QBUILD ? 0 : 1;      /* a label is no code, a QBUILD expands into moves later (>= 0, counted 0: never over-estimates a distance) */
}

/* a store of web v whose distance to the reload is <= ST_LD_GAP, looking back from the END of block b; `acc` = weighted instructions between the end of b and the reload */
static bool tail_has_store(const struct agx3_func *f, unsigned b, unsigned v, unsigned acc, unsigned depth)
{
   const struct agx3_block *blk = &f->blocks[b];
   unsigned lim = ST_LD_GAP, d = acc;
   for (unsigned n = blk->n; n > 0; n--) {
      const struct agx3_instr *i = &blk->ins[n - 1];
      d += wt(i);
      if (d > lim)
         return false;
      if (i->id == AGX3_ID_STSTACK && st_web(i) == v)
         return true;
   }
   if (d >= lim || depth > 2 * lim + 2)
      return false;
   for (unsigned q = 0; q < f->nblocks; q++)
      for (unsigned e = 0; e < f->blocks[q].nsucc; e++)
         if ((unsigned)f->blocks[q].succ[e] == b && tail_has_store(f, q, v, d, depth + 1))
            return true;
   return false;
}

/* position k of block b is a reload of web v: is a store of v within the gap before it on some path? (*dist = the smallest such distance found first, for the message) */
static bool reload_hazard(const struct agx3_func *f, unsigned b, unsigned k, unsigned v)
{
   const struct agx3_block *blk = &f->blocks[b];
   unsigned d = 0;
   for (unsigned n = k; n > 0; n--) {
      const struct agx3_instr *i = &blk->ins[n - 1];
      d += wt(i);
      if (d > ST_LD_GAP)
         return false;
      if (i->id == AGX3_ID_STSTACK && st_web(i) == v)
         return true;
   }
   if (d >= ST_LD_GAP)
      return false;
   for (unsigned q = 0; q < f->nblocks; q++)
      for (unsigned e = 0; e < f->blocks[q].nsucc; e++)
         if ((unsigned)f->blocks[q].succ[e] == b && tail_has_store(f, q, v, d, 1))
            return true;
   return false;
}

/* cross-block pass of apply_spills: put dead `ldimm 0` instructions in front of every reload that a store of its web within the gap (on any path) would reach; -> number of fillers */
static unsigned pad_reloads(struct agx3_func *f)
{
   unsigned npad = 0;
   for (unsigned b = 0; b < f->nblocks; b++) {
      for (unsigned k = 0; k < f->blocks[b].n; k++) {
         struct agx3_instr *i = &f->blocks[b].ins[k];
         if (i->id != AGX3_ID_LDSTACK || ld_web(i) >= f->nvregs)
            continue;
         unsigned v = ld_web(i);
         while (reload_hazard(f, b, k, v)) {
            struct agx3_block *blk = &f->blocks[b];
            if (blk->n + 1 > blk->cap) {
               blk->cap = 2 * blk->cap + 16;
               blk->ins = realloc(blk->ins, blk->cap * sizeof(*blk->ins));
            }
            memmove(&blk->ins[k + 1], &blk->ins[k], (blk->n - k) * sizeof(*blk->ins));
            blk->n++;
            struct agx3_instr *pad = &blk->ins[k];
            memset(pad, 0, sizeof *pad);
            pad->id = 12715;
            pad->nops = 3;
            pad->ops[0] = OP_D(blk->ins[k + 1].ops[0].v);        /* the reload target itself: the pad adds no register pressure beyond the reload's own */
            pad->ops[1] = OP_I(0);
            pad->ops[2] = OP_I(0);
            npad++;
            k++;
         }
      }
   }
   return npad;
}

static void apply_spills(struct agx3_func *f, const unsigned *chosen, unsigned nchosen)
{
   bool *sp = calloc(f->nvregs + nchosen + 1, 1);
   for (unsigned q = 0; q < nchosen; q++) {
      sp[chosen[q]] = true;
      set_vflag(f, chosen[q], VF_SPILLED);
      f->nspill_webs++;
   }
   const unsigned nv0 = f->nvregs;                     /* the spilled values are below it (the reload targets added here are not) */
   int *lastst = malloc((nv0 + 1) * sizeof(int));      /* weighted count (see wt) of the instructions emitted before the latest store of a spilled value in this block, -1 = none */
   for (unsigned b = 0; b < f->nblocks; b++) {
      struct agx3_block *blk = &f->blocks[b];
      unsigned cap = blk->n * 2 + 16, w = 0;
      struct agx3_instr *out = malloc(cap * sizeof(*out));
      for (unsigned v = 0; v <= nv0; v++)
         lastst[v] = -1;
      unsigned cw = 0;                                      /* weighted count of the instructions emitted so far */
      for (unsigned k = 0; k < blk->n; k++) {
         struct agx3_instr ins = blk->ins[k];
         struct rw r;
         rw_of(&ins, &r);
         unsigned need = 1 + 2 * r.n;
         if (w + need > cap) {
            cap = 2 * (w + need);
            out = realloc(out, cap * sizeof(*out));
         }
         unsigned seen[AGX3_MAX_OPS], tmp[AGX3_MAX_OPS], ns = 0;
         for (unsigned e = 0; e < r.n; e++) {
            unsigned v = r.e[e].v;
            if (r.e[e].is_dst || v >= f->nvregs || !sp[v])
               continue;
            if (!agx3_opts.test_no_forward && v < nv0 && lastst[v] >= 0 && cw - (unsigned)lastst[v] <= ST_LD_GAP)
               continue;                                   /* store forwarding: read v from its register (no reload next to its own store) */
            unsigned q;
            for (q = 0; q < ns; q++)
               if (seen[q] == v)
                  break;
            if (q == ns) {
               seen[ns] = v;
               tmp[ns] = agx3_new_vreg(f);
               set_vflag(f, tmp[ns], VF_RELOAD);
               fill_reload(&out[w++], tmp[ns], v);
               cw++;
               f->nspill_reloads++;
               ns++;
            }
            ins.ops[r.e[e].opi].v = tmp[q];
         }
         out[w++] = ins;
         cw += wt(&ins);
         unsigned dseen[AGX3_MAX_OPS], nd = 0;
         for (unsigned e = 0; e < r.n; e++) {
            unsigned v = r.e[e].v;
            if (!r.e[e].is_dst || v >= f->nvregs || !sp[v])
               continue;
            bool dup = false;
            for (unsigned q = 0; q < nd; q++)
               dup |= dseen[q] == v;
            if (dup)
               continue;
            dseen[nd++] = v;
            if (v < nv0)
               lastst[v] = (int)cw;
            fill_store(&out[w++], v);
            cw++;
            f->nspill_stores++;
         }
      }
      free(blk->ins);
      blk->ins = out;
      blk->n = w;
      blk->cap = cap;
   }
   free(lastst);
   free(sp);
   if (!agx3_opts.test_no_forward)
      pad_reloads(f);
}

/* ------------------------------------------------------------------------------ slots */
static unsigned web_of_store(const struct agx3_instr *i) { return i->ops[1].reg ? i->ops[1].reg - 1 : i->ops[3].v; }
static unsigned web_of_reload(const struct agx3_instr *i) { return i->ops[3].reg ? i->ops[3].reg - 1 : ~0u; }

static bool kernel_uses_u03(const struct agx3_func *f)
{
   for (unsigned b = 0; b < f->nblocks; b++)
      for (unsigned k = 0; k < f->blocks[b].n; k++) {
         const struct agx3_instr *i = &f->blocks[b].ins[k];
         for (unsigned o = 0; o < i->nops; o++)
            if (i->ops[o].kind == OPK_UNI && i->ops[o].v < 4)
               return true;
      }
   return false;
}

static void assign_slots(struct agx3_func *f)
{
   unsigned nv = f->nvregs, nw = 0;
   unsigned *widx = malloc((nv + 1) * sizeof(unsigned)), *webs = malloc((nv + 1) * sizeof(unsigned));
   for (unsigned v = 0; v <= nv; v++)
      widx[v] = ~0u;
   for (unsigned v = 0; v < nv; v++)
      if (has_flag(f, v, VF_SPILLED)) {
         widx[v] = nw;
         webs[nw++] = v;
      }
   f->u03_used = kernel_uses_u03(f);
   if (!nw) {
      f->frame_words = 0;
      free(widx);
      free(webs);
      return;
   }
   unsigned nb = f->nblocks;
   struct bs *in = calloc(nb, sizeof(struct bs)), *out = calloc(nb, sizeof(struct bs)), *use = calloc(nb, sizeof(struct bs)), *def = calloc(nb, sizeof(struct bs));
   for (unsigned b = 0; b < nb; b++) {
      in[b] = bs_new(nw), out[b] = bs_new(nw), use[b] = bs_new(nw), def[b] = bs_new(nw);
      for (unsigned k = 0; k < f->blocks[b].n; k++) {
         const struct agx3_instr *i = &f->blocks[b].ins[k];
         if (i->id == AGX3_ID_LDSTACK && web_of_reload(i) < nv && widx[web_of_reload(i)] != ~0u) {
            unsigned w = widx[web_of_reload(i)];
            if (!bs_get(&def[b], w))
               bs_set(&use[b], w);
         } else if (i->id == AGX3_ID_STSTACK && widx[web_of_store(i)] != ~0u)
            bs_set(&def[b], widx[web_of_store(i)]);
      }
   }
   for (bool ch = true; ch;) {
      ch = false;
      for (int b = nb - 1; b >= 0; b--) {
         for (unsigned s = 0; s < f->blocks[b].nsucc; s++)
            ch |= bs_or(&out[b], &in[f->blocks[b].succ[s]]);
         struct bs t = bs_new(nw);
         bs_copy(&t, &out[b]);
         for (unsigned w = 0; w < nw; w++)
            if (bs_get(&def[b], w))
               bs_clr(&t, w);
         bs_or(&t, &use[b]);
         ch |= bs_or(&in[b], &t);
         bs_free(&t);
      }
   }
   struct bs *g = calloc(nw, sizeof(struct bs));
   for (unsigned w = 0; w < nw; w++)
      g[w] = bs_new(nw);
   struct bs live = bs_new(nw);
   for (unsigned b = 0; b < nb; b++) {
      bs_copy(&live, &out[b]);
      for (int k = (int)f->blocks[b].n - 1; k >= 0; k--) {
         const struct agx3_instr *i = &f->blocks[b].ins[k];
         if (i->id == AGX3_ID_STSTACK && widx[web_of_store(i)] != ~0u) {
            unsigned w = widx[web_of_store(i)];
            for (unsigned u = 0; u < nw; u++)
               if (u != w && bs_get(&live, u)) {
                  bs_set(&g[w], u);
                  bs_set(&g[u], w);
               }
            bs_clr(&live, w);
         } else if (i->id == AGX3_ID_LDSTACK && web_of_reload(i) < nv && widx[web_of_reload(i)] != ~0u)
            bs_set(&live, widx[web_of_reload(i)]);
      }
   }
   unsigned *word = calloc(nw, sizeof(unsigned)), maxw = 0;
   bool used[1024];
   unsigned distinct[1024] = {0}, ndist = 0;
   (void)used;
   for (unsigned w = 0; w < nw; w++) {
      unsigned cand = 1;
      for (;;) {
         if (!f->u03_used || cand < AGX3_FRAME_RESERVED_LO || cand > AGX3_FRAME_RESERVED_HI) {
            bool clash = false;
            for (unsigned u = 0; u < w && !clash; u++)
               if (bs_get(&g[w], u) && word[u] == cand)
                  clash = true;
            if (!clash)
               break;
         }
         cand++;
      }
      word[w] = cand;
      if (cand > maxw)
         maxw = cand;
      unsigned q;
      for (q = 0; q < ndist && q < 1024; q++)
         if (distinct[q] == cand)
            break;
      if (q == ndist && ndist < 1024)
         distinct[ndist++] = cand;
   }
   if (agx3_opts.test_bad_spill == 1) {          /* test hook: a deliberate slot reuse (the negative tests) */
      for (unsigned w = 0; w < nw; w++)
         word[w] = 1;
      maxw = 1;
      ndist = 1;
   }
   f->nslot_words = ndist;
   f->frame_words = (maxw + 1 + 3) / 4 * 4;
   if (agx3_opts.test_bad_spill == 2 && f->frame_words > 4)
      f->frame_words -= 4;
   for (unsigned b = 0; b < nb; b++)
      for (unsigned k = 0; k < f->blocks[b].n; k++) {
         struct agx3_instr *i = &f->blocks[b].ins[k];
         if (i->id == AGX3_ID_STSTACK)
            i->ops[0].imm = 2ull * word[widx[web_of_store(i)]];
         else if (i->id == AGX3_ID_LDSTACK)
            i->ops[2].imm = 2ull * word[widx[web_of_reload(i)]];
      }
   for (unsigned b = 0; b < nb; b++) {
      bs_free(&in[b]), bs_free(&out[b]), bs_free(&use[b]), bs_free(&def[b]);
   }
   for (unsigned w = 0; w < nw; w++)
      bs_free(&g[w]);
   bs_free(&live);
   free(in), free(out), free(use), free(def), free(g), free(word), free(widx), free(webs);
}

/* ------------------------------------------------------------------------------ driver */
bool agx3_ra(struct agx3_func *f, char *err, size_t errsz)
{
   if (agx3_opts.ra_policy == AGX3_RA_TRIVIAL || agx3_opts.no_spill)
      return agx3_ra_once(f, err, errsz);
   char e1[512], why[512];
   unsigned tlim = usable_limit();
   unsigned *chosen = malloc((f->nvregs + 64) * sizeof(unsigned) * 2 + 1024);
   bool ok = false;
   for (unsigned round = 0; round < MAX_ROUNDS; round++) {
      if (agx3_ra_once(f, e1, sizeof e1)) {
         ok = true;
         break;
      }
      if (!agx3_ra_failed_pressure(e1)) {
         snprintf(err, errsz, "%s", e1);
         break;
      }
      unsigned n = 0;
      int rc = pick_spills(f, tlim, chosen, &n, why, sizeof why);
      while (rc == 1 && tlim > 3) {         /* the pressure fits but the colouring did not: aim lower */
         tlim--;
         rc = pick_spills(f, tlim, chosen, &n, why, sizeof why);
      }
      if (rc != 0) {
         snprintf(err, errsz, "out of registers even with spilling: %s", rc == 2 ? why : e1);
         break;
      }
      apply_spills(f, chosen, n);
   }
   free(chosen);
   if (!ok) {
      if (!err[0])
         snprintf(err, errsz, "out of registers: spilling did not reach a fixed point in %d rounds (%s)", MAX_ROUNDS, e1);
      return false;
   }
   assign_slots(f);
   return true;
}

/* ------------------------------------------------------------------------------ validator */
#define ST_UNSET (-1)
#define ST_CONFLICT (-2)
#define ST_TOP (-4)

static int st_join(int a, int b)
{
   if (a == ST_TOP)
      return b;
   if (b == ST_TOP)
      return a;
   if (a == b)
      return a;
   if (a == ST_UNSET || b == ST_UNSET)
      return ST_UNSET;
   return ST_CONFLICT;
}

bool agx3_validate_spill(const struct agx3_func *f, char *err, size_t errsz)
{
   unsigned nstack = 0, maxw = 0;
   bool u03 = kernel_uses_u03(f);
   for (unsigned b = 0; b < f->nblocks; b++)
      for (unsigned k = 0; k < f->blocks[b].n; k++) {
         const struct agx3_instr *i = &f->blocks[b].ins[k];
         if (!agx3_is_stack_op(i->id))
            continue;
         nstack++;
         if (i->nops != 5 || i->ops[i->id == 615 ? 0 : 2].kind != OPK_IMM) {
            snprintf(err, errsz, "block %u instr %u (op%u): not the proven stack operand shape", b, k, i->id);
            return false;
         }
         uint64_t slot = i->ops[i->id == 615 ? 0 : 2].imm;
         if (slot & 1) {
            snprintf(err, errsz, "block %u instr %u (op%u): slot #%llu is an odd half index (slots are even: word w = #2w)", b, k, i->id, (unsigned long long)slot);
            return false;
         }
         uint64_t w = slot / 2;
         if (w == 0) {
            snprintf(err, errsz, "block %u instr %u (op%u): stack word 0 is not used by a kernel (ANSWER E8: unknown)", b, k, i->id);
            return false;
         }
         if (w >= f->frame_words) {
            snprintf(err, errsz, "block %u instr %u (op%u): stack word %llu is outside the declared frame of %u words", b, k, i->id, (unsigned long long)w, f->frame_words);
            return false;
         }
         if (u03 && w >= AGX3_FRAME_RESERVED_LO && w <= AGX3_FRAME_RESERVED_HI) {
            snprintf(err, errsz, "block %u instr %u (op%u): stack word %llu is one of the words 4..7 where the state block saves u0..u3, and this kernel reads u0..u3 (ANSWER E8)",
                     b, k, i->id, (unsigned long long)w);
            return false;
         }
         if (w > maxw)
            maxw = (unsigned)w;
      }
   if (!nstack) {
      return true;
   }
   if ((maxw + 1 + 3) / 4 * 4 != f->frame_words) {
      snprintf(err, errsz, "frame size %u does not match the highest slot (word %u: the frame must be roundup4(%u + 1) = %u words)", f->frame_words, maxw, maxw, (maxw + 1 + 3) / 4 * 4);
      return false;
   }
   /* forward dataflow: what every stack word holds at each block entry (fixed point first, then one reporting pass) */
   unsigned nb = f->nblocks, nwd = maxw + 1;
   int *stin = malloc((size_t)nb * nwd * sizeof(int)), *cur = malloc(nwd * sizeof(int));
   for (size_t q = 0; q < (size_t)nb * nwd; q++)
      stin[q] = ST_TOP;
   for (unsigned w = 0; w < nwd; w++)
      stin[w] = ST_UNSET;
   bool ok = true;
   for (unsigned pass = 0; pass < 2 * nb + 8 && ok; pass++) {
      bool ch = false, report = pass >= 1 && pass == 2 * nb + 7;
      for (unsigned b = 0; b < nb && ok; b++) {
         memcpy(cur, &stin[(size_t)b * nwd], nwd * sizeof(int));
         for (unsigned k = 0; k < f->blocks[b].n && ok; k++) {
            const struct agx3_instr *i = &f->blocks[b].ins[k];
            if (i->id == AGX3_ID_STSTACK)
               cur[i->ops[0].imm / 2] = (int)web_of_store(i);
            else if (i->id == AGX3_ID_LDSTACK && report) {
               unsigned w = (unsigned)(i->ops[2].imm / 2), want = web_of_reload(i);
               if (cur[w] == ST_UNSET || cur[w] == ST_TOP) {
                  snprintf(err, errsz, "block %u instr %u (op14982): reads stack word %u, which is not written on every path that reaches it", b, k, w);
                  ok = false;
               } else if (cur[w] == ST_CONFLICT) {
                  snprintf(err, errsz, "block %u instr %u (op14982): stack word %u holds different values on different paths (a slot reused while its value was still live)", b, k, w);
                  ok = false;
               } else if (want != ~0u && (unsigned)cur[w] != want) {
                  snprintf(err, errsz, "block %u instr %u (op14982): reload of web v%u from stack word %u, which holds web v%d now (a slot reused while its value was still live)", b, k, want, w, cur[w]);
                  ok = false;
               }
            }
         }
         for (unsigned s = 0; s < f->blocks[b].nsucc && ok; s++) {
            int *dst = &stin[(size_t)f->blocks[b].succ[s] * nwd];
            for (unsigned w = 0; w < nwd; w++) {
               int j = st_join(dst[w], cur[w]);
               if (j != dst[w]) {
                  dst[w] = j;
                  ch = true;
               }
            }
         }
      }
      if (!ch && !report)
         pass = 2 * nb + 6;       /* converged: the next pass reports */
   }
   free(stin);
   free(cur);
   if (!ok)
      return false;
   /* a spilled web is read from a register only by its own stores */
   bool *web = calloc(f->nvregs + 1, 1);
   for (unsigned b = 0; b < nb; b++)
      for (unsigned k = 0; k < f->blocks[b].n; k++) {
         const struct agx3_instr *i = &f->blocks[b].ins[k];
         if (i->id == AGX3_ID_STSTACK && i->ops[1].reg && i->ops[3].v < f->nvregs)
            web[i->ops[3].v] = true;
      }
   int *lastst = malloc((f->nvregs + 1) * sizeof(int));
   for (unsigned b = 0; b < nb && ok; b++) {
      for (unsigned v = 0; v <= f->nvregs; v++)
         lastst[v] = -1;
      for (unsigned k = 0; k < f->blocks[b].n && ok; k++) {
         const struct agx3_instr *i = &f->blocks[b].ins[k];
         if (i->id == AGX3_ID_STSTACK) {
            if (i->ops[1].reg && i->ops[3].v < f->nvregs)
               lastst[i->ops[3].v] = (int)k;
            continue;
         }
         if (i->id == AGX3_ID_LDSTACK) {             /* k25: never a reload of a word its own store wrote ST_LD_GAP or fewer instructions before (same block or a predecessor's tail) */
            unsigned want = web_of_reload(i);
            if (want < f->nvregs && reload_hazard(f, b, k, want)) {
               unsigned dd = 1;
               while (dd < ST_LD_GAP && !(dd <= k && f->blocks[b].ins[k - dd].id == AGX3_ID_STSTACK && st_web(&f->blocks[b].ins[k - dd]) == want))
                  dd++;
               snprintf(err, errsz, "block %u instr %u (op14982): reload of web v%u %u instruction(s) after its store (hardware k25: the reload sees the previous word; keep >= %u apart or forward the register)",
                        b, k, want, dd, ST_LD_GAP + 1);
               ok = false;
               break;
            }
            continue;
         }
         struct rw r;
         rw_of(i, &r);
         for (unsigned e = 0; e < r.n; e++)
            if (!r.e[e].is_dst && r.e[e].v < f->nvregs && web[r.e[e].v] && !(lastst[r.e[e].v] >= 0 && k - (unsigned)lastst[r.e[e].v] <= ST_LD_GAP + AGX3_MAX_OPS)) {
               snprintf(err, errsz, "block %u instr %u (op%u): value v%u is read from a register although its stack slot is its live copy (it may only be read by its stores)", b, k, i->id,
                        r.e[e].v);
               ok = false;
               break;
            }
      }
   }
   free(lastst);
   free(web);
   return ok;
}
