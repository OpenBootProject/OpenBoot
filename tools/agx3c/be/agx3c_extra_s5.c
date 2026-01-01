// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c S5: the constructs of the S5 stage that must be refused with `unsupported: ...` and the question (or hardware status) that blocks them.
 * `agx3c unsupported-s5` prints "name | expected text | actual message" per case (tests/test_s5_refusals.py). */
#include "nir.h"
#include "nir_builder.h"
#include "kb.h"
#include "agx3_extra.h"

static nir_shader *build_u5_push(void)
{
   struct kb k = kb_begin("u5_push");
   nir_builder *b = &k.b;
   /* S6: constant-offset arguments are supported now (k27..k29); the offset from the thread id still is not */
   nir_def *s = nir_load_push_constant(b, 1, 32, k.byte_off, .base = 0, .range = 8);
   kb_st(&k, 1, k.byte_off, nir_iadd(b, kb_ld(&k, 0, k.byte_off), s));
   return kb_finish(&k);
}

static nir_shader *atomic_kernel(const char *name, nir_atomic_op op, bool use_result, bool uniform_addr)
{
   struct kb k = kb_begin(name);
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_def *off = uniform_addr ? nir_imm_int(b, 0) : k.byte_off;
   nir_def *old = nir_ssbo_atomic(b, 32, nir_imm_int(b, 1), off, a, .atomic_op = op);
   if (use_result)
      kb_st(&k, 1, nir_iadd_imm(b, k.byte_off, 256), old);
   return kb_finish(&k);
}
static nir_shader *build_u5_atomic_result(void) { return atomic_kernel("u5_atomic_result", nir_atomic_op_iadd, true, false); }
static nir_shader *build_u5_atomic_xchg(void) { return atomic_kernel("u5_atomic_xchg", nir_atomic_op_xchg, false, false); }
static nir_shader *build_u5_atomic_shared_addr(void) { return atomic_kernel("u5_atomic_shared", nir_atomic_op_iadd, false, true); }

static nir_shader *build_u5_atomic_cmpx(void)
{
   struct kb k = kb_begin("u5_atomic_cmpx");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_ssbo_atomic_swap(b, 32, nir_imm_int(b, 1), k.byte_off, a, nir_iadd_imm(b, a, 1), .atomic_op = nir_atomic_op_cmpxchg);
   return kb_finish(&k);
}

static nir_shader *build_u5_numwg(void)
{
   struct kb k = kb_begin("u5_numwg");
   nir_builder *b = &k.b;
   kb_st(&k, 1, k.byte_off, nir_channel(b, nir_load_num_workgroups(b), 0));
   return kb_finish(&k);
}

static nir_shader *build_u5_barrier_if(void)
{
   struct kb k = kb_begin("u5_barrier_if");
   nir_builder *b = &k.b;
   k.b.shader->info.shared_size = 256;
   nir_def *l = nir_channel(b, nir_load_local_invocation_id(b), 0);
   nir_push_if(b, nir_ult_imm(b, l, 32));
   nir_barrier(b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_WORKGROUP, .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared);
   nir_pop_if(b, NULL);
   kb_st(&k, 1, k.byte_off, kb_ld(&k, 0, k.byte_off));
   return kb_finish(&k);
}

static nir_shader *build_u5_barrier_device(void)
{
   struct kb k = kb_begin("u5_barrier_device");
   nir_builder *b = &k.b;
   nir_barrier(b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_DEVICE, .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_ssbo);
   kb_st(&k, 1, k.byte_off, kb_ld(&k, 0, k.byte_off));
   return kb_finish(&k);
}

static nir_shader *build_u5_shared_vec2(void)
{
   struct kb k = kb_begin("u5_shared_vec2");
   nir_builder *b = &k.b;
   k.b.shader->info.shared_size = 512;
   nir_def *v = nir_load_shared(b, 2, 32, nir_ishl_imm(b, k.gid, 3), .align_mul = 8);
   kb_st(&k, 1, k.byte_off, nir_channel(b, v, 1));
   return kb_finish(&k);
}

static nir_shader *build_u5_subword_alu(void)
{
   struct kb k = kb_begin("u5_subword_alu");
   nir_builder *b = &k.b;
   nir_def *x = kb_ldw(&k, 0, k.gid, 1, 8, 1), *y = kb_ldw(&k, 0, nir_iadd_imm(b, k.gid, 64), 1, 8, 1);
   kb_st(&k, 1, k.byte_off, nir_u2u32(b, nir_iadd(b, x, y)));
   return kb_finish(&k);
}

static nir_shader *build_u5_subword_vec(void)
{
   struct kb k = kb_begin("u5_subword_vec");
   nir_builder *b = &k.b;
   nir_def *v = kb_ldw(&k, 0, nir_ishl_imm(b, k.gid, 2), 2, 16, 4);
   kb_st(&k, 1, k.byte_off, nir_u2u32(b, nir_channel(b, v, 1)));
   return kb_finish(&k);
}

static nir_shader *build_u5_ffloor(void)
{
   struct kb k = kb_begin("u5_ffloor");
   nir_builder *b = &k.b;
   kb_st(&k, 1, k.byte_off, nir_ffloor(b, nir_fmul(b, nir_i2f32(b, kb_ld(&k, 0, k.byte_off)), nir_imm_float(b, 0.37f))));
   return kb_finish(&k);
}

static nir_shader *build_u5_fge(void)
{
   struct kb k = kb_begin("u5_fge");
   nir_builder *b = &k.b;
   nir_def *x = nir_i2f32(b, kb_ld(&k, 0, k.byte_off)), *y = nir_u2f32(b, kb_ld(&k, 2, k.byte_off));
   kb_st(&k, 1, k.byte_off, nir_bcsel(b, nir_fge(b, x, y), nir_imm_int(b, 5), nir_imm_int(b, 6)));
   return kb_finish(&k);
}

static nir_shader *build_u5_umax(void)
{
   struct kb k = kb_begin("u5_umax");
   nir_builder *b = &k.b;
   kb_st(&k, 1, k.byte_off, nir_umax(b, kb_ld(&k, 0, k.byte_off), kb_ld(&k, 2, k.byte_off)));
   return kb_finish(&k);
}

static nir_shader *build_u5_partial_mask(void)
{
   struct kb k = kb_begin("u5_partial_mask");
   nir_builder *b = &k.b;
   nir_def *v = nir_vec2(b, kb_ld(&k, 0, k.byte_off), k.gid);
   nir_store_ssbo(b, v, nir_imm_int(b, 1), nir_ishl_imm(b, k.gid, 3), .write_mask = 1, .align_mul = 8);
   return kb_finish(&k);
}

static nir_shader *build_u5_unaligned_vec4(void)
{
   struct kb k = kb_begin("u5_unaligned_vec4");
   nir_builder *b = &k.b;
   nir_def *off = nir_iand_imm(b, kb_ld(&k, 2, k.byte_off), 0x1c);
   nir_def *v = nir_load_ssbo(b, 4, 32, nir_imm_int(b, 0), off, .align_mul = 4);
   kb_st(&k, 1, k.byte_off, nir_channel(b, v, 3));
   return kb_finish(&k);
}

static nir_shader *build_u5_slot8(void)
{
   struct kb k = kb_begin("u5_slot8");
   kb_st(&k, 1, k.byte_off, kb_ld(&k, 8, k.byte_off));
   return kb_finish(&k);
}

static nir_shader *build_u5_sub_phi(void)
{
   struct kb k = kb_begin("u5_sub_phi");
   nir_builder *b = &k.b;
   nir_def *x = kb_ldw(&k, 0, k.gid, 1, 8, 1);
   nir_def *c = nir_ine_imm(b, nir_u2u32(b, x), 0);
   nir_push_if(b, c);
   nir_def *t = x;
   nir_push_else(b, NULL);
   nir_def *e = nir_imm_intN_t(b, 7, 8);
   nir_pop_if(b, NULL);
   nir_def *r = nir_if_phi(b, t, e);
   kb_st(&k, 1, k.byte_off, nir_u2u32(b, r));
   return kb_finish(&k);
}

/* an atomic that IS accepted (index = global id, one-dimensional dispatch), run under `unsupported-s5` with the dispatch given, to show the rule is about the address */
const struct agx3_extra agx3_unsupported_s5[] = {
   {"u5_push", "non-constant offset", 0, 2, build_u5_push},
   {"u5_atomic_result", "ssbo atomic with a result", 0, 3, build_u5_atomic_result},
   {"u5_atomic_xchg", "exchange and compare-exchange", 0, 3, build_u5_atomic_xchg},
   {"u5_atomic_shared", "address may be shared by several lanes", 0, 3, build_u5_atomic_shared_addr},
   {"u5_atomic_cmpx", "compare-exchange", 0, 3, build_u5_atomic_cmpx},
   {"u5_numwg", "SR_TG_DISP_*_SIZE", 0, 2, build_u5_numwg},
   {"u5_barrier_if", "barrier inside control flow", 0, 2, build_u5_barrier_if},
   {"u5_barrier_device", "op466 #0x109a for device memory is capture_seen only", 0, 2, build_u5_barrier_device},
   {"u5_shared_vec2", "load_shared of 2 x 32 bits", 0, 2, build_u5_shared_vec2},
   {"u5_subword_alu", "iadd with 1 components of 8 bits", 0, 2, build_u5_subword_alu},
   {"u5_subword_vec", "device access of 2 components of 16 bits", 0, 2, build_u5_subword_vec},
   {"u5_ffloor", "nir op ffloor", 0, 2, build_u5_ffloor},
   {"u5_fge", "nir op fge32", 0, 3, build_u5_fge},
   {"u5_umax", "nir op umax", 0, 3, build_u5_umax},
   {"u5_partial_mask", "partial write mask", 0, 2, build_u5_partial_mask},
   {"u5_unaligned_vec4", "alignment below its 16-byte element", 0, 3, build_u5_unaligned_vec4},
   {"u5_slot8", "buffer slot 8", 0, 2, build_u5_slot8},
   {"u5_sub_phi", "phi of 1 x 8 bits", 0, 2, build_u5_sub_phi},
   {NULL, NULL, 0, 0, NULL},
};
