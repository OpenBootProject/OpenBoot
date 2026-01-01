// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c S4: kernels for the register allocator (interpreter only, never run on hardware) and the differential fuzz generator.
 *
 *   agx3c s4 list
 *   agx3c s4 NAME [--out DIR] [--seeds N] [--print]        stress kernels s01..s08 (below)
 *   agx3c fuzz --from A --count N [--out DIR] [--seeds M]   random programs fzA .. fz(A+N-1): straight-line + if / else + one loop
 *
 * Both commands take the lowered NIR (S0 pipeline), EVALUATE it on M input sets x 64 lanes (the S0 NIR evaluator, nir/agx3c_eval.c: this is
 * the reference of the differential test; nothing here is the allocator's own opinion), compile it with the back end, and write
 * NAME.agx3s + NAME.json in the same layout as `agx3c compile`. tests/test_s4_*.py runs the listing on the interpreter and compares.
 *
 * Stress kernels (docs/BACKEND.md S4):
 *   s01 chain300   300 chained values, at most 8 live at once: must need few registers
 *   s02 live120    120 values live at once, then reduced: must compile
 *   s03 live130    130 values live at once: must fail with the clean "out of registers (spilling is stage S6)" error
 *   s04 loop6      loop with 6 phis: a swap pair, a rotation of three, an accumulator; divergent trip counts 0..7
 *   s05 ifelse     if / else (stores in both arms) with five values live across it, then a second if / else
 *   s06 loopifs    loop with 5 phis whose body holds if / else with phis (if-converted) and values live across the loop
 *   s07 live124    124 live (a boundary that still fits); s08 live127 fails
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "nir.h"
#include "nir_builder.h"
#include "kb.h"
#include "agx3c_eval.h"
#include "agx3_ir.h"
#include "agx3_extra.h"

static nir_def *ldk(struct kb *k, unsigned w) { return kb_ld(k, 0, nir_iadd_imm(&k->b, k->byte_off, 4 * w)); }
static void stk(struct kb *k, unsigned site, nir_def *v) { kb_st(k, 1, nir_iadd_imm(&k->b, k->byte_off, 256 * site), v); }

/* ------------------------------------------------------------------ stress kernels */
static nir_shader *build_s01(void)
{
   struct kb k = kb_begin("s01");
   nir_builder *b = &k.b;
   nir_def *w[8];
   for (unsigned i = 0; i < 8; i++)
      w[i] = ldk(&k, i);
   for (unsigned i = 0; i < 300; i++) {
      nir_def *x = w[(i + 7) % 8], *y = w[(i + 5) % 8], *z = w[(i + 1) % 8], *n;
      switch (i % 6) {
      case 0: n = nir_iadd(b, x, y); break;
      case 1: n = nir_ixor(b, x, nir_ishl_imm(b, y, 1 + i % 7)); break;
      case 2: n = nir_imul(b, x, nir_ior_imm(b, y, 1)); break;
      case 3: n = nir_isub(b, x, y); break;
      case 4: n = nir_ior(b, nir_ushr_imm(b, x, 3), y); break;
      default: n = nir_iadd(b, nir_imul(b, x, y), z); break;
      }
      w[i % 8] = nir_ixor(b, n, z);
   }
   nir_def *s = w[0];
   for (unsigned i = 1; i < 8; i++)
      s = nir_ixor(b, s, w[i]);
   stk(&k, 0, s);
   return kb_finish(&k);
}

static nir_shader *build_live(const char *name, unsigned n)
{
   struct kb k = kb_begin(name);
   nir_builder *b = &k.b;
   nir_def *a = ldk(&k, 0), *c = ldk(&k, 1);
   nir_def **x = calloc(n, sizeof(*x));
   for (unsigned i = 0; i < n; i++)
      x[i] = nir_ixor(b, nir_iadd_imm(b, a, (int)(0x9e3779b1u * (i + 1))), nir_ushr_imm(b, nir_iadd_imm(b, c, (int)(i * 77 + 5)), 1 + i % 29));
   nir_def *s = x[0];
   for (unsigned i = 1; i < n; i++)
      s = nir_iadd(b, nir_ixor(b, s, x[i]), nir_imm_int(b, i));
   stk(&k, 0, s);
   free(x);
   return kb_finish(&k);
}

static nir_shader *build_s02(void) { return build_live("s02", 120); }
static nir_shader *build_s03(void) { return build_live("s03", 130); }
static nir_shader *build_s07(void) { return build_live("s07", 123); }
static nir_shader *build_s08(void) { return build_live("s08", 124); }

static nir_shader *build_s04(void)
{
   struct kb k = kb_begin("s04");
   nir_builder *b = &k.b;
   nir_def *a = ldk(&k, 0);
   nir_def *n = nir_iand_imm(b, nir_ushr_imm(b, a, 28), 7);
   nir_variable *p[6], *vj = kb_var(&k, "j");
   for (unsigned q = 0; q < 6; q++) {
      p[q] = kb_var(&k, "p");
      nir_store_var(b, p[q], ldk(&k, q), 1);
   }
   nir_store_var(b, vj, nir_imm_int(b, 0), 1);
   nir_loop *loop = nir_push_loop(b);
   nir_def *j = nir_load_var(b, vj);
   nir_break_if(b, nir_uge(b, j, n));
   nir_def *t0 = nir_load_var(b, p[0]), *t1 = nir_load_var(b, p[1]), *t2 = nir_load_var(b, p[2]), *t3 = nir_load_var(b, p[3]),
           *t4 = nir_load_var(b, p[4]), *t5 = nir_load_var(b, p[5]);
   nir_store_var(b, p[0], t1, 1);                 /* swap */
   nir_store_var(b, p[1], t0, 1);
   nir_store_var(b, p[2], t3, 1);                 /* rotation of three */
   nir_store_var(b, p[3], t4, 1);
   nir_store_var(b, p[4], t2, 1);
   nir_store_var(b, p[5], nir_iadd(b, t5, nir_ixor(b, nir_imul_imm(b, t0, 3), t4)), 1);
   nir_store_var(b, vj, nir_iadd_imm(b, j, 1), 1);
   nir_pop_loop(b, loop);
   for (unsigned q = 0; q < 6; q++)
      stk(&k, q, nir_load_var(b, p[q]));
   return kb_finish(&k);
}

static nir_shader *build_s05(void)
{
   struct kb k = kb_begin("s05");
   nir_builder *b = &k.b;
   nir_def *a = ldk(&k, 0), *c1 = ldk(&k, 1), *c2 = ldk(&k, 2), *d = ldk(&k, 3), *e = ldk(&k, 4);
   nir_variable *t = kb_var(&k, "t"), *u = kb_var(&k, "u"), *w = kb_var(&k, "w");
   nir_push_if(b, nir_ine_imm(b, nir_iand_imm(b, a, 1), 0));
   nir_store_var(b, t, nir_iadd(b, nir_imul(b, c1, c2), d), 1);
   nir_store_var(b, u, nir_ixor(b, e, nir_load_var(b, t)), 1);
   stk(&k, 1, nir_load_var(b, u));
   nir_push_else(b, NULL);
   nir_store_var(b, t, nir_isub(b, c1, e), 1);
   nir_store_var(b, u, nir_iadd(b, c2, d), 1);
   stk(&k, 2, nir_load_var(b, t));
   nir_pop_if(b, NULL);
   nir_def *r = nir_ixor(b, nir_iadd(b, nir_load_var(b, t), nir_load_var(b, u)), nir_iadd(b, nir_imul(b, a, c1), nir_ixor(b, c2, d)));
   nir_push_if(b, nir_ine_imm(b, nir_iand_imm(b, r, 2), 0));
   nir_store_var(b, w, nir_iadd(b, r, a), 1);
   nir_push_else(b, NULL);
   nir_store_var(b, w, nir_ixor(b, r, e), 1);
   nir_pop_if(b, NULL);
   stk(&k, 0, nir_iadd(b, nir_load_var(b, w), nir_iadd(b, c1, nir_iadd(b, c2, e))));
   return kb_finish(&k);
}

static nir_shader *build_s06(void)
{
   struct kb k = kb_begin("s06");
   nir_builder *b = &k.b;
   nir_def *a = ldk(&k, 0), *c1 = ldk(&k, 1), *c2 = ldk(&k, 2);
   nir_def *n = nir_iand_imm(b, nir_ushr_imm(b, a, 27), 7);
   nir_variable *p[5], *vj = kb_var(&k, "j"), *m = kb_var(&k, "m");
   for (unsigned q = 0; q < 5; q++) {
      p[q] = kb_var(&k, "p");
      nir_store_var(b, p[q], ldk(&k, 3 + q), 1);
   }
   nir_store_var(b, vj, nir_imm_int(b, 0), 1);
   nir_loop *loop = nir_push_loop(b);
   nir_def *j = nir_load_var(b, vj);
   nir_break_if(b, nir_uge(b, j, n));
   nir_def *t0 = nir_load_var(b, p[0]), *t1 = nir_load_var(b, p[1]), *t2 = nir_load_var(b, p[2]);
   nir_push_if(b, nir_ine_imm(b, nir_iand_imm(b, nir_ixor(b, t0, j), 1), 0));
   nir_store_var(b, m, nir_iadd(b, t1, c1), 1);
   nir_push_else(b, NULL);
   nir_store_var(b, m, nir_ixor(b, t2, c2), 1);
   nir_pop_if(b, NULL);
   nir_def *mv = nir_load_var(b, m);
   nir_store_var(b, p[0], nir_iadd(b, mv, t0), 1);
   nir_store_var(b, p[1], t2, 1);
   nir_store_var(b, p[2], t1, 1);
   nir_store_var(b, p[3], nir_ixor(b, nir_load_var(b, p[3]), mv), 1);
   nir_store_var(b, p[4], nir_iadd(b, nir_load_var(b, p[4]), nir_imul(b, t1, j)), 1);
   nir_store_var(b, vj, nir_iadd_imm(b, j, 1), 1);
   nir_pop_loop(b, loop);
   nir_def *s = nir_load_var(b, p[0]);
   for (unsigned q = 1; q < 5; q++)
      s = nir_iadd(b, nir_ixor(b, s, nir_load_var(b, p[q])), nir_imm_int(b, q));
   stk(&k, 0, nir_iadd(b, s, nir_iadd(b, a, nir_iadd(b, c1, c2))));
   return kb_finish(&k);
}

const struct agx3_extra agx3_s4_kernels[] = {
   {"s01", "chain of 300 values, at most 8 live", 64, 2, build_s01},
   {"s02", "120 values live at once", 64, 2, build_s02},
   {"s03", "130 values live at once: must fail cleanly", 64, 2, build_s03},
   {"s04", "loop with 6 phis incl. a swap and a rotation", 6 * 64, 2, build_s04},
   {"s05", "if / else with five live-across values, stores in both arms, second if / else", 3 * 64, 2, build_s05},
   {"s06", "loop with 5 phis, if / else with a phi inside (if-converted), values live across", 64, 2, build_s06},
   {"s07", "123 values live at once: uses exactly R0..R125", 64, 2, build_s07},
   {"s08", "124 values live at once: must fail cleanly", 64, 2, build_s08},
   {NULL, NULL, 0, 0, NULL},
};

/* ------------------------------------------------------------------ the fuzz generator */
struct fz {
   struct kb k;
   uint64_t rng;
   nir_def *pool[600];
   unsigned np;
   nir_variable *vars[24];
   unsigned nvars;
   unsigned sites;
   int budget;
   bool wide;
   /* S5 (mode 1 = corpus "fuzz5": the old generator's random stream is untouched in mode 0) */
   int mode;
   unsigned ndiv;                 /* divisions emitted (each is ~550 instructions: at most two per program) */
   unsigned slots[8], nslots;     /* input slots the program may read: 0 and 2..nbuf-1 */
   bool mem_ok;                   /* the statement list being generated may hold a memory access (a flagged scope at nest <= 1, or a loop body outside an if) */
   nir_def *lin;                  /* linear thread index y * 16 + x of the 16 x 4 dispatch */
   unsigned nargs;                /* S7 (mode 2 = corpus "fuzz7"): kernel argument words the program may read (load_push_constant) */
};

static uint32_t rnd(struct fz *z, uint32_t n)
{
   uint64_t s = (z->rng += 0x9e3779b97f4a7c15ull);
   s = (s ^ (s >> 30)) * 0xbf58476d1ce4e5b9ull;
   s = (s ^ (s >> 27)) * 0x94d049bb133111ebull;
   s ^= s >> 31;
   return (uint32_t)((s >> 16) % n);
}

static uint32_t rnd32(struct fz *z) { return (rnd(z, 65536) << 16) | rnd(z, 65536); }

static nir_def *pick(struct fz *z)
{
   if (!z->np)
      return nir_imm_int(&z->k.b, rnd(z, 256));
   unsigned i;
   if (!z->wide && rnd(z, 100) < 65)
      i = z->np - 1 - rnd(z, z->np < 6 ? z->np : 6);
   else
      i = rnd(z, z->np);
   return z->pool[i];
}

static void push(struct fz *z, nir_def *d)
{
   if (z->np < 600)
      z->pool[z->np++] = d;
}

static nir_def *cmp(struct fz *z)
{
   nir_builder *b = &z->k.b;
   nir_def *x = pick(z), *y = pick(z);
   for (unsigned t = 0; t < 8 && y == x; t++)       /* a compare of a value with itself folds to a constant bool, which the S0 pipeline's validator rejects */
      y = pick(z);
   if (y == x)
      y = nir_imm_int(&z->k.b, 77);
   switch (rnd(z, 9)) {
   case 0: return nir_ieq(b, x, y);
   case 1: return nir_ine(b, x, y);
   case 2: return nir_ilt(b, x, y);
   case 3: return nir_ult(b, x, y);
   case 4: return nir_ige(b, x, y);
   case 5: return nir_uge(b, x, y);
   case 6: return nir_ine_imm(b, nir_iand_imm(b, x, 1u << rnd(z, 31)), 0);
   case 7: return nir_ieq_imm(b, nir_iand_imm(b, x, 3), rnd(z, 4));
   default: return nir_uge_imm(b, x, rnd(z, 200));
   }
}

static nir_def *compute5(struct fz *z);

static nir_def *compute(struct fz *z)
{
   nir_builder *b = &z->k.b;
   if (z->mode == 2 && z->nargs && rnd(z, 100) < 20)       /* S7: a kernel argument word (its own random draw: the streams of modes 0 and 1 are untouched) */
      return nir_load_push_constant(b, 1, 32, nir_imm_int(b, 4 * rnd(z, z->nargs)), .base = 0, .range = 4 * z->nargs);
   if (z->mode)
      return compute5(z);
   nir_def *x = pick(z), *y = pick(z);
   switch (rnd(z, 22)) {
   case 0: return nir_iadd(b, x, y);
   case 1: return nir_isub(b, x, y);
   case 2: return nir_imul(b, x, y);
   case 3: return nir_iand(b, x, y);
   case 4: return nir_ior(b, x, y);
   case 5: return nir_ixor(b, x, y);
   case 6: return nir_ishl(b, x, y);
   case 7: return nir_ushr(b, x, y);
   case 8: return nir_ishr(b, x, y);
   case 9: return nir_ineg(b, x);
   case 10: return nir_inot(b, x);
   case 11: return nir_iadd_imm(b, x, rnd(z, 256));
   case 12: return nir_iadd_imm(b, x, (int)rnd32(z));
   case 13: return nir_ishl_imm(b, x, rnd(z, 32));
   case 14: return nir_ushr_imm(b, x, rnd(z, 32));
   case 15: return nir_ishr(b, x, nir_imm_int(b, rnd(z, 32)));
   case 16: return nir_imul_imm(b, x, rnd(z, 20) + 2);
   case 17: return nir_ixor(b, x, nir_imm_int(b, (int)rnd32(z)));
   case 18: return nir_iadd(b, nir_imul(b, x, y), pick(z));
   case 19:
   case 20: return nir_bcsel(b, cmp(z), x, y);
   default: return nir_iand_imm(b, x, rnd32(z));
   }
}

/* S5 generator constructs: reads of every slot, sub-word reads (u8 / i8 / u16 / i16 with their extensions), sub-word stores, the 2-D ids and divisions */
static nir_def *ld5(struct fz *z)
{
   nir_builder *b = &z->k.b;
   unsigned slot = z->slots[rnd(z, z->nslots)], c = rnd(z, 8), form = rnd(z, 7);
   nir_def *lin = z->lin;
   if (z->mode == 4 && rnd(z, 100) < 22) {               /* pair / quad loads: component k of a vec2 at 8 bytes or a vec4 at 16 bytes per element */
      unsigned n = rnd(z, 2) ? 4 : 2, el = 4 * n;
      nir_def *v = kb_ldw(&z->k, slot, nir_iadd_imm(b, nir_imul_imm(b, nir_iand_imm(b, lin, 15), el), el * rnd(z, 3)), n, 32, el);
      return nir_channel(b, v, rnd(z, n));
   }
   switch (form) {
   case 0: return nir_u2u32(b, kb_ldw(&z->k, slot, nir_iadd_imm(b, lin, c), 1, 8, 1));
   case 1: return nir_i2i32(b, kb_ldw(&z->k, slot, nir_iadd_imm(b, lin, c), 1, 8, 1));
   case 2: return nir_u2u32(b, kb_ldw(&z->k, slot, nir_iadd_imm(b, nir_ishl_imm(b, lin, 1), 2 * c), 1, 16, 2));
   case 3: return nir_i2i32(b, kb_ldw(&z->k, slot, nir_iadd_imm(b, nir_ishl_imm(b, lin, 1), 2 * c), 1, 16, 2));
   default: return kb_ld(&z->k, slot, nir_iadd_imm(b, z->k.byte_off, 4 * c));
   }
}

static void st5(struct fz *z, unsigned site, nir_def *v)
{
   nir_builder *b = &z->k.b;
   if (rnd(z, 2))
      nir_store_ssbo(b, nir_u2u8(b, v), nir_imm_int(b, 1), nir_iadd_imm(b, z->lin, 256 * site), .write_mask = 1, .align_mul = 1);
   else
      nir_store_ssbo(b, nir_u2u16(b, v), nir_imm_int(b, 1), nir_iadd_imm(b, nir_ishl_imm(b, z->lin, 1), 256 * site), .write_mask = 1, .align_mul = 2);
}

/* fix pass 1, mode 4 (corpus "fuzz8"): floats built from small integers (no inf / NaN / denormals: the chain is at most fma(a, b, c) of values below 2^12), converted back or kept as bits */
static nir_def *float5(struct fz *z)
{
   nir_builder *b = &z->k.b;
   nir_def *a = nir_i2f32(b, nir_iand_imm(b, pick(z), 0xfff)), *c = nir_i2f32(b, nir_iand_imm(b, pick(z), 0x7ff));
   nir_def *r;
   switch (rnd(z, 7)) {
   case 0: r = nir_fadd(b, a, c); break;
   case 1: r = nir_fmul(b, a, c); break;
   case 2: r = nir_ffma(b, a, c, nir_imm_float(b, 0.5f * (float)rnd(z, 9))); break;
   case 3: r = nir_fmax(b, nir_fadd(b, a, nir_imm_float(b, -100.25f)), c); break;
   case 4: r = nir_fmin(b, a, nir_fadd(b, c, nir_imm_float(b, 3.5f))); break;
   case 5: r = nir_fadd(b, nir_fneg(b, a), nir_fmul(b, c, nir_imm_float(b, 0.25f))); break;
   default: r = nir_fmul(b, nir_fadd(b, a, nir_imm_float(b, 1.5f)), nir_imm_float(b, (float)(1 + rnd(z, 7)) * 0.125f)); break;
   }
   return rnd(z, 2) ? nir_f2i32(b, r) : r;
}

static nir_def *compute5(struct fz *z)
{
   nir_builder *b = &z->k.b;
   if (z->mode == 4 && rnd(z, 100) < 14)
      return float5(z);
   nir_def *x = pick(z), *y = pick(z);
   switch (rnd(z, 30)) {
   case 0: return nir_iadd(b, x, y);
   case 1: return nir_isub(b, x, y);
   case 2: return nir_imul(b, x, y);
   case 3: return nir_iand(b, x, y);
   case 4: return nir_ior(b, x, y);
   case 5: return nir_ixor(b, x, y);
   case 6: return nir_ishl(b, x, y);
   case 7: return nir_ushr(b, x, y);
   case 8: return nir_ishr(b, x, y);
   case 9: return nir_ineg(b, x);
   case 10: return nir_inot(b, x);
   case 11: return nir_iadd_imm(b, x, rnd(z, 256));
   case 12: return nir_iadd_imm(b, x, (int)rnd32(z));
   case 13: return nir_ishl_imm(b, x, rnd(z, 32));
   case 14: return nir_ushr_imm(b, x, rnd(z, 32));
   case 15: return nir_ishr(b, x, nir_imm_int(b, rnd(z, 32)));
   case 16: return nir_imul_imm(b, x, rnd(z, 20) + 2);
   case 17: return nir_ixor(b, x, nir_imm_int(b, (int)rnd32(z)));
   case 18: return nir_iadd(b, nir_imul(b, x, y), pick(z));
   case 19:
   case 20: return nir_bcsel(b, cmp(z), x, y);
   case 21: return nir_iand_imm(b, x, rnd32(z));
   case 22: case 23: return z->mem_ok ? ld5(z) : nir_iadd(b, x, y);
   case 24: case 25: case 26: case 27: {
      if (z->ndiv >= 2)
         return nir_iadd(b, x, y);
      z->ndiv++;
      switch (rnd(z, 6)) {
      case 0: return nir_udiv(b, x, y);
      case 1: return nir_umod(b, x, y);
      case 2: return nir_idiv(b, x, y);
      case 3: return nir_irem(b, x, y);
      case 4: return nir_imod(b, x, y);
      default: return rnd(z, 2) ? nir_udiv_imm(b, x, 3 + rnd(z, 60)) : nir_imod(b, x, nir_imm_int(b, (int)rnd(z, 40) - 20));
      }
   }
   default: {            /* the 2-D ids of the dispatch */
      nir_def *id = nir_load_global_invocation_id(b, 32), *lid = nir_load_local_invocation_id(b), *wg = nir_load_workgroup_id(b);
      switch (rnd(z, 5)) {
      case 0: return nir_channel(b, id, 1);
      case 1: return nir_channel(b, lid, 0);
      case 2: return nir_channel(b, lid, 1);
      case 3: return nir_channel(b, wg, 0);
      default: return nir_iadd(b, nir_channel(b, wg, 1), nir_ishl_imm(b, nir_channel(b, lid, 1), 8));
      }
   }
   }
}

static void gen_block(struct fz *z, unsigned depth, bool in_loop, bool allow_store, unsigned nstmt);

static void gen_loop(struct fz *z, unsigned depth)
{
   nir_builder *b = &z->k.b;
   unsigned nl = 1 + rnd(z, 6);
   nir_variable *lv[6], *vj = kb_var(&z->k, "j");
   nir_def *n = nir_iand_imm(b, nir_ushr_imm(b, pick(z), rnd(z, 28)), 1 + rnd(z, 7));
   unsigned saved = z->nvars;
   for (unsigned q = 0; q < nl && z->nvars < 24; q++) {
      lv[q] = kb_var(&z->k, "lp");
      nir_store_var(b, lv[q], pick(z), 1);
      z->vars[z->nvars++] = lv[q];
   }
   nir_store_var(b, vj, nir_imm_int(b, 0), 1);
   nir_loop *loop = nir_push_loop(b);
   unsigned mark = z->np;
   nir_def *j = nir_load_var(b, vj);
   nir_break_if(b, nir_uge(b, j, n));
   push(z, j);
   gen_block(z, depth, true, false, 3 + rnd(z, 8));
   if (z->nvars - saved >= 2 && rnd(z, 3) == 0) {          /* swap two loop-carried values */
      unsigned a = saved + rnd(z, z->nvars - saved), c = saved + rnd(z, z->nvars - saved);
      nir_def *ta = nir_load_var(b, z->vars[a]), *tc = nir_load_var(b, z->vars[c]);
      nir_store_var(b, z->vars[a], tc, 1);
      nir_store_var(b, z->vars[c], ta, 1);
   }
   for (unsigned q = saved; q < z->nvars; q++)              /* every loop variable changes each trip (a real phi cycle) */
      if (rnd(z, 4) != 0)
         nir_store_var(b, z->vars[q], nir_iadd(b, nir_load_var(b, z->vars[q]), pick(z)), 1);
   nir_store_var(b, vj, nir_iadd_imm(b, j, 1), 1);
   nir_pop_loop(b, loop);
   z->np = mark;
   for (unsigned q = saved; q < z->nvars; q++)
      if (rnd(z, 5) != 0)
         push(z, nir_load_var(b, z->vars[q]));
}

static void gen_block(struct fz *z, unsigned depth, bool in_loop, bool allow_store, unsigned nstmt)
{
   nir_builder *b = &z->k.b;
   unsigned mark = z->np, nv0 = z->nvars;
   bool pure_ctx = in_loop && depth > 0;      /* inside an if in a loop: the if is if-converted, no memory access */
   bool saved_mem_ok = z->mem_ok;
   z->mem_ok = allow_store || (in_loop && !pure_ctx);
   for (unsigned s = 0; s < nstmt && z->budget > 0; s++) {
      z->budget--;
      unsigned r = rnd(z, 100);
      if (r < 40) {
         push(z, compute(z));
      } else if (r < 47) {
         if (allow_store || (in_loop && !pure_ctx))      /* memory access only where a flagged scope may hold it (E4 / E6) */
            push(z, z->mode ? ld5(z) : ldk(&z->k, rnd(z, 8)));
         else
            push(z, compute(z));
      } else if (r < 62) {
         if (z->nvars)
            nir_store_var(b, z->vars[rnd(z, z->nvars)], pick(z), 1);
      } else if (r < 70) {
         if (z->nvars)
            push(z, nir_load_var(b, z->vars[rnd(z, z->nvars)]));
      } else if (r < 77) {
         if (allow_store && z->mode == 4 && z->sites < 3 && rnd(z, 100) < 30) {         /* fuzz8: a vec4 / vec2 store (4 / 2 sites of 64 words) or a per-lane atomic on a site's words */
            nir_builder *bb = &z->k.b;
            unsigned kind = rnd(z, 3);
            if (kind == 0) {
               nir_def *v = nir_vec4(bb, pick(z), pick(z), pick(z), pick(z));
               kb_stw(&z->k, 1, nir_iadd_imm(bb, nir_ishl_imm(bb, z->lin, 4), 256 * z->sites), v, 16);
               z->sites += 4;
            } else if (kind == 1) {
               nir_def *v = nir_vec2(bb, pick(z), pick(z));
               kb_stw(&z->k, 1, nir_iadd_imm(bb, nir_ishl_imm(bb, z->lin, 3), 256 * z->sites), v, 8);
               z->sites += 2;
            } else {
               static const nir_atomic_op aops[6] = {nir_atomic_op_iadd, nir_atomic_op_umin, nir_atomic_op_imax, nir_atomic_op_iand, nir_atomic_op_ior, nir_atomic_op_ixor};
               nir_ssbo_atomic(bb, 32, nir_imm_int(bb, 1), nir_iadd_imm(bb, nir_ishl_imm(bb, z->lin, 2), 256 * z->sites), pick(z), .atomic_op = aops[rnd(z, 6)]);
               z->sites++;
            }
         } else if (allow_store && z->sites < 6) {
            if (z->mode && rnd(z, 3) == 0)
               st5(z, z->sites++, pick(z));
            else
               stk(&z->k, z->sites++, pick(z));
         }
         else
            push(z, compute(z));
      } else if (r < 90) {
         if (depth >= 3) {
            push(z, compute(z));
            continue;
         }
         nir_def *c = cmp(z);
         bool has_else = rnd(z, 2);
         nir_push_if(b, c);
         gen_block(z, depth + 1, in_loop, allow_store && !in_loop && (depth == 0 || (z->mode == 4 && depth == 1)), 1 + rnd(z, 5));   /* nest >= 2: pure arms (a phi needs the else, E6); fuzz8 lets nest 2 hold memory */
         if (has_else) {
            nir_push_else(b, NULL);
            gen_block(z, depth + 1, in_loop, allow_store && !in_loop && depth == 0, 1 + rnd(z, 5));      /* an else arm at nest 2 with side effects is refused (E6) */
         }
         nir_pop_if(b, NULL);
      } else if (r < 96) {
         if (!in_loop && depth <= 1 && z->nvars < 18)
            gen_loop(z, depth);
         else
            push(z, compute(z));
      } else {
         if (z->nvars >= 2) {
            unsigned a = rnd(z, z->nvars), c = rnd(z, z->nvars);
            nir_def *ta = nir_load_var(b, z->vars[a]), *tc = nir_load_var(b, z->vars[c]);
            nir_store_var(b, z->vars[a], tc, 1);
            nir_store_var(b, z->vars[c], ta, 1);
         }
      }
   }
   z->np = mark;
   z->nvars = nv0;       /* variables created in this scope (loop variables) are not initialised on the other paths */
   z->mem_ok = saved_mem_ok;
}

static unsigned g_fuzz_nargs;

static nir_shader *fuzz_build(uint64_t seed, unsigned *nout, int mode)
{
   char name[32];
   snprintf(name, sizeof name, mode == 4 ? "fz8_%u" : mode == 2 ? "fz7_%u" : mode ? "fz5_%u" : "fz%u", (unsigned)seed);
   struct fz *z = calloc(1, sizeof(*z));
   z->mode = mode;
   z->k = mode == 4 ? kb_begin_geom(name, 64, 1, 1) : mode ? kb_begin_geom(name, 8, 4, 1) : kb_begin(name);
   z->rng = seed * 0x2545f4914f6cdd1dull + 12345;
   z->wide = rnd(z, 5) == 0;
   z->budget = mode == 2 || mode == 4 ? 190 : 150;
   nir_builder *b = &z->k.b;
   if (mode) {
      nir_def *id = nir_load_global_invocation_id(b, 32);
      z->lin = mode == 4 ? nir_channel(b, id, 0) : nir_iadd(b, nir_imul_imm(b, nir_channel(b, id, 1), 16), nir_channel(b, id, 0));
      z->k.byte_off = nir_ishl_imm(b, z->lin, 2);       /* every access of the old helpers (ldk / stk) now goes to the linear index of the 16 x 4 dispatch */
      unsigned nb = 2 + rnd(z, 7);                      /* 2..8 buffers */
      z->slots[z->nslots++] = 0;
      for (unsigned s = 2; s < nb; s++)
         z->slots[z->nslots++] = s;
      if (mode == 2 && nb < 8) {                        /* S7: arguments by raw slots: two words per slot after the buffers */
         unsigned room = 2 * (8 - nb);
         z->nargs = rnd(z, 4) ? 1 + rnd(z, room < 12 ? room : 12) : 0;
      }
   }
   unsigned nv = 2 + rnd(z, 4);
   for (unsigned q = 0; q < 2 + rnd(z, 5); q++)
      push(z, mode ? ld5(z) : ldk(&z->k, rnd(z, 8)));
   for (unsigned q = 0; q < nv; q++) {
      z->vars[z->nvars] = kb_var(&z->k, "v");
      nir_store_var(b, z->vars[z->nvars++], pick(z), 1);
   }
   z->mem_ok = true;
   gen_block(z, 0, false, true, 8 + rnd(z, 30));
   nir_def *fin = pick(z);
   for (unsigned q = 0; q < 3; q++)
      fin = nir_ixor(b, nir_iadd(b, fin, pick(z)), nir_load_var(b, z->vars[rnd(z, z->nvars)]));
   stk(&z->k, z->sites++, fin);
   *nout = 64 * z->sites;
   g_fuzz_nargs = z->nargs;
   nir_shader *s = kb_finish(&z->k);
   free(z);
   return s;
}

/* ------------------------------------------------------------------ evaluate + compile + write */
static nir_shader *g_eval_nir;
static unsigned g_eval_nargs;
static unsigned g_eval_nout, g_in_words = AGX3C_IN_WORDS, g_xin_words = AGX3C_IN2_WORDS;

static nir_shader *g_raw_nir;          /* fix pass 1: the NIR as the generator / SPIR-V front end built it, BEFORE agx3c_run_pipeline (our idiv / continue / bool passes) */
static unsigned g_raw_ok = 1, g_raw_mismatch, g_raw_checked;
static bool g_raw_informational;

static bool eval_on(nir_shader *nir, const struct agx3c_io *io, uint32_t *out, char *err, size_t errsz)
{
   struct agx3c_bufs bufs = {0};
   bufs.buf[0] = (uint32_t *)io->x[0];
   bufs.words[0] = g_in_words;
   bufs.buf[1] = out;
   bufs.words[1] = g_eval_nout;
   bufs.args = io->args;
   bufs.nargs = g_eval_nargs;
   for (unsigned s = 2; s < 8; s++)
      if (io->x[s]) {
         bufs.buf[s] = (uint32_t *)io->x[s];
         bufs.words[s] = g_xin_words;
      }
   struct agx3c_thread t;
   memcpy(t.gid, io->gid, sizeof t.gid);
   memcpy(t.lid, io->lid, sizeof t.lid);
   memcpy(t.wg, io->wg, sizeof t.wg);
   memcpy(t.local, io->local, sizeof t.local);
   memcpy(t.grid, io->grid, sizeof t.grid);
   return agx3c_nir_eval_thread(nir, &bufs, &t, err, errsz);
}

static void eval_ref(const struct agx3c_io *io, uint32_t gid)
{
   char err[256];
   uint32_t *tmp = NULL;
   if (g_raw_nir && g_raw_ok) {                          /* the independent reference: the unlowered NIR on a copy of the output buffer */
      tmp = malloc(g_eval_nout * sizeof(uint32_t));
      memcpy(tmp, io->out, g_eval_nout * sizeof(uint32_t));
      if (!eval_on(g_raw_nir, io, tmp, err, sizeof err)) {
         if (getenv("AGX3C_RAW_DEBUG"))
            fprintf(stderr, "raw-eval unavailable: %s\n", err);
         g_raw_ok = 0;                                   /* the evaluator cannot run the raw NIR (an intrinsic it does not model): the lowered evaluation stays the reference */
         free(tmp);
         tmp = NULL;
      }
   }
   if (!eval_on(g_eval_nir, io, io->out, err, sizeof err)) {
      fprintf(stderr, "evaluator: %s\n", err);
      exit(3);
   }
   if (tmp) {
      g_raw_checked++;
      if (memcmp(tmp, io->out, g_eval_nout * sizeof(uint32_t))) {
         g_raw_mismatch++;                               /* our lowering changed the meaning of the program: the unlowered result is the expected one, so the interpreter run of the listing fails */
         if (!g_raw_informational)                       /* GLSL (mode 3): Mesa's own float optimisation of non-exact NIR (fma contraction: h04_float, 1 ulp) is allowed to differ: counted, not enforced */
            memcpy(io->out, tmp, g_eval_nout * sizeof(uint32_t));
      }
      free(tmp);
   }
}

static unsigned g_gen_nargs;
/* S7 GLSL front end: dispatch geometry and buffer sizes given on the command line (0 = the mode's defaults) */
static unsigned g_geom_grid[3], g_geom_local[3], g_geom_in, g_geom_xin;
nir_shader *agx3c_spirv_to_nir(const char *path);
     /* mode 2: argument words of the program being compiled (set by the caller) */

static int one(const char *name, const char *desc, nir_shader *s, unsigned nout, const char *out, unsigned nseeds, bool print, int mode)
{
   g_raw_nir = getenv("AGX3C_NO_RAW_EVAL") ? NULL : nir_shader_clone(NULL, s);
   g_raw_informational = mode == 3;
   if (!agx3c_run_pipeline(s, false)) {
      printf("%s: pipeline failed\n", name);
      return 1;
   }
   if (getenv("AGX3C_TEST_CORRUPT_LOWERED")) {      /* test hook (tests/test_fix1_fuzz.py): a "bug of our lowering passes": the first ixor of the lowered NIR becomes an ior */
      nir_foreach_function_impl(impl, s)
         nir_foreach_block(blk, impl)
            nir_foreach_instr(ins, blk)
               if (ins->type == nir_instr_type_alu && nir_instr_as_alu(ins)->op == nir_op_ixor && !getenv("AGX3C_CORRUPTED")) {
                  nir_instr_as_alu(ins)->op = nir_op_ior;
                  setenv("AGX3C_CORRUPTED", "1", 1);
               }
   }
   if (getenv("AGX3C_FUZZ_NIR"))
      nir_print_shader(s, stderr);
   g_eval_nir = s;           /* the lowered NIR is what the back end consumes: evaluate exactly that */
   g_eval_nout = nout;
   for (unsigned q = 0; q < 3; q++)
      agx3_opts.grid[q] = g_geom_grid[0] ? g_geom_grid[q] : mode == 4 ? (q == 0 ? 64 : 1) : mode ? (q == 0 ? 16 : q == 1 ? 4 : 1) : (q == 0 ? 64 : 1);
   struct agx3_func fn;
   struct agx3_shader_info info;
   char err[512];
   agx3_func_init(&fn);
   if (!agx3_compile_shader(s, &fn, &info, err, sizeof err)) {
      printf("%s: error: %s\n", name, err);
      agx3_func_free(&fn);
      return 1;
   }
   struct agx3c_kernel k = {name, desc, nout, info.nbuf < 2 ? 2 : info.nbuf, 0, 0, NULL, eval_ref};
   k.nargs = g_gen_nargs;
   g_eval_nargs = g_gen_nargs;
   if (mode) {                  /* fuzz5: a 16 x 4 dispatch in 8 x 4 groups, a 128-word in buffer, 80-word extra buffers; fuzz8: 64 x 1 in one group (per-lane atomics need a one-dimensional dispatch) */
      k.grid[0] = mode == 4 ? 64 : 16, k.grid[1] = mode == 4 ? 1 : 4, k.grid[2] = 1;
      k.local[0] = mode == 4 ? 64 : 8, k.local[1] = mode == 4 ? 1 : 4, k.local[2] = 1;
      k.in_words = 128;
      k.xin_words = 80;
      g_in_words = 128;
      g_xin_words = 80;
   }
   if (g_geom_grid[0]) {
      for (unsigned q = 0; q < 3; q++)
         k.grid[q] = g_geom_grid[q], k.local[q] = g_geom_local[q];
      k.in_words = g_in_words = g_geom_in;
      k.xin_words = g_xin_words = g_geom_xin;
   }
   char hdr[1024];
   snprintf(hdr, sizeof hdr,
            "; agx3c S4 %s: %s\n; layout ktab (main only); register allocation policy %s\n; info: nbuf=%u frame_words=%u num_gprs=%u ninstr=%u\n"
            "; nothing in this listing has run on hardware\n", name, desc,
            agx3_opts.ra_policy == AGX3_RA_CORPUS ? "corpus" : agx3_opts.ra_policy == AGX3_RA_TRIVIAL ? "trivial" : "compact",
            info.nbuf, info.frame_words, info.num_gprs, info.ninstr);
   if (print)
      agx3_print_func(stdout, &fn, hdr);
   if (out) {
      char path[1024];
      mkdir(out, 0777);
      snprintf(path, sizeof path, "%s/%s.agx3s", out, name);
      FILE *f = fopen(path, "w");
      if (!f) {
         perror(path);
         return 1;
      }
      agx3_print_func(f, &fn, hdr);
      fclose(f);
      snprintf(path, sizeof path, "%s/%s.json", out, name);
      agx3c_write_json(path, &k, &info, nseeds);
   }
   printf("%s: ok, %u instructions, %u registers, %u phi copies coalesced, %u live at most", name, info.ninstr, info.num_gprs,
          fn.ra_copies_removed, fn.ra_pressure);
   if (mode == 2 || mode == 4)
      printf(", ra_limit %u, spilled %u, frame %u, args %u", agx3_opts.ra_limit, info.nspill_webs, info.frame_words, info.arg_words);
   if (g_raw_nir)
      printf(", raw-eval %s checked %u mismatch %u", g_raw_ok ? "on" : "unavailable", g_raw_checked, g_raw_mismatch);
   printf("\n");
   agx3_func_free(&fn);
   return 0;
}

int agx3c_s4_main(int argc, char **argv)
{
   const char *out = NULL, *which = NULL;
   unsigned nseeds = 4, from = 0, count = 1;
   bool print = false, fuzz = !strcmp(argv[1], "fuzz") || !strcmp(argv[1], "fuzz5") || !strcmp(argv[1], "fuzz7") || !strcmp(argv[1], "fuzz8");
   int fmode = !strcmp(argv[1], "fuzz8") ? 4 : !strcmp(argv[1], "fuzz7") ? 2 : !strcmp(argv[1], "fuzz5");
   for (int i = 2; i < argc; i++) {
      if (!strcmp(argv[i], "--out") && i + 1 < argc)
         out = argv[++i];
      else if (!strcmp(argv[i], "--seeds") && i + 1 < argc)
         nseeds = atoi(argv[++i]);
      else if (!strcmp(argv[i], "--from") && i + 1 < argc)
         from = atoi(argv[++i]);
      else if (!strcmp(argv[i], "--count") && i + 1 < argc)
         count = atoi(argv[++i]);
      else if (!strcmp(argv[i], "--print"))
         print = true;
      else
         which = argv[i];
   }
   glsl_type_singleton_init_or_ref();
   if (fuzz) {
      int rc = 0;
      for (unsigned q = 0; q < count; q++) {
         /* one child per program: the S0 pipeline (Mesa's NIR passes) aborts on a few shapes (a nested copy of an enclosing condition folds to a
          * 1-bit constant that its bool lowering rejects); that is an S0 matter, reported as such, and must not stop the run */
         fflush(stdout);
         fflush(stderr);
         pid_t pid = fork();
         if (pid == 0) {
            unsigned nout;
            nir_shader *s = fuzz_build(from + q, &nout, fmode);
            char name[32];
            snprintf(name, sizeof name, fmode == 4 ? "fz8_%u" : fmode == 2 ? "fz7_%u" : fmode ? "fz5_%u" : "fz%u", from + q);
            if (fmode == 2 || fmode == 4) {            /* S7: a register limit per program (the S6 stack path in most of them) and the argument words fuzz_build chose */
               static const unsigned lim[8] = {0, 0, 12, 9, 7, 6, 5, 4}, lim8[8] = {0, 0, 0, 14, 12, 10, 9, 8};      /* fuzz8 keeps room for the pair / quad tuples */
               uint64_t h = (from + q) * 0x9e3779b97f4a7c15ull;
               if (!agx3_opts.ra_limit)
                  agx3_opts.ra_limit = (fmode == 4 ? lim8 : lim)[(h >> 40) & 7];
               g_gen_nargs = g_fuzz_nargs;
            }
            int r = one(name, fmode == 4 ? "random program (agx3c fuzz8)" : fmode == 2 ? "random program (agx3c fuzz7)" : fmode ? "random program (agx3c fuzz5)" : "random program (agx3c fuzz)", s, nout, out, nseeds, print, fmode);
            fflush(stdout);
            _exit(r);
         }
         int st = 0;
         waitpid(pid, &st, 0);
         if (WIFSIGNALED(st) || !WIFEXITED(st)) {
            printf(fmode == 4 ? "fz8_%u: error: S0 pipeline abort (signal %d): not an allocator failure\n" : fmode == 2 ? "fz7_%u: error: S0 pipeline abort (signal %d): not an allocator failure\n" : fmode ? "fz5_%u: error: S0 pipeline abort (signal %d): not an allocator failure\n" : "fz%u: error: S0 pipeline abort (signal %d): not an allocator failure\n",
                   from + q, WIFSIGNALED(st) ? WTERMSIG(st) : 0);
            rc |= 1;
         } else
            rc |= WEXITSTATUS(st);
      }
      return rc ? 1 : 0;
   }
   if (!strcmp(argv[1], "glsl")) {      /* S7: agx3c glsl FILE.spv --grid X,Y,Z --local X,Y,Z --nout N [--in-words N --xin-words N --args N --out DIR --seeds N] */
      unsigned nout = 64;
      g_geom_grid[0] = 64, g_geom_grid[1] = g_geom_grid[2] = 1;
      g_geom_local[0] = 64, g_geom_local[1] = g_geom_local[2] = 1;
      g_geom_in = AGX3C_IN_WORDS, g_geom_xin = AGX3C_IN2_WORDS;
      const char *spv = NULL;
      for (int i = 2; i < argc; i++) {
         if (!strcmp(argv[i], "--grid") && i + 1 < argc)
            sscanf(argv[++i], "%u,%u,%u", &g_geom_grid[0], &g_geom_grid[1], &g_geom_grid[2]);
         else if (!strcmp(argv[i], "--local") && i + 1 < argc)
            sscanf(argv[++i], "%u,%u,%u", &g_geom_local[0], &g_geom_local[1], &g_geom_local[2]);
         else if (!strcmp(argv[i], "--nout") && i + 1 < argc)
            nout = atoi(argv[++i]);
         else if (!strcmp(argv[i], "--in-words") && i + 1 < argc)
            g_geom_in = atoi(argv[++i]);
         else if (!strcmp(argv[i], "--xin-words") && i + 1 < argc)
            g_geom_xin = atoi(argv[++i]);
         else if (!strcmp(argv[i], "--args") && i + 1 < argc)
            g_gen_nargs = atoi(argv[++i]);
         else if (argv[i][0] != '-' && !spv)
            spv = argv[i];
      }
      if (!spv) {
         fprintf(stderr, "usage: agx3c glsl FILE.spv [--grid X,Y,Z --local X,Y,Z --nout N --in-words N --xin-words N --args N --out DIR --seeds N]\n");
         return 2;
      }
      g_in_words = g_geom_in;
      g_xin_words = g_geom_xin;
      nir_shader *s = agx3c_spirv_to_nir(spv);
      if (!s) {
         printf("%s: error: unsupported: the SPIR-V does not translate to NIR in this build\n", spv);
         return 1;
      }
      const char *base = strrchr(spv, '/');
      char name[64];
      snprintf(name, sizeof name, "%s", base ? base + 1 : spv);
      char *dot = strchr(name, '.');
      if (dot)
         *dot = 0;
      return one(name, "GLSL compute (glslangValidator -> SPIR-V -> spirv_to_nir)", s, nout, out, nseeds, print, 3);
   }
   if (!which || !strcmp(which, "list")) {
      for (const struct agx3_extra *x = agx3_s4_kernels; x->name; x++)
         printf("%s  %s\n", x->name, x->desc);
      return 0;
   }
   for (const struct agx3_extra *x = agx3_s4_kernels; x->name; x++)
      if (!strcmp(which, x->name)) {
         nir_shader *s = x->build();
         int rc = one(x->name, x->desc, s, x->nout, out, nseeds, print, 0);
         ralloc_free(s);
         return rc;
      }
   fprintf(stderr, "no S4 kernel %s\n", which);
   return 2;
}
