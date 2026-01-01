// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c S5: integer divide and modulo (design 7.1 step 4, ISA reference section 8).
 *
 * No hardware-proven divide sequence exists for the integer ops: the reference only says the compiler expands them into library sequences (it uses frcp,
 * whose 1-ulp error makes a float-based expansion inexact; the kernels rcp / rsqrt never passed on hardware). So the divide is lowered here to the exact
 * shift / compare / subtract sequence: 32 unrolled steps of restoring division on the magnitudes, nothing but ops with hardware kernels (shifts, compare,
 * isel, isub, ior). About 550 instructions per division after selection; a udiv and a umod of the same operands share one sequence (CSE).
 *
 * Semantics for a zero divisor and for INT_MIN / -1: the API promises nothing (Metal and Vulkan: undefined result, no trap). The choice here is the one
 * of NIR's own constant folder (nir_opcodes.py: udiv / umod / idiv / irem / imod give 0), so that a division folded at compile time and one executed
 * at run time agree:   x / 0 = 0,  x % 0 = 0,  INT_MIN / -1 = 0,  INT_MIN % -1 = 0.
 * imod is the floor-style modulus of NIR (the result has the sign of the divisor), irem the truncated remainder. Tests: kernels/k16_divide.c and the
 * `divide` fuzz mode compare every result with a C reference that implements the same rules.
 *
 * Runs after nir_lower_alu_to_scalar (scalar operands) and before the bool lowering (it builds 1-bit compares). Unsigned divisions by a constant power
 * of two and divisions of two constants are left to nir_opt_algebraic / nir_opt_constant_folding.
 *
 * Division by any other constant (CAPTURE-G-COMPILER.md section 14, oracle kernels tools/agx3c/capg/tests/s14_oracle/d_*.hlsl): Apple's compiler
 * (LLVM) emits the multiply-high forms, op11724 (32 x 32 -> 64, the high word of the register pair; source modifier 0x8 = signed):
 *   u / 3   = umulhi(x, 0xaaaaaaab) >> 1              u / 7 = (((x - t) >> 1) + t) >> 2, t = umulhi(x, 0x24924925)    (the "add" form of a 33-bit magic)
 *   s / 3   = q + (q >>> 31), q = imulhi(x, 0x55555556)    s / 7 = q + (q >>> 31), q = (imulhi(x, 0x92492493) + x) >> 2
 *   s / 16  = (x + ((x >> 31) >>> 28)) >> 4              u / 16, u % 16: shift, and (nir_opt_algebraic)
 *   x % d   = x - (x / d) * d (imul)
 * The magic numbers are Hacker's Delight 10-1 / 10-2 (magic / magicu, the algorithms of LLVM's SignedDivisionByConstantInfo /
 * UnsignedDivisionByConstantInfo). The zero / INT_MIN / -1 rules above hold for the constant forms too (x / 0 folds to 0 here).
 */
#include "nir.h"
#include "nir_builder.h"
#include "agx3c_kernels.h"
#include "util/u_math.h"

static nir_def *udivmod(nir_builder *b, nir_def *n, nir_def *d, nir_def **rem)
{
   nir_def *q = nir_imm_int(b, 0), *r = nir_imm_int(b, 0);
   for (unsigned i = 0; i < 32; i++) {
      nir_def *carry = nir_ushr_imm(b, n, 31);           /* the next dividend bit, msb first */
      n = nir_ishl_imm(b, n, 1);
      nir_def *top = nir_ilt_imm(b, r, 0);               /* r has bit 31 set: the shifted value has 33 bits and is certainly >= d */
      nir_def *r2 = nir_ior(b, nir_ishl_imm(b, r, 1), carry);
      nir_def *c = nir_ior(b, nir_uge(b, r2, d), top);
      r = nir_bcsel(b, c, nir_isub(b, r2, d), r2);
      q = nir_ior(b, nir_ishl_imm(b, q, 1), nir_b2i32(b, c));
   }
   *rem = r;
   return q;
}

/* Hacker's Delight figure 10-1 (signed magic, 2 <= |d|, d not a power of two) */
static void magic_s(int32_t d, int32_t *M, unsigned *sh)
{
   const uint32_t two31 = 0x80000000u;
   uint32_t ad = d < 0 ? (uint32_t)-(int64_t)d : (uint32_t)d;
   uint32_t t = two31 + ((uint32_t)d >> 31);
   uint32_t anc = t - 1 - t % ad;
   unsigned p = 31;
   uint32_t q1 = two31 / anc, r1 = two31 - q1 * anc, q2 = two31 / ad, r2 = two31 - q2 * ad, delta;
   do {
      p++;
      q1 *= 2; r1 *= 2;
      if (r1 >= anc) { q1++; r1 -= anc; }
      q2 *= 2; r2 *= 2;
      if (r2 >= ad) { q2++; r2 -= ad; }
      delta = ad - r2;
   } while (q1 < delta || (q1 == delta && r1 == 0));
   *M = (int32_t)(q2 + 1);
   if (d < 0)
      *M = -*M;
   *sh = p - 32;
}

/* Hacker's Delight figure 10-2 (unsigned magic, d >= 2, not a power of two): *add = the 33-bit magic, used through the (x - t) / 2 + t form */
static void magic_u(uint32_t d, uint32_t *M, unsigned *sh, bool *add)
{
   unsigned p = 31;
   uint32_t nc = 0xffffffffu - (uint32_t)(-(int64_t)d) % d;
   uint32_t q1 = 0x80000000u / nc, r1 = 0x80000000u - q1 * nc, q2 = 0x7fffffffu / d, r2 = 0x7fffffffu - q2 * d, delta;
   *add = false;
   do {
      p++;
      if (r1 >= nc - r1) { q1 = 2 * q1 + 1; r1 = 2 * r1 - nc; }
      else { q1 = 2 * q1; r1 = 2 * r1; }
      if (r2 + 1 >= d - r2) {
         if (q2 >= 0x7fffffffu) *add = true;
         q2 = 2 * q2 + 1; r2 = 2 * r2 + 1 - d;
      } else {
         if (q2 >= 0x80000000u) *add = true;
         q2 = 2 * q2; r2 = 2 * r2 + 1;
      }
      delta = d - 1 - r2;
   } while (p < 64 && (q1 < delta || (q1 == delta && r1 == 0)));
   *M = q2 + 1;
   *sh = p - 32;
}

static nir_def *udiv_const(nir_builder *b, nir_def *n, uint32_t d)
{
   if (!(d & (d - 1)))
      return nir_ushr_imm(b, n, util_logbase2(d));
   if (d > 0x80000000u)
      return nir_b2i32(b, nir_uge_imm(b, n, d));
   uint32_t M;
   unsigned sh;
   bool add;
   magic_u(d, &M, &sh, &add);
   if (add && !(d & 1)) {                 /* even divisor with a 33-bit magic: x >> tz first (x < 2^(32-tz) then) */
      unsigned z = util_logbase2(d & (0u - d));
      return udiv_const(b, nir_ushr_imm(b, n, z), d >> z);
   }
   nir_def *t = nir_umul_high(b, n, nir_imm_int(b, (int32_t)M));
   if (!add)
      return sh ? nir_ushr_imm(b, t, sh) : t;
   nir_def *q = nir_iadd(b, nir_ushr_imm(b, nir_isub(b, n, t), 1), t);
   return sh > 1 ? nir_ushr_imm(b, q, sh - 1) : q;
}

/* truncated quotient; d not 0, 1, -1, INT_MIN */
static nir_def *idiv_const(nir_builder *b, nir_def *n, int32_t d)
{
   uint32_t ad = d < 0 ? (uint32_t)-(int64_t)d : (uint32_t)d;
   nir_def *q;
   if (!(ad & (ad - 1))) {
      unsigned k = util_logbase2(ad);
      nir_def *bias = nir_ushr_imm(b, nir_ishr_imm(b, n, 31), 32 - k);
      q = nir_ishr_imm(b, nir_iadd(b, n, bias), k);
      return d < 0 ? nir_ineg(b, q) : q;
   }
   int32_t M;
   unsigned sh;
   magic_s(d, &M, &sh);
   q = nir_imul_high(b, n, nir_imm_int(b, M));
   if (d > 0 && M < 0)
      q = nir_iadd(b, q, n);
   if (d < 0 && M > 0)
      q = nir_isub(b, q, n);
   if (sh)
      q = nir_ishr_imm(b, q, sh);
   return nir_iadd(b, q, nir_ushr_imm(b, q, 31));
}

static nir_def *lower_const(nir_builder *b, nir_op op, nir_def *n, uint32_t k)
{
   int32_t d = (int32_t)k;
   switch (op) {
   case nir_op_udiv:
      return k == 0 ? nir_imm_int(b, 0) : udiv_const(b, n, k);
   case nir_op_umod:
      if (k == 0) return nir_imm_int(b, 0);
      if (!(k & (k - 1))) return nir_iand_imm(b, n, k - 1);
      return nir_isub(b, n, nir_imul_imm(b, udiv_const(b, n, k), k));
   default: break;
   }
   nir_def *q, *r;
   if (d == 0)
      return nir_imm_int(b, 0);
   if (d == 1 || d == -1) {
      if (op != nir_op_idiv)
         return nir_imm_int(b, 0);
      return d == 1 ? n : nir_bcsel(b, nir_ieq_imm(b, n, INT32_MIN), nir_imm_int(b, 0), nir_ineg(b, n));
   }
   if (d == INT32_MIN) {
      nir_def *is_min = nir_ieq_imm(b, n, INT32_MIN);
      if (op == nir_op_idiv)
         return nir_b2i32(b, is_min);
      r = nir_bcsel(b, is_min, nir_imm_int(b, 0), n);       /* |n| < 2^31 for every other n */
      if (op == nir_op_irem)
         return r;
      return nir_bcsel(b, nir_ilt_imm(b, n, 0), nir_iadd(b, r, nir_imm_int(b, INT32_MIN)), r);  /* imod: the sign of the divisor (negative): n > 0 -> n + INT_MIN */
   }
   uint32_t ad = d < 0 ? (uint32_t)-(int64_t)d : (uint32_t)d;
   if (op != nir_op_idiv && !(ad & (ad - 1))) {          /* x - ((x + bias) & -|d|): the remainder of a power of two without the multiply */
      unsigned k = util_logbase2(ad);
      nir_def *bias = nir_ushr_imm(b, nir_ishr_imm(b, n, 31), 32 - k);
      r = nir_isub(b, n, nir_iand_imm(b, nir_iadd(b, n, bias), (uint32_t)-(int64_t)ad));
   } else {
      q = idiv_const(b, n, d);
      if (op == nir_op_idiv)
         return q;
      r = nir_isub(b, n, nir_imul_imm(b, q, d));
   }
   if (op == nir_op_irem)
      return r;
   nir_def *adj = nir_iand(b, nir_ine_imm(b, r, 0), nir_ixor(b, nir_ilt_imm(b, r, 0), nir_ilt_imm(b, nir_imm_int(b, d), 0)));
   return nir_bcsel(b, adj, nir_iadd_imm(b, r, d), r);
}

static bool lower(nir_builder *b, nir_alu_instr *alu, void *data)
{
   bool const_only = data != NULL;
   nir_op op = alu->op;
   if (op != nir_op_udiv && op != nir_op_umod && op != nir_op_idiv && op != nir_op_irem && op != nir_op_imod)
      return false;
   if (alu->def.bit_size != 32 || alu->def.num_components != 1)
      return false;
   /* a component of a vector source (gpubench vs_draw: `drawIndex % 100u` with drawIndex = .x of a vec4 load_ubo, M2-PREP 58): the channel is taken out first */
   nir_scalar ns = nir_scalar_chase_movs(nir_get_scalar(alu->src[0].src.ssa, alu->src[0].swizzle[0]));
   nir_scalar ds = nir_scalar_chase_movs(nir_get_scalar(alu->src[1].src.ssa, alu->src[1].swizzle[0]));
   bool unsgn = op == nir_op_udiv || op == nir_op_umod;
   if (nir_scalar_is_const(ns) && nir_scalar_is_const(ds))
      return false;
   if (unsgn && nir_scalar_is_const(ds)) {
      uint32_t k = (uint32_t)nir_scalar_as_uint(ds);
      if (k && !(k & (k - 1)))
         return false;
   }
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *n = nir_channel(b, alu->src[0].src.ssa, alu->src[0].swizzle[0]), *d = nir_channel(b, alu->src[1].src.ssa, alu->src[1].swizzle[0]);
   if (nir_scalar_is_const(ds)) {
      nir_def_replace(&alu->def, lower_const(b, op, n, (uint32_t)nir_scalar_as_uint(ds)));
      return true;
   }
   if (const_only)
      return false;
   nir_def *rem, *res;
   if (unsgn) {
      nir_def *q = udivmod(b, n, d, &rem);
      res = nir_bcsel(b, nir_ieq_imm(b, d, 0), nir_imm_int(b, 0), op == nir_op_udiv ? q : rem);
   } else {
      nir_def *nneg = nir_ilt_imm(b, n, 0), *dneg = nir_ilt_imm(b, d, 0);
      nir_def *an = nir_bcsel(b, nneg, nir_ineg(b, n), n), *ad = nir_bcsel(b, dneg, nir_ineg(b, d), d);
      nir_def *q = udivmod(b, an, ad, &rem);
      nir_def *bad = nir_ior(b, nir_ieq_imm(b, d, 0), nir_iand(b, nir_ieq_imm(b, n, INT32_MIN), nir_ieq_imm(b, d, -1)));
      nir_def *v;
      if (op == nir_op_idiv) {
         v = nir_bcsel(b, nir_ixor(b, nneg, dneg), nir_ineg(b, q), q);
      } else {
         nir_def *rs = nir_bcsel(b, nneg, nir_ineg(b, rem), rem);      /* truncated remainder: the sign of the dividend */
         if (op == nir_op_irem)
            v = rs;
         else {
            nir_def *adj = nir_iand(b, nir_ine_imm(b, rs, 0), nir_ixor(b, nneg, dneg));
            v = nir_bcsel(b, adj, nir_iadd(b, rs, d), rs);
         }
      }
      res = nir_bcsel(b, bad, nir_imm_int(b, 0), v);
   }
   nir_def_replace(&alu->def, res);
   return true;
}

bool agx3c_lower_idiv(nir_shader *shader)
{
   return nir_shader_alu_pass(shader, lower, nir_metadata_control_flow, NULL);
}

/* the constant divisors only: the DXIL front end runs it before its first nir_opt_algebraic, whose power-of-two rules (idiv -> imul(isign(a), ...)) would
 * otherwise take them first (section 14) */
bool agx3c_lower_idiv_const(nir_shader *shader)
{
   static const int one = 1;
   return nir_shader_alu_pass(shader, lower, nir_metadata_control_flow, (void *)&one);
}
