// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k11: n = a & 7; s = 0; while (n) { if (n == 5) { s += 100; n--; continue; } s += n; n--; }
 * (divergent trip count, break, continue lowering, if inside a loop)
 * Deviation from the design text: the design's body does not decrement n before `continue`,
 * which never terminates for n == 5. n-- is added in the continue arm. */
#include "kb.h"
#include "nir_control_flow.h"
static nir_shader *build(void)
{
   struct kb k = kb_begin("k11");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_variable *s = kb_var(&k, "s"), *n = kb_var(&k, "n");
   nir_store_var(b, s, nir_imm_int(b, 0), 1);
   nir_store_var(b, n, nir_iand_imm(b, a, 7), 1);
   nir_loop *loop = nir_push_loop(b);
   nir_loop_add_continue_construct(loop); /* this NIR requires one for a continue jump */
   nir_def *nv = nir_load_var(b, n);
   nir_break_if(b, nir_ieq_imm(b, nv, 0));
   nir_push_if(b, nir_ieq_imm(b, nv, 5));
   nir_store_var(b, s, nir_iadd_imm(b, nir_load_var(b, s), 100), 1);
   nir_store_var(b, n, nir_iadd_imm(b, nv, -1), 1);
   nir_jump(b, nir_jump_continue);
   nir_pop_if(b, NULL);
   nir_store_var(b, s, nir_iadd(b, nir_load_var(b, s), nv), 1);
   nir_store_var(b, n, nir_iadd_imm(b, nv, -1), 1);
   nir_pop_loop(b, loop);
   kb_st(&k, 1, k.byte_off, nir_load_var(b, s));
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   uint32_t a = io->in[i], n = a & 7, s = 0;
   while (n) {
      if (n == 5) {
         s += 100;
         n--;
         continue;
      }
      s += n;
      n--;
   }
   io->out[i] = s;
}
const struct agx3c_kernel agx3c_k11 = {"k11", "n=a&7; while(n){ if(n==5){s+=100;n--;continue;} s+=n; n--; }", AGX3C_LANES, 2, 0, 0, build, ref};
