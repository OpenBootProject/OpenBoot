// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k12: a = in[i]; if (a == 0) return;
 *      s = 0; for (j = 0; j < (a & 3); j++) for (k = 0; k < 3; k++) { if (k == j) break; s += k*j; }
 *      out[i] = s
 * (early return, nested loops, a break from an if inside the inner loop, exit phis) */
#include "kb.h"
static nir_shader *build(void)
{
   struct kb k = kb_begin("k12");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_push_if(b, nir_ieq_imm(b, a, 0));
   nir_jump(b, nir_jump_return);
   nir_pop_if(b, NULL);
   nir_variable *s = kb_var(&k, "s"), *j = kb_var(&k, "j"), *kk = kb_var(&k, "k");
   nir_store_var(b, s, nir_imm_int(b, 0), 1);
   nir_store_var(b, j, nir_imm_int(b, 0), 1);
   nir_def *lim = nir_iand_imm(b, a, 3);
   nir_loop *outer = nir_push_loop(b);
   nir_def *jv = nir_load_var(b, j);
   nir_break_if(b, nir_uge(b, jv, lim));
   nir_store_var(b, kk, nir_imm_int(b, 0), 1);
   nir_loop *inner = nir_push_loop(b);
   nir_def *kv = nir_load_var(b, kk);
   nir_break_if(b, nir_uge_imm(b, kv, 3));
   nir_push_if(b, nir_ieq(b, kv, jv));
   nir_jump(b, nir_jump_break);
   nir_pop_if(b, NULL);
   nir_store_var(b, s, nir_iadd(b, nir_load_var(b, s), nir_imul(b, kv, jv)), 1);
   nir_store_var(b, kk, nir_iadd_imm(b, kv, 1), 1);
   nir_pop_loop(b, inner);
   nir_store_var(b, j, nir_iadd_imm(b, jv, 1), 1);
   nir_pop_loop(b, outer);
   kb_st(&k, 1, k.byte_off, nir_load_var(b, s));
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   uint32_t a = io->in[i], s = 0;
   if (a == 0)
      return;
   for (uint32_t j = 0; j < (a & 3); j++)
      for (uint32_t k = 0; k < 3; k++) {
         if (k == j)
            break;
         s += k * j;
      }
   io->out[i] = s;
}
const struct agx3c_kernel agx3c_k12 = {"k12", "if(a==0) return; nested loops with break from an if; out[i]=s", AGX3C_LANES, 2, 0, 0, build, ref};
