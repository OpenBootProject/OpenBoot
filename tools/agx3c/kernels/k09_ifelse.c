// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k09: a = in[i]; x = (a & 1) ? a*7 : a-3; out[i] = x ^ i
 * (if/else, phi copies in both arms, FLAG0 recompute) */
#include "kb.h"
static nir_shader *build(void)
{
   struct kb k = kb_begin("k09");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_variable *x = kb_var(&k, "x");
   nir_if *nif = nir_push_if(b, nir_i2b(b, nir_iand_imm(b, a, 1)));
   nir_store_var(b, x, nir_imul_imm(b, a, 7), 1);
   nir_push_else(b, nif);
   nir_store_var(b, x, nir_iadd_imm(b, a, -3), 1);
   nir_pop_if(b, nif);
   kb_st(&k, 1, k.byte_off, nir_ixor(b, nir_load_var(b, x), k.gid));
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   uint32_t a = io->in[i];
   uint32_t x = (a & 1) ? a * 7u : a - 3u;
   io->out[i] = x ^ i;
}
const struct agx3c_kernel agx3c_k09 = {"k09", "x = (a&1) ? a*7 : a-3; out[i] = x ^ i", AGX3C_LANES, 2, 0, 0, build, ref};
