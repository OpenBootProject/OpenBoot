// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* P9HANG.md round 2: the sample staging / issue rules of the wait pass and the hoist (agx3_waits.c, AGX3_TEX8_* of agx3_ir.h). Each case builds a small IR by hand (virtual registers,
 * as the passes see them before / after allocation: they only compare register numbers) and checks the waits / order the hardware rule needs.
 *   make -C tools/agx3c/native OUT=... test_tex8   (links against libagx3c-dxil.a of the same OUT) */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx3_ir.h"

static int nfail, nrun;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s: ", name); printf(__VA_ARGS__); printf("\n"); ok = false; } } while (0)

#define WAIT(t) (1ull << (23 + (t)))
#define TOK(x) (((x) >> 20) & 0xf)
#define B33 (1ull << 33)

static void func_new(struct agx3_func *f)
{
   memset(f, 0, sizeof *f);
   agx3_func_init(f);
}

static void E(struct agx3_func *f, unsigned id, unsigned n, ...)
{
   struct agx3_op ops[AGX3_MAX_OPS];
   va_list ap;
   va_start(ap, n);
   for (unsigned k = 0; k < n; k++)
      ops[k] = va_arg(ap, struct agx3_op);
   va_end(ap);
   agx3_emit(f, 0, id, n, ops);
}

static void opts_default(unsigned tex8)
{
   memset(&agx3_opts, 0, sizeof agx3_opts);
   agx3_opts.st_ld_gap = AGX3_ST_LD_GAP_DEFAULT;
   agx3_opts.tex8 = tex8;
}

/* the pieces of a sample: `copy U<w>/4 <- x`, `copy U<w+1>/4 <- y`, `smpl Q, ..., U<w>/8` */
static void stage(struct agx3_func *f, unsigned w, unsigned x, unsigned y)
{
   E(f, 612, 5, OP_U(w, 4), OP_I(0), OP_I(0), OP_S(x), OP_I(0));
   E(f, 612, 5, OP_U(w + 1, 4), OP_I(0), OP_I(0), OP_S(y), OP_I(0));
}
static void smpl(struct agx3_func *f, unsigned q, unsigned w)
{
   E(f, 15677, 13, OP_DT(q, 4), OP_I(0), OP_I(0x21e804), OP_I(0), OP_I(0), OP_U(0, 8), OP_I(0), OP_I(0), OP_U(2, 8), OP_I(0), OP_I(0), OP_U(w, 8), OP_I(0x10));
}
static void fadd(struct agx3_func *f, unsigned d, unsigned a, unsigned ac, unsigned b, unsigned bc)
{
   struct agx3_op sa = OP_SO(a, ac), sb = OP_SO(b, bc);
   E(f, 1020, 6, OP_D(d), OP_I(0), sa, OP_I(0), sb, OP_I(0));
}

static const struct agx3_instr *nth(const struct agx3_func *f, unsigned id, unsigned k)
{
   for (unsigned i = 0; i < f->blocks[0].n; i++)
      if (f->blocks[0].ins[i].id == id && !k--)
         return &f->blocks[0].ins[i];
   return NULL;
}
static int pos(const struct agx3_func *f, const struct agx3_instr *p) { return p ? (int)(p - f->blocks[0].ins) : -1; }

/* 1. the old pattern of tb_ps / k16: the second sample re-stages the window the first one still reads -> a carrier waits for the first sample in front of the copy */
static bool t_reuse_wait(void)
{
   const char *name = "reuse_wait";
   bool ok = true;
   struct agx3_func f;
   char err[256] = "";
   opts_default(0);
   func_new(&f);
   stage(&f, 0, 10, 11);
   smpl(&f, 20, 0);
   stage(&f, 0, 12, 13);                  /* U0 again while sample 1 is pending */
   smpl(&f, 24, 0);
   fadd(&f, 30, 20, 0, 24, 0);
   E(&f, 706, 1, OP_I(0));
   CHECK(agx3_waits(&f, err, sizeof err), "wait pass refused: %s", err);
   const struct agx3_instr *s1 = nth(&f, 15677, 0), *c = nth(&f, 11079, 0), *cp = nth(&f, 612, 2);
   CHECK(c != NULL, "no carrier");
   if (c && s1 && cp) {
      unsigned t = TOK(s1->ops[1].imm);
      CHECK(c->ops[1].imm & WAIT(t), "the carrier does not wait on the first sample's token %u (flags 0x%llx)", t, (unsigned long long)c->ops[1].imm);
      CHECK(pos(&f, c) < pos(&f, cp), "the carrier is not in front of the re-staging copy");
      CHECK(c->ops[0].v == 20, "the carrier is not on the first sample's result");
   }
   CHECK(agx3_validate_waits(&f, err, sizeof err), "validator: %s", err);
   return ok;
}

/* 2. NOREUSEWAIT gives back the old code (no carrier) */
static bool t_reuse_wait_off(void)
{
   const char *name = "reuse_wait_off";
   bool ok = true;
   struct agx3_func f;
   char err[256] = "";
   opts_default(AGX3_TEX8_NOREUSEWAIT);
   func_new(&f);
   stage(&f, 0, 10, 11);
   smpl(&f, 20, 0);
   stage(&f, 0, 12, 13);
   smpl(&f, 24, 0);
   fadd(&f, 30, 20, 0, 24, 0);
   E(&f, 706, 1, OP_I(0));
   CHECK(agx3_waits(&f, err, sizeof err), "wait pass refused: %s", err);
   CHECK(nth(&f, 11079, 0) == NULL, "a carrier although NOREUSEWAIT");
   return ok;
}

/* 3. distinct windows (the WIN form): no carrier, both samples in flight, one wait at the reader covers both (shared token), bit 33 on the last */
static bool t_distinct_windows(void)
{
   const char *name = "distinct_windows";
   bool ok = true;
   struct agx3_func f;
   char err[256] = "";
   opts_default(AGX3_TEX8_DEFAULT);
   func_new(&f);
   f.tex8 = AGX3_TEX8_DEFAULT;
   stage(&f, 0, 10, 11);
   smpl(&f, 20, 0);
   stage(&f, 2, 12, 13);
   smpl(&f, 24, 2);
   fadd(&f, 30, 20, 0, 24, 0);
   E(&f, 706, 1, OP_I(0));
   CHECK(agx3_waits(&f, err, sizeof err), "wait pass refused: %s", err);
   const struct agx3_instr *s1 = nth(&f, 15677, 0), *s2 = nth(&f, 15677, 1), *a = nth(&f, 1020, 0);
   CHECK(nth(&f, 11079, 0) == NULL, "a carrier between samples with distinct windows");
   if (s1 && s2 && a) {
      CHECK(TOK(s1->ops[1].imm) == TOK(s2->ops[1].imm), "the two pending samples do not share a token (%u, %u)", TOK(s1->ops[1].imm), TOK(s2->ops[1].imm));
      CHECK(a->ops[1].imm & WAIT(TOK(s1->ops[1].imm)), "the reader does not wait on the samples");
      CHECK(!(s1->ops[1].imm & B33) && (s2->ops[1].imm & B33), "bit 33 not on the last sample only");
   }
   CHECK(agx3_validate_waits(&f, err, sizeof err), "validator: %s", err);
   return ok;
}

/* 4. SERIAL: the next sample's staging copy waits for the pending sample (a carrier) */
static bool t_serial(void)
{
   const char *name = "serial";
   bool ok = true;
   struct agx3_func f;
   char err[256] = "";
   opts_default(AGX3_TEX8_SERIAL);
   func_new(&f);
   f.tex8 = AGX3_TEX8_SERIAL;
   stage(&f, 0, 10, 11);
   smpl(&f, 20, 0);
   stage(&f, 2, 12, 13);
   smpl(&f, 24, 2);
   fadd(&f, 30, 20, 0, 24, 0);
   E(&f, 706, 1, OP_I(0));
   CHECK(agx3_waits(&f, err, sizeof err), "wait pass refused: %s", err);
   const struct agx3_instr *s1 = nth(&f, 15677, 0), *c = nth(&f, 11079, 0), *cp = nth(&f, 612, 2);
   CHECK(c && s1 && cp && (c->ops[1].imm & WAIT(TOK(s1->ops[1].imm))) && pos(&f, c) < pos(&f, cp), "no carrier waiting on sample 1 in front of sample 2's staging");
   CHECK(agx3_validate_waits(&f, err, sizeof err), "validator: %s", err);
   return ok;
}

/* 5. LOWTOK: staging / sample tokens are the lowest free ones (1, then 2 for the second staging batch while the samples hold 1) */
static bool t_lowtok(void)
{
   const char *name = "lowtok";
   bool ok = true;
   struct agx3_func f;
   char err[256] = "";
   opts_default(AGX3_TEX8_WIN | AGX3_TEX8_LOWTOK);
   func_new(&f);
   f.tex8 = AGX3_TEX8_WIN | AGX3_TEX8_LOWTOK;
   for (unsigned k = 0; k < 9; k++) {           /* nine samples in flight: the rotation 1..7 would wrap */
      stage(&f, 2 * k, 10, 11);
      smpl(&f, 40 + 4 * k, 2 * k);
   }
   for (unsigned k = 0; k < 9; k++)
      fadd(&f, 100 + k, 40 + 4 * k, 0, 40 + 4 * k, 1);
   E(&f, 706, 1, OP_I(0));
   CHECK(agx3_waits(&f, err, sizeof err), "wait pass refused: %s", err);
   unsigned maxt = 0;
   for (unsigned i = 0; i < f.blocks[0].n; i++) {
      const struct agx3_instr *in = &f.blocks[0].ins[i];
      unsigned fl = in->id == 612 ? 2 : in->id == 15677 ? 1 : 0;
      if (fl && TOK(in->ops[fl].imm) > maxt)
         maxt = TOK(in->ops[fl].imm);
   }
   CHECK(maxt <= 2, "a token above 2 (%u) with LOWTOK", maxt);
   CHECK(agx3_validate_waits(&f, err, sizeof err), "validator: %s", err);
   return ok;
}

/* 6. LASTB33 / B6: bit 33 only on the program's last sample, bit 6 on it */
static bool t_lastb33(void)
{
   const char *name = "lastb33";
   bool ok = true;
   struct agx3_func f;
   char err[256] = "";
   opts_default(AGX3_TEX8_LASTB33 | AGX3_TEX8_B6);
   func_new(&f);
   f.tex8 = AGX3_TEX8_LASTB33 | AGX3_TEX8_B6;
   stage(&f, 0, 10, 11);
   smpl(&f, 20, 0);
   fadd(&f, 30, 20, 0, 20, 1);                   /* a waited batch of one: the old rule gives it bit 33 */
   stage(&f, 2, 12, 13);
   smpl(&f, 24, 2);
   fadd(&f, 31, 24, 0, 30, 0);
   E(&f, 706, 1, OP_I(0));
   CHECK(agx3_waits(&f, err, sizeof err), "wait pass refused: %s", err);
   const struct agx3_instr *s1 = nth(&f, 15677, 0), *s2 = nth(&f, 15677, 1);
   CHECK(s1 && !(s1->ops[1].imm & B33) && !(s1->ops[1].imm & 0x40), "sample 1 keeps bit 33 / bit 6 (0x%llx)", s1 ? (unsigned long long)s1->ops[1].imm : 0ull);
   CHECK(s2 && (s2->ops[1].imm & B33) && (s2->ops[1].imm & 0x40), "the last sample lacks bit 33 / bit 6");
   return ok;
}

/* 7. HOIST: the second sample (with its coordinate arithmetic and staging) moves above the reader of the first; a fixed instruction (pixwait) keeps everything on its side */
static bool t_hoist(void)
{
   const char *name = "hoist";
   bool ok = true;
   struct agx3_func f;
   opts_default(AGX3_TEX8_DEFAULT);
   func_new(&f);
   f.tex8 = AGX3_TEX8_DEFAULT;
   fadd(&f, 10, 1, 0, 2, 0);                     /* coordinates of sample 1 (before the pixwait) */
   E(&f, 14764, 3, OP_I(0), OP_I(1), OP_I(0x200));
   stage(&f, 0, 10, 2);
   smpl(&f, 20, 0);
   fadd(&f, 30, 20, 0, 20, 1);                   /* reader of sample 1 */
   fadd(&f, 12, 1, 0, 3, 0);                     /* coordinate of sample 2 */
   stage(&f, 2, 12, 2);
   smpl(&f, 24, 2);
   fadd(&f, 31, 24, 0, 30, 0);
   E(&f, 14764, 3, OP_I(0), OP_I(2), OP_I(0xc));
   E(&f, 706, 1, OP_I(0));
   unsigned n0 = f.blocks[0].n;
   agx3_tex_hoist(&f);
   CHECK(f.blocks[0].n == n0, "instruction count changed");
   const struct agx3_instr *s2 = nth(&f, 15677, 1), *r1 = nth(&f, 1020, 1), *w0 = nth(&f, 14764, 0), *w1 = nth(&f, 14764, 1), *c0 = nth(&f, 1020, 0);
   int ps2 = pos(&f, s2), pr1 = -1;
   for (unsigned i = 0; i < f.blocks[0].n; i++)
      if (f.blocks[0].ins[i].id == 1020 && f.blocks[0].ins[i].ops[0].v == 30)
         pr1 = (int)i;
   CHECK(ps2 >= 0 && pr1 >= 0 && ps2 < pr1, "sample 2 (at %d) is not above the reader of sample 1 (at %d)", ps2, pr1);
   CHECK(pos(&f, w0) == 1 && c0 && c0->ops[0].v == 10, "the pixwait moved or something crossed it");
   CHECK(pos(&f, w1) == (int)n0 - 2, "the closing pixwait moved");
   for (unsigned i = 0; i < f.blocks[0].n; i++) {     /* every value is written before it is read */
      const struct agx3_instr *in = &f.blocks[0].ins[i];
      for (unsigned k = 0; k < in->nops; k++)
         if (in->ops[k].kind == OPK_SRC && in->ops[k].v >= 10) {
            bool def = false;
            for (unsigned j = 0; j < i; j++)
               for (unsigned q = 0; q < f.blocks[0].ins[j].nops; q++)
                  if (f.blocks[0].ins[j].ops[q].kind == OPK_DST && f.blocks[0].ins[j].ops[q].v == in->ops[k].v)
                     def = true;
            CHECK(def, "instruction %u reads v%u before it is written", i, in->ops[k].v);
         }
   }
   (void)r1;
   return ok;
}

/* 8. HOIST leaves a program with a single sample alone */
static bool t_hoist_single(void)
{
   const char *name = "hoist_single";
   bool ok = true;
   struct agx3_func f;
   opts_default(AGX3_TEX8_DEFAULT);
   func_new(&f);
   f.tex8 = AGX3_TEX8_DEFAULT;
   fadd(&f, 30, 1, 0, 1, 1);
   stage(&f, 0, 10, 11);
   smpl(&f, 20, 0);
   fadd(&f, 31, 20, 0, 30, 0);
   E(&f, 706, 1, OP_I(0));
   struct agx3_instr before[8];
   memcpy(before, f.blocks[0].ins, f.blocks[0].n * sizeof *before);
   agx3_tex_hoist(&f);
   CHECK(!memcmp(before, f.blocks[0].ins, f.blocks[0].n * sizeof *before), "a one-sample program was reordered");
   return ok;
}

/* 11. P9HANG.md round 10 (AGX3C_HOISTB): batches of 2 samples: sample 2 moves above the reader of sample 1, sample 3 (the next batch) does not */
static bool t_hoist_batch(void)
{
   const char *name = "hoist_batch";
   bool ok = true;
   int s3[2], r1[2];
   for (unsigned run = 0; run < 2; run++) {
      struct agx3_func f;
      opts_default(AGX3_TEX8_DEFAULT);
      agx3_opts.hoist_batch = run ? 2 : 0;
      func_new(&f);
      f.tex8 = AGX3_TEX8_DEFAULT;
      E(&f, 14764, 3, OP_I(0), OP_I(1), OP_I(0x200));
      for (unsigned k = 0; k < 3; k++) {
         stage(&f, 2 * k, 1, 2);
         smpl(&f, 20 + 4 * k, 2 * k);
         fadd(&f, 40 + k, 20 + 4 * k, 0, 20 + 4 * k, 1);
      }
      E(&f, 706, 1, OP_I(0));
      agx3_tex_hoist(&f);
      s3[run] = pos(&f, nth(&f, 15677, 2));
      r1[run] = pos(&f, nth(&f, 1020, 0));
   }
   CHECK(s3[0] < r1[0], "default batch: sample 3 (at %d) is not above the reader of sample 1 (at %d)", s3[0], r1[0]);
   CHECK(s3[1] > r1[1], "batch 2: sample 3 (at %d) crossed the reader of sample 1 (at %d)", s3[1], r1[1]);
   return ok;
}

/* 9. P9HANG.md round 3: the window of sample k (agx3_tex8_window, 2-word units): the default gives 32 distinct windows U0..U62 (k16 / kx8 / k20 / k24 / k32: no re-staged window,
 * CBV or not: staging and uniform words are different storage); CBVSKIP keeps round 2's skip of U4..U7; WIN32 / plain WIN cap at 16 / 8 windows, then re-use in turn */
static bool t_windows(void)
{
   const char *name = "windows";
   bool ok = true;
   for (unsigned k = 0; k < 32; k++) {
      CHECK(agx3_tex8_window(AGX3_TEX8_DEFAULT, false, k) == 2 * k, "default, sample %u: U%u", k, agx3_tex8_window(AGX3_TEX8_DEFAULT, false, k));
      CHECK(agx3_tex8_window(AGX3_TEX8_DEFAULT, true, k) == 2 * k, "default with a CBV, sample %u: U%u", k, agx3_tex8_window(AGX3_TEX8_DEFAULT, true, k));
   }
   CHECK(agx3_tex8_window(AGX3_TEX8_DEFAULT, false, 32) == 0, "sample 33 re-uses U0");
   static const unsigned skip16[16] = {0, 2, 8, 10, 12, 14, 16, 18, 20, 22, 24, 26, 28, 30, 0, 2};      /* round 2's kx8 under 0x43 */
   for (unsigned k = 0; k < 16; k++)
      CHECK(agx3_tex8_window(AGX3_TEX8_WIN | AGX3_TEX8_HOIST | AGX3_TEX8_WIN32 | AGX3_TEX8_CBVSKIP, true, k) == skip16[k], "0x243 with a CBV, sample %u", k);
   static const unsigned skip8[8] = {0, 2, 8, 10, 12, 14, 0, 2};                                     /* round 2's kx8 under 0x3 (6 windows) */
   for (unsigned k = 0; k < 8; k++)
      CHECK(agx3_tex8_window(AGX3_TEX8_WIN | AGX3_TEX8_CBVSKIP, true, k) == skip8[k], "0x201 with a CBV, sample %u", k);
   CHECK(agx3_tex8_window(AGX3_TEX8_WIN | AGX3_TEX8_CBVSKIP, false, 5) == 10, "CBVSKIP without a CBV: no skip");
   CHECK(agx3_tex8_window(AGX3_TEX8_WIN, false, 8) == 0 && agx3_tex8_window(AGX3_TEX8_WIN | AGX3_TEX8_WIN32, false, 16) == 0, "caps 8 / 16");
   CHECK(agx3_tex8_window(AGX3_TEX8_WIN | AGX3_TEX8_WIN32, false, 15) == 30, "WIN32 sample 16: U30");
   return ok;
}

/* 10. the research notes T4, LOADSFIRST: the device loads (ld128) and their index moves go above the first pixwait, in program order; the staging copy of U4 (the CBV pointer's word U4/8) stays
 * behind the load; a load fed by a sample result stays where it is; the coordinate arithmetic before the pixwait and the instruction count are untouched */
static void ldidx(struct agx3_func *f, unsigned r, unsigned k) { E(f, 12715, 3, OP_D(r), OP_I(0), OP_I(k)); }
static void ld128(struct agx3_func *f, unsigned q, unsigned idx)
{
   E(f, 13582, 9, OP_DT(q, 4), OP_I(0x2000800000ull), OP_I(0x200008f2), OP_U(4, 8), OP_I(0), OP_S(idx), OP_I(0), OP_I(0), OP_I(0x10));
}
static bool t_loadsfirst(void)
{
   const char *name = "loadsfirst";
   bool ok = true;
   struct agx3_func f;
   opts_default(AGX3_TEX8_DEFAULT | AGX3_TEX8_LOADSFIRST);
   func_new(&f);
   f.tex8 = AGX3_TEX8_DEFAULT | AGX3_TEX8_LOADSFIRST;
   fadd(&f, 10, 1, 0, 2, 0);                         /* 0 */
   E(&f, 14764, 3, OP_I(0), OP_I(1), OP_I(0x200));   /* 1 */
   stage(&f, 0, 10, 2);                              /* 2, 3 */
   smpl(&f, 20, 0);                                  /* 4 */
   ldidx(&f, 41, 1);                                 /* 5 */
   ld128(&f, 50, 41);                                /* 6 */
   fadd(&f, 31, 50, 0, 20, 0);                       /* 7 */
   stage(&f, 4, 31, 2);                              /* 8, 9: writes U4 / U5 after the load read U4/8 */
   smpl(&f, 24, 4);                                  /* 10 */
   ldidx(&f, 42, 2);                                 /* 11 */
   ld128(&f, 60, 42);                                /* 12 */
   ldidx(&f, 43, 3);                                 /* 13: an index that the sample result feeds */
   fadd(&f, 44, 43, 0, 24, 0);                       /* 14 */
   ld128(&f, 70, 44);                                /* 15: stays */
   E(&f, 706, 1, OP_I(0));
   const unsigned n0 = f.blocks[0].n;
   agx3_loads_first(&f);
   CHECK(f.blocks[0].n == n0, "instruction count changed");
   int pw = -1, pl0 = -1, pl1 = -1, pl2 = -1, ps4 = -1, pi1 = -1, pi2 = -1, pfa = -1;
   for (unsigned i = 0; i < f.blocks[0].n; i++) {
      const struct agx3_instr *in = &f.blocks[0].ins[i];
      if (in->id == 14764 && pw < 0)
         pw = (int)i;
      if (in->id == 13582 && in->ops[0].v == 50) pl0 = (int)i;
      if (in->id == 13582 && in->ops[0].v == 60) pl1 = (int)i;
      if (in->id == 13582 && in->ops[0].v == 70) pl2 = (int)i;
      if (in->id == 612 && in->ops[0].v == 4) ps4 = (int)i;
      if (in->id == 12715 && in->ops[0].v == 41) pi1 = (int)i;
      if (in->id == 12715 && in->ops[0].v == 42) pi2 = (int)i;
      if (in->id == 1020 && in->ops[0].v == 10) pfa = (int)i;
   }
   CHECK(pfa == 0, "the coordinate arithmetic moved (%d)", pfa);
   CHECK(pw >= 0 && pl0 >= 0 && pl1 >= 0 && pl0 < pw && pl1 < pw, "the first two loads are not above the pixwait (%d, %d, pixwait %d)", pl0, pl1, pw);
   CHECK(pi1 >= 0 && pi1 < pl0 && pi2 >= 0 && pi2 < pl1, "an index move is not in front of its load");
   CHECK(pl0 < pl1, "the loads are out of program order");
   CHECK(pl2 > pw, "a load that depends on a sample result moved above the pixwait (%d, pixwait %d)", pl2, pw);
   CHECK(ps4 > pl1, "the staging copy of U4 (%d) is not behind the loads that read U4/8 (%d)", ps4, pl1);
   /* the sample stays behind the pixwait */
   for (unsigned i = 0; i < f.blocks[0].n; i++)
      if ((f.blocks[0].ins[i].id == 15677 || f.blocks[0].ins[i].id == 612) && pw >= 0)
         CHECK((int)i > pw, "a sample / staging copy (op%u) is above the pixwait", f.blocks[0].ins[i].id);
   /* on by default since the 139 hardware run (0x403 hangs p9_kx8, 0xc03 does not); 0x403 stays selectable (AGX3C_TEX8=0x403) */
   CHECK((AGX3_TEX8_DEFAULT & AGX3_TEX8_LOADSFIRST) && AGX3_TEX8_DEFAULT == 0xc03, "default is 0xc03 (got 0x%x)", AGX3_TEX8_DEFAULT);
   return ok;
}

int main(void)
{
   static bool (*const t[])(void) = {t_reuse_wait, t_reuse_wait_off, t_distinct_windows, t_serial, t_lowtok, t_lastb33, t_hoist, t_hoist_single, t_windows, t_loadsfirst, t_hoist_batch};
   for (unsigned k = 0; k < sizeof t / sizeof t[0]; k++) {
      nrun++;
      if (!t[k]())
         nfail++;
   }
   printf("test_tex8: %d of %d passed\n", nrun - nfail, nrun);
   return nfail != 0;
}
