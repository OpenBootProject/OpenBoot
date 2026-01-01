// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c S1: extra straight-line test kernels, built here so that the back end's paths that k01..k07 do not reach are run in the
 * interpreter as well (they are NOT hardware kernels and not part of the S0 registry). The Python test holds the references.
 *
 *   x01 int       isub inot ineg iand ior ixor iadd-small-imm imul imad(swapped), store offsets that fold into the index
 *   x02 cmp       all six integer compares, b2i32, bool and / or / xor / not, nested bcsel, compare with a constant
 *   x03 addr      constant address, address leaf = register, general byte offset (index = off >> 2), load byte offset
 *   x04 sr        thread id y/z, workgroup id, a thread id stored directly, a thread id used by ALU ops
 *   x05 float     fneg folded into fadd on both sides, a shared fneg, fabs, fmin, f2u32, u2f, large store offsets
 */
#include "nir.h"
#include "nir_builder.h"
#include "kb.h"
#include "agx3_extra.h"

static nir_def *at(struct kb *k, unsigned bytes) { return nir_iadd_imm(&k->b, k->byte_off, bytes); }

static nir_shader *build_x01(void)
{
   struct kb k = kb_begin("x01");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_def *n = kb_ld(&k, 0, at(&k, 4));
   kb_st(&k, 1, k.byte_off, nir_ixor(b, nir_isub(b, a, n), nir_inot(b, a)));
   kb_st(&k, 1, at(&k, 256), nir_iadd(b, nir_ineg(b, n), nir_iand(b, a, n)));
   kb_st(&k, 1, at(&k, 512), nir_ixor(b, nir_ior(b, a, nir_imm_int(b, 0x0f0f0f0f)), nir_iadd_imm(b, a, 77)));
   kb_st(&k, 1, at(&k, 768), nir_iadd(b, a, nir_imul_imm(b, n, 3)));
   kb_st(&k, 1, at(&k, 1024), nir_imul(b, a, n));
   return kb_finish(&k);
}

static nir_shader *build_x02(void)
{
   struct kb k = kb_begin("x02");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_def *c = kb_ld(&k, 2, k.byte_off);
   nir_def *s = nir_b2i32(b, nir_ieq(b, a, c));
   s = nir_iadd(b, s, nir_imul_imm(b, nir_b2i32(b, nir_ine(b, a, c)), 2));
   s = nir_iadd(b, s, nir_imul_imm(b, nir_b2i32(b, nir_ilt(b, a, c)), 4));
   s = nir_iadd(b, s, nir_imul_imm(b, nir_b2i32(b, nir_ige(b, a, c)), 8));
   s = nir_iadd(b, s, nir_imul_imm(b, nir_b2i32(b, nir_ult(b, a, c)), 16));
   s = nir_iadd(b, s, nir_imul_imm(b, nir_b2i32(b, nir_uge(b, a, c)), 32));
   kb_st(&k, 1, k.byte_off, s);
   nir_def *both = nir_iand(b, nir_ult(b, a, c), nir_ilt(b, a, c));
   nir_def *inner = nir_bcsel(b, nir_inot(b, nir_ieq(b, a, c)), nir_imm_int(b, 222), nir_imm_int(b, 333));
   kb_st(&k, 1, at(&k, 256), nir_bcsel(b, both, nir_imm_int(b, 111), inner));
   nir_def *z = nir_ixor(b, nir_ult(b, a, c), nir_ieq_imm(b, a, 0));
   kb_st(&k, 1, at(&k, 512), nir_iadd(b, nir_b2i32(b, nir_ior(b, z, nir_ine_imm(b, c, 5))), nir_b2i32(b, nir_inot(b, z))));
   return kb_finish(&k);
}

static nir_shader *build_x03(void)
{
   struct kb k = kb_begin("x03");
   nir_builder *b = &k.b;
   nir_def *c = kb_ld(&k, 2, k.byte_off);
   nir_def *lo = nir_iand_imm(b, c, 7);
   kb_st(&k, 1, k.byte_off, nir_ixor(b, kb_ld(&k, 0, at(&k, 32)), kb_ld(&k, 0, nir_imm_int(b, 12))));
   kb_st(&k, 1, at(&k, 256), kb_ld(&k, 0, nir_ishl_imm(b, lo, 2)));                 /* leaf = a register */
   kb_st(&k, 1, at(&k, 512), kb_ld(&k, 0, nir_iand_imm(b, c, 28)));                 /* general byte offset */
   return kb_finish(&k);
}

static nir_shader *build_x04(void)
{
   struct kb k = kb_begin("x04");
   nir_builder *b = &k.b;
   nir_def *id = nir_load_global_invocation_id(b, 32);
   nir_def *wg = nir_load_workgroup_id(b);
   nir_def *x = nir_channel(b, id, 0), *y = nir_channel(b, id, 1), *z = nir_channel(b, id, 2);
   nir_def *v = nir_iadd(b, nir_iadd(b, x, nir_imul_imm(b, y, 7)), nir_imul_imm(b, nir_channel(b, wg, 0), 3));
   kb_st(&k, 1, k.byte_off, nir_iadd(b, v, nir_imul_imm(b, z, 5)));
   kb_st(&k, 1, at(&k, 256), x);        /* the thread id as store data */
   kb_st(&k, 1, at(&k, 512), nir_iadd_imm(b, y, 9));
   return kb_finish(&k);
}

static nir_shader *build_x05(void)
{
   struct kb k = kb_begin("x05");
   nir_builder *b = &k.b;
   nir_def *x = nir_i2f32(b, kb_ld(&k, 0, k.byte_off));
   nir_def *y = nir_u2f32(b, kb_ld(&k, 2, k.byte_off));
   kb_st(&k, 1, k.byte_off, nir_fadd(b, x, nir_fneg(b, y)));
   kb_st(&k, 1, at(&k, 256), nir_fadd(b, nir_fneg(b, x), y));
   kb_st(&k, 1, at(&k, 512), nir_fabs(b, nir_fmul(b, x, nir_fneg(b, y))));
   kb_st(&k, 1, at(&k, 768), nir_f2u32(b, nir_fabs(b, nir_fmul(b, x, nir_imm_float(b, 0.001f)))));
   kb_st(&k, 1, at(&k, 1024), nir_fmin(b, x, y));
   nir_def *n = nir_fneg(b, x);
   kb_st(&k, 1, at(&k, 1280), n);                       /* the fneg has a real use as well as a folded one */
   kb_st(&k, 1, at(&k, 1536), nir_fadd(b, y, n));
   return kb_finish(&k);
}

/* ---- constructs that must be rejected cleanly (agx3c unsupported) ---- */
static nir_shader *build_u_fcmp(void)
{
   struct kb k = kb_begin("u_fcmp");
   nir_builder *b = &k.b;
   nir_def *x = nir_i2f32(b, kb_ld(&k, 0, k.byte_off)), *y = nir_u2f32(b, kb_ld(&k, 2, k.byte_off));
   kb_st(&k, 1, k.byte_off, nir_bcsel(b, nir_flt(b, x, y), nir_imm_int(b, 1), nir_imm_int(b, 2)));
   return kb_finish(&k);
}

static nir_shader *build_u_imin(void)
{
   struct kb k = kb_begin("u_imin");
   nir_builder *b = &k.b;
   kb_st(&k, 1, k.byte_off, nir_imin(b, kb_ld(&k, 0, k.byte_off), kb_ld(&k, 2, k.byte_off)));
   return kb_finish(&k);
}

static nir_shader *build_u_frcp(void)
{
   struct kb k = kb_begin("u_frcp");
   nir_builder *b = &k.b;
   kb_st(&k, 1, k.byte_off, nir_frcp(b, nir_i2f32(b, kb_ld(&k, 0, k.byte_off))));
   return kb_finish(&k);
}

static nir_shader *build_u_indirect_buffer(void)
{
   struct kb k = kb_begin("u_indirect_buffer");
   nir_builder *b = &k.b;
   nir_def *slot = nir_iand_imm(b, kb_ld(&k, 0, k.byte_off), 1);
   kb_st(&k, 1, k.byte_off, nir_load_ssbo(b, 1, 32, slot, k.byte_off, .align_mul = 4));
   return kb_finish(&k);
}

static nir_shader *build_u_pressure(void)
{
   struct kb k = kb_begin("u_pressure");
   nir_builder *b = &k.b;
   nir_def *v[130];
   for (unsigned i = 0; i < 130; i++)
      v[i] = kb_ld(&k, 0, nir_iadd_imm(b, k.byte_off, 4 * (i % 8)));
   nir_def *sum = nir_imm_int(b, 0);
   for (unsigned i = 0; i < 130; i++)
      sum = nir_ixor(b, sum, nir_iadd_imm(b, nir_imul_imm(b, v[i], i + 3), i));
   kb_st(&k, 1, k.byte_off, sum);
   return kb_finish(&k);
}

static nir_shader *build_u_unaligned(void)
{
   struct kb k = kb_begin("u_unaligned");
   nir_builder *b = &k.b;
   nir_def *off = nir_iand_imm(b, kb_ld(&k, 2, k.byte_off), 28);
   kb_st(&k, 1, k.byte_off, nir_load_ssbo(b, 1, 32, nir_imm_int(b, 0), off, .align_mul = 1));
   return kb_finish(&k);
}

const struct agx3_extra agx3_unsupported[] = {
   {"u_fcmp", "nir op flt32", 0, 3, build_u_fcmp},
   {"u_imin", "nir op imin", 0, 3, build_u_imin},
   {"u_frcp", "nir op frcp", 0, 2, build_u_frcp},
   {"u_indirect_buffer", "indirect buffer index", 0, 2, build_u_indirect_buffer},
   {"u_pressure", "more than 64 pending producers", 0, 2, build_u_pressure},   /* S6: spilling solves the register shortage; the wait pass still refuses 126 loads pending at once */
   {"u_unaligned", "ssbo access with align_mul < 4", 0, 3, build_u_unaligned},
   {NULL, NULL, 0, 0, NULL},
};

const struct agx3_extra agx3_extras[] = {
   {"x01", "int ops, folded store offsets", 5 * 64, 2, build_x01},
   {"x02", "compares, bools, nested bcsel", 3 * 64, 3, build_x02},
   {"x03", "address forms", 3 * 64, 3, build_x03},
   {"x04", "special registers", 3 * 64, 2, build_x04},
   {"x05", "float folds and conversions", 7 * 64, 3, build_x05},
   {NULL, NULL, 0, 0, NULL},
};
