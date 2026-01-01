// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c S2: extra control-flow test kernels (interpreter only, never run on hardware; the Python references are in
 * tests/test_s2_extra.py). They reach the paths that k08..k12 do not:
 *
 *   x06 swap    loop with three phis, two of them a swap cycle (parallel copy through a scratch register), trips 0..7 per lane
 *   x07 ifelse  if / else where each arm STORES (to different words): lanes that take the other arm must not write
 *   x08 ret     two early returns lowered by nir_lower_returns (nested ifs with stores)
 *   x09 bound   loop bound from a second buffer, a load and the thread id inside the loop body
 *   x10 nest3   three nested ifs with a store at each level
 *   x11 guard   a loop inside an if (nest 2) with an else sibling that stores
 *   x12 break2  two breaks in one loop (header break and a mid-body break), divergent trip counts
 *   x13 flat    nested ifs / if-else inside a loop (if-converted: no push inside a loop scope)
 *   x14 brkval  a value defined in the break arm and used after the loop (pure ALU in the break arm)
 *
 * and the NIR that must be refused (agx3c unsupported-cf), each with the open question that blocks it.
 */
#include "nir.h"
#include "nir_builder.h"
#include "kb.h"
#include "agx3_extra.h"

static nir_def *at(struct kb *k, unsigned bytes) { return nir_iadd_imm(&k->b, k->byte_off, bytes); }

static nir_shader *build_x06(void)
{
   struct kb k = kb_begin("x06");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off), *c = kb_ld(&k, 0, at(&k, 4));
   nir_def *n = nir_iand_imm(b, nir_ushr_imm(b, a, 28), 7);
   nir_variable *va = kb_var(&k, "a"), *vb = kb_var(&k, "b"), *vc = kb_var(&k, "c"), *vj = kb_var(&k, "j");
   nir_store_var(b, va, a, 1);
   nir_store_var(b, vb, c, 1);
   nir_store_var(b, vc, nir_imm_int(b, 0), 1);
   nir_store_var(b, vj, nir_imm_int(b, 0), 1);
   nir_loop *loop = nir_push_loop(b);
   nir_def *j = nir_load_var(b, vj);
   nir_break_if(b, nir_uge(b, j, n));
   nir_def *t = nir_load_var(b, va), *u = nir_load_var(b, vb);
   nir_store_var(b, va, u, 1);
   nir_store_var(b, vb, t, 1);
   nir_store_var(b, vc, nir_iadd(b, nir_load_var(b, vc), nir_imul_imm(b, t, 3)), 1);
   nir_store_var(b, vj, nir_iadd_imm(b, j, 1), 1);
   nir_pop_loop(b, loop);
   kb_st(&k, 1, k.byte_off, nir_load_var(b, va));
   kb_st(&k, 1, at(&k, 256), nir_load_var(b, vb));
   kb_st(&k, 1, at(&k, 512), nir_load_var(b, vc));
   return kb_finish(&k);
}

static nir_shader *build_x07(void)
{
   struct kb k = kb_begin("x07");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_push_if(b, nir_ine_imm(b, nir_iand_imm(b, a, 1), 0));
   kb_st(&k, 1, k.byte_off, nir_ixor(b, a, nir_imm_int(b, 0x55)));
   nir_push_else(b, NULL);
   kb_st(&k, 1, at(&k, 256), nir_imul_imm(b, a, 3));
   nir_pop_if(b, NULL);
   return kb_finish(&k);
}

static nir_shader *build_x08(void)
{
   struct kb k = kb_begin("x08");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_push_if(b, nir_ieq_imm(b, nir_iand_imm(b, a, 3), 3));
   nir_jump(b, nir_jump_return);
   nir_pop_if(b, NULL);
   kb_st(&k, 1, k.byte_off, nir_iadd_imm(b, a, 1));
   nir_push_if(b, nir_ine_imm(b, nir_iand_imm(b, a, 8), 0));
   nir_jump(b, nir_jump_return);
   nir_pop_if(b, NULL);
   kb_st(&k, 1, at(&k, 256), nir_iadd_imm(b, a, 2));
   return kb_finish(&k);
}

static nir_shader *build_x09(void)
{
   struct kb k = kb_begin("x09");
   nir_builder *b = &k.b;
   nir_def *n = nir_iand_imm(b, kb_ld(&k, 2, k.byte_off), 15);
   nir_variable *vs = kb_var(&k, "s"), *vj = kb_var(&k, "j");
   nir_store_var(b, vs, nir_imm_int(b, 0), 1);
   nir_store_var(b, vj, nir_imm_int(b, 0), 1);
   nir_loop *loop = nir_push_loop(b);
   nir_def *j = nir_load_var(b, vj);
   nir_break_if(b, nir_uge(b, j, n));
   nir_def *v = kb_ld(&k, 0, nir_ishl_imm(b, nir_iand_imm(b, nir_iadd(b, j, k.gid), 63), 2));
   nir_store_var(b, vs, nir_iadd(b, nir_load_var(b, vs), nir_ixor(b, v, j)), 1);
   nir_store_var(b, vj, nir_iadd_imm(b, j, 1), 1);
   nir_pop_loop(b, loop);
   kb_st(&k, 1, k.byte_off, nir_load_var(b, vs));
   return kb_finish(&k);
}

static nir_shader *build_x10(void)
{
   struct kb k = kb_begin("x10");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_push_if(b, nir_ine_imm(b, nir_iand_imm(b, a, 1), 0));
   kb_st(&k, 1, k.byte_off, nir_iadd_imm(b, a, 11));
   nir_push_if(b, nir_ine_imm(b, nir_iand_imm(b, a, 2), 0));
   kb_st(&k, 1, at(&k, 256), nir_iadd_imm(b, a, 22));
   nir_push_if(b, nir_ine_imm(b, nir_iand_imm(b, a, 4), 0));
   kb_st(&k, 1, at(&k, 512), nir_iadd_imm(b, a, 33));
   nir_pop_if(b, NULL);
   nir_pop_if(b, NULL);
   nir_pop_if(b, NULL);
   return kb_finish(&k);
}

static nir_shader *build_x11(void)
{
   struct kb k = kb_begin("x11");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_push_if(b, nir_ine_imm(b, nir_iand_imm(b, a, 1), 0));
   {
      nir_variable *vs = kb_var(&k, "s"), *vj = kb_var(&k, "j");
      nir_def *lim = nir_iand_imm(b, nir_ushr_imm(b, a, 1), 7);
      nir_store_var(b, vs, nir_imm_int(b, 0), 1);
      nir_store_var(b, vj, nir_imm_int(b, 0), 1);
      nir_loop *loop = nir_push_loop(b);
      nir_def *j = nir_load_var(b, vj);
      nir_break_if(b, nir_uge(b, j, lim));
      nir_store_var(b, vs, nir_iadd(b, nir_load_var(b, vs), nir_imul(b, j, a)), 1);
      nir_store_var(b, vj, nir_iadd_imm(b, j, 1), 1);
      nir_pop_loop(b, loop);
      kb_st(&k, 1, k.byte_off, nir_load_var(b, vs));
   }
   nir_push_else(b, NULL);
   kb_st(&k, 1, at(&k, 256), nir_iadd_imm(b, a, 7));
   nir_pop_if(b, NULL);
   return kb_finish(&k);
}

static nir_shader *build_x12(void)
{
   struct kb k = kb_begin("x12");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_def *n = nir_iand_imm(b, kb_ld(&k, 2, k.byte_off), 7);
   nir_variable *vs = kb_var(&k, "s"), *vj = kb_var(&k, "j");
   nir_store_var(b, vs, a, 1);
   nir_store_var(b, vj, nir_imm_int(b, 0), 1);
   nir_loop *loop = nir_push_loop(b);
   nir_def *j = nir_load_var(b, vj), *s = nir_load_var(b, vs);
   nir_break_if(b, nir_uge(b, j, n));
   nir_break_if(b, nir_ieq_imm(b, nir_iand_imm(b, nir_ixor(b, s, j), 0x30), 0x30));
   nir_store_var(b, vs, nir_iadd(b, nir_imul_imm(b, s, 5), j), 1);
   nir_store_var(b, vj, nir_iadd_imm(b, j, 1), 1);
   nir_pop_loop(b, loop);
   kb_st(&k, 1, k.byte_off, nir_load_var(b, vs));
   kb_st(&k, 1, at(&k, 256), nir_load_var(b, vj));
   return kb_finish(&k);
}

static nir_shader *build_x13(void)
{
   struct kb k = kb_begin("x13");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_variable *vs = kb_var(&k, "s"), *vj = kb_var(&k, "j");
   nir_store_var(b, vs, nir_imm_int(b, 0), 1);
   nir_store_var(b, vj, nir_imm_int(b, 0), 1);
   nir_loop *loop = nir_push_loop(b);
   nir_def *j = nir_load_var(b, vj);
   nir_break_if(b, nir_uge_imm(b, j, 8));
   nir_push_if(b, nir_ine_imm(b, nir_iand_imm(b, nir_ushr(b, a, j), 1), 0));
   {
      nir_push_if(b, nir_ine_imm(b, nir_iand_imm(b, j, 1), 0));
      nir_store_var(b, vs, nir_iadd(b, nir_load_var(b, vs), nir_imul_imm(b, j, 3)), 1);
      nir_push_else(b, NULL);
      nir_store_var(b, vs, nir_ixor(b, nir_load_var(b, vs), nir_iadd_imm(b, j, 1)), 1);
      nir_pop_if(b, NULL);
   }
   nir_push_else(b, NULL);
   nir_store_var(b, vs, nir_iadd_imm(b, nir_load_var(b, vs), 1), 1);
   nir_pop_if(b, NULL);
   nir_store_var(b, vj, nir_iadd_imm(b, j, 1), 1);
   nir_pop_loop(b, loop);
   kb_st(&k, 1, k.byte_off, nir_load_var(b, vs));
   return kb_finish(&k);
}

static nir_shader *build_x14(void)
{
   struct kb k = kb_begin("x14");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_def *n = nir_iand_imm(b, a, 7);
   nir_variable *vj = kb_var(&k, "j"), *vr = kb_var(&k, "r");
   nir_store_var(b, vj, nir_imm_int(b, 0), 1);
   nir_store_var(b, vr, nir_imm_int(b, 0), 1);
   nir_loop *loop = nir_push_loop(b);
   nir_def *j = nir_load_var(b, vj);
   nir_push_if(b, nir_uge(b, j, n));
   nir_store_var(b, vr, nir_iadd(b, nir_imul_imm(b, j, 3), a), 1);
   nir_jump(b, nir_jump_break);
   nir_pop_if(b, NULL);
   nir_store_var(b, vj, nir_iadd_imm(b, j, 1), 1);
   nir_pop_loop(b, loop);
   kb_st(&k, 1, k.byte_off, nir_load_var(b, vr));
   return kb_finish(&k);
}

const struct agx3_extra agx3_extras_cf[] = {
   {"x06", "swap cycle + 3 phis, per-lane trips 0..7", 192, 2, build_x06},
   {"x07", "if/else, a store in each arm", 128, 2, build_x07},
   {"x08", "two early returns (nested ifs with stores)", 128, 2, build_x08},
   {"x09", "loop bound from buffer 2, load + thread id in the body", 64, 3, build_x09},
   {"x10", "three nested ifs with a store at each level", 192, 2, build_x10},
   {"x11", "loop inside an if (nest 2), else sibling stores", 128, 2, build_x11},
   {"x12", "two breaks in a loop, divergent trips", 128, 3, build_x12},
   {"x13", "nested if / if-else inside a loop (if-converted)", 64, 2, build_x13},
   {"x14", "value defined in the break arm, used after the loop", 64, 2, build_x14},
   {NULL},
};

/* ---- shapes that must be refused (agx3c unsupported-cf); desc = a substring of the message ---- */
static nir_shader *build_u_loop_store_in_if(void)
{
   struct kb k = kb_begin("u_loop_store_in_if");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_variable *vj = kb_var(&k, "j");
   nir_store_var(b, vj, nir_imm_int(b, 0), 1);
   nir_loop *loop = nir_push_loop(b);
   nir_def *j = nir_load_var(b, vj);
   nir_break_if(b, nir_uge_imm(b, j, 4));
   nir_push_if(b, nir_ine_imm(b, nir_iand_imm(b, nir_ushr(b, a, j), 1), 0));
   kb_st(&k, 1, nir_iadd(b, k.byte_off, nir_ishl_imm(b, j, 8)), j);
   nir_pop_if(b, NULL);
   nir_store_var(b, vj, nir_iadd_imm(b, j, 1), 1);
   nir_pop_loop(b, loop);
   return kb_finish(&k);
}

static nir_shader *build_u_nested_loop(void)
{
   struct kb k = kb_begin("u_nested_loop");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_variable *vs = kb_var(&k, "s"), *vj = kb_var(&k, "j"), *vk = kb_var(&k, "k");
   nir_store_var(b, vs, nir_imm_int(b, 0), 1);
   nir_store_var(b, vj, nir_imm_int(b, 0), 1);
   nir_loop *outer = nir_push_loop(b);
   nir_def *j = nir_load_var(b, vj);
   nir_break_if(b, nir_uge_imm(b, j, 2));
   nir_store_var(b, vk, nir_imm_int(b, 0), 1);
   nir_loop *inner = nir_push_loop(b);
   nir_def *kv = nir_load_var(b, vk);
   nir_break_if(b, nir_uge_imm(b, kv, 2));
   nir_store_var(b, vs, nir_iadd(b, nir_load_var(b, vs), nir_imul(b, a, kv)), 1);
   nir_store_var(b, vk, nir_iadd_imm(b, kv, 1), 1);
   nir_pop_loop(b, inner);
   nir_store_var(b, vj, nir_iadd_imm(b, j, 1), 1);
   nir_pop_loop(b, outer);
   kb_st(&k, 1, k.byte_off, nir_load_var(b, vs));
   return kb_finish(&k);
}

static nir_shader *build_u_nested_loop_div(void)
{
   struct kb k = kb_begin("u_nested_loop_div");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_def *no = nir_iand_imm(b, a, 3), *ni = nir_iand_imm(b, nir_ushr_imm(b, a, 2), 3);
   nir_variable *vs = kb_var(&k, "s"), *vj = kb_var(&k, "j"), *vk = kb_var(&k, "k");
   nir_store_var(b, vs, nir_imm_int(b, 0), 1);
   nir_store_var(b, vj, nir_imm_int(b, 0), 1);
   nir_loop *outer = nir_push_loop(b);
   nir_def *j = nir_load_var(b, vj);
   nir_break_if(b, nir_uge(b, j, no));
   nir_store_var(b, vk, nir_imm_int(b, 0), 1);
   nir_loop *inner = nir_push_loop(b);
   nir_def *kv = nir_load_var(b, vk);
   nir_break_if(b, nir_uge(b, kv, ni));
   nir_store_var(b, vs, nir_iadd(b, nir_load_var(b, vs), nir_imul(b, nir_iadd_imm(b, j, 1), nir_iadd_imm(b, kv, 1))), 1);
   nir_store_var(b, vk, nir_iadd_imm(b, kv, 1), 1);
   nir_pop_loop(b, inner);
   nir_store_var(b, vj, nir_iadd_imm(b, j, 1), 1);
   nir_pop_loop(b, outer);
   kb_st(&k, 1, k.byte_off, nir_load_var(b, vs));
   return kb_finish(&k);
}

static nir_shader *build_u_break_in_if(void)
{
   struct kb k = kb_begin("u_break_in_if");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_variable *vj = kb_var(&k, "j");
   nir_store_var(b, vj, nir_imm_int(b, 0), 1);
   nir_loop *loop = nir_push_loop(b);
   nir_def *j = nir_load_var(b, vj);
   nir_break_if(b, nir_uge_imm(b, j, 8));
   nir_push_if(b, nir_ine_imm(b, nir_iand_imm(b, a, 1), 0));
   nir_push_if(b, nir_ieq_imm(b, j, 3));
   nir_jump(b, nir_jump_break);
   nir_pop_if(b, NULL);
   nir_pop_if(b, NULL);
   nir_store_var(b, vj, nir_iadd_imm(b, j, 1), 1);
   nir_pop_loop(b, loop);
   kb_st(&k, 1, k.byte_off, nir_load_var(b, vj));
   return kb_finish(&k);
}

static nir_shader *build_u_depth4(void)
{
   struct kb k = kb_begin("u_depth4");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   for (unsigned q = 0; q < 4; q++) {
      nir_push_if(b, nir_ine_imm(b, nir_iand_imm(b, a, 1u << q), 0));
      kb_st(&k, 1, at(&k, 256 * q), nir_iadd_imm(b, a, q));
   }
   for (unsigned q = 0; q < 4; q++)
      nir_pop_if(b, NULL);
   return kb_finish(&k);
}

static nir_shader *build_u_else_nest2(void)
{
   struct kb k = kb_begin("u_else_nest2");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_push_if(b, nir_ine_imm(b, nir_iand_imm(b, a, 1), 0));
   nir_push_if(b, nir_ine_imm(b, nir_iand_imm(b, a, 2), 0));
   kb_st(&k, 1, k.byte_off, nir_iadd_imm(b, a, 1));
   nir_push_else(b, NULL);
   kb_st(&k, 1, at(&k, 256), nir_iadd_imm(b, a, 2));
   nir_pop_if(b, NULL);
   nir_pop_if(b, NULL);
   return kb_finish(&k);
}

static nir_shader *build_u_loop_in_if2(void)
{
   struct kb k = kb_begin("u_loop_in_if2");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_variable *vj = kb_var(&k, "j");
   nir_push_if(b, nir_ine_imm(b, nir_iand_imm(b, a, 1), 0));
   nir_push_if(b, nir_ine_imm(b, nir_iand_imm(b, a, 2), 0));
   nir_store_var(b, vj, nir_imm_int(b, 0), 1);
   nir_loop *loop = nir_push_loop(b);
   nir_def *j = nir_load_var(b, vj);
   nir_break_if(b, nir_uge(b, j, nir_iand_imm(b, a, 7)));
   nir_store_var(b, vj, nir_iadd_imm(b, j, 1), 1);
   nir_pop_loop(b, loop);
   kb_st(&k, 1, k.byte_off, nir_load_var(b, vj));
   nir_pop_if(b, NULL);
   nir_pop_if(b, NULL);
   return kb_finish(&k);
}

static nir_shader *build_u_exit_phi(void)
{
   struct kb k = kb_begin("u_exit_phi");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_def *n = nir_iand_imm(b, a, 7);
   nir_variable *vj = kb_var(&k, "j"), *vr = kb_var(&k, "r");
   nir_store_var(b, vj, nir_imm_int(b, 0), 1);
   nir_store_var(b, vr, nir_imm_int(b, 0), 1);
   nir_loop *loop = nir_push_loop(b);
   nir_def *j = nir_load_var(b, vj);
   nir_push_if(b, nir_uge(b, j, n));
   nir_store_var(b, vr, nir_imm_int(b, 1), 1);
   nir_jump(b, nir_jump_break);
   nir_pop_if(b, NULL);
   nir_push_if(b, nir_ieq_imm(b, nir_iand_imm(b, nir_ixor(b, a, j), 6), 6));
   nir_store_var(b, vr, nir_imm_int(b, 2), 1);
   nir_jump(b, nir_jump_break);
   nir_pop_if(b, NULL);
   nir_store_var(b, vj, nir_iadd_imm(b, j, 1), 1);
   nir_pop_loop(b, loop);
   kb_st(&k, 1, k.byte_off, nir_load_var(b, vr));
   return kb_finish(&k);
}

const struct agx3_extra agx3_unsupported_cf[] = {
   {"u_loop_store_in_if", "if with memory access in an arm inside a loop", 0, 2, build_u_loop_store_in_if},
   {"u_nested_loop", "loop nested in a loop", 0, 2, build_u_nested_loop},
   {"u_nested_loop_div", "loop nested in a loop", 0, 2, build_u_nested_loop_div},
   {"u_break_in_if", "break / continue / return inside an if", 0, 2, build_u_break_in_if},
   {"u_depth4", "if nested deeper than 3", 0, 2, build_u_depth4},
   {"u_else_nest2", "else arm at nest 2 with side effects", 0, 2, build_u_else_nest2},
   {"u_loop_in_if2", "loop inside an if of nest >= 2", 0, 2, build_u_loop_in_if2},
   {"u_exit_phi", "phi at the exit of a loop", 0, 2, build_u_exit_phi},
   {NULL},
};
