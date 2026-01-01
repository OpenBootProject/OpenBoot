// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k10: a = in[i]; s = 0; for (j = 0; j < 8; j++) s += a >> j; out[i] = s
 * (uniform loop, header phis, latch copies, back edge) */
#include "kb.h"
static nir_shader *build(void)
{
   struct kb k = kb_begin("k10");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_variable *s = kb_var(&k, "s"), *j = kb_var(&k, "j");
   nir_store_var(b, s, nir_imm_int(b, 0), 1);
   nir_store_var(b, j, nir_imm_int(b, 0), 1);
   nir_loop *loop = nir_push_loop(b);
   nir_def *jv = nir_load_var(b, j);
   nir_break_if(b, nir_uge_imm(b, jv, 8));
   nir_store_var(b, s, nir_iadd(b, nir_load_var(b, s), nir_ushr(b, a, jv)), 1);
   nir_store_var(b, j, nir_iadd_imm(b, jv, 1), 1);
   nir_pop_loop(b, loop);
   kb_st(&k, 1, k.byte_off, nir_load_var(b, s));
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   uint32_t a = io->in[i], s = 0;
   for (uint32_t j = 0; j < 8; j++)
      s += a >> j;
   io->out[i] = s;
}
const struct agx3c_kernel agx3c_k10 = {"k10", "s=0; for (j<8) s += a >> j", AGX3C_LANES, 2, 0, 0, build, ref};
