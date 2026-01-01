// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k25 (S6): spills across a loop: 12 loop-carried values under a register limit of 8 (docs/BACKEND.md S6).
 *   v[m] = in[i + m] (m < 12); n = in[i] & 7 iterations (divergent per lane); each trip: v'[m] = v[m] + (v[(m+1) % 12] ^ (j << m)), all from the old values
 *   out[i] = XOR of all v[m] after the loop;  out[64 + i] = v[0] + v[11] */
#include "kb.h"
#define NV 12
static nir_shader *build(void)
{
   struct kb k = kb_begin("k25");
   nir_builder *b = &k.b;
   nir_variable *v[NV], *j = kb_var(&k, "j");
   nir_def *n = nir_iand_imm(b, kb_ld(&k, 0, k.byte_off), 7);
   for (unsigned m = 0; m < NV; m++) {
      v[m] = kb_var(&k, "v");
      nir_store_var(b, v[m], kb_ld(&k, 0, nir_iadd_imm(b, k.byte_off, 4 * m)), 1);
   }
   nir_store_var(b, j, nir_imm_int(b, 0), 1);
   nir_loop *loop = nir_push_loop(b);
   nir_def *jv = nir_load_var(b, j);
   nir_break_if(b, nir_uge(b, jv, n));
   nir_def *old[NV];
   for (unsigned m = 0; m < NV; m++)
      old[m] = nir_load_var(b, v[m]);
   for (unsigned m = 0; m < NV; m++)
      nir_store_var(b, v[m], nir_iadd(b, old[m], nir_ixor(b, old[(m + 1) % NV], nir_ishl_imm(b, jv, m))), 1);
   nir_store_var(b, j, nir_iadd_imm(b, jv, 1), 1);
   nir_pop_loop(b, loop);
   nir_def *x = nir_load_var(b, v[0]);
   for (unsigned m = 1; m < NV; m++)
      x = nir_ixor(b, x, nir_load_var(b, v[m]));
   kb_st(&k, 1, k.byte_off, x);
   kb_st(&k, 1, nir_iadd_imm(b, k.byte_off, 256), nir_iadd(b, nir_load_var(b, v[0]), nir_load_var(b, v[NV - 1])));
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   uint32_t v[NV], n = io->in[i] & 7;
   for (unsigned m = 0; m < NV; m++)
      v[m] = io->in[i + m];
   for (uint32_t j = 0; j < n; j++) {
      uint32_t o[NV];
      for (unsigned m = 0; m < NV; m++)
         o[m] = v[m];
      for (unsigned m = 0; m < NV; m++)
         v[m] = o[m] + (o[(m + 1) % NV] ^ (j << m));
   }
   uint32_t x = v[0];
   for (unsigned m = 1; m < NV; m++)
      x ^= v[m];
   io->out[i] = x;
   io->out[64 + i] = v[0] + v[NV - 1];
}
const struct agx3c_kernel agx3c_k25 = {"k25", "12 loop-carried values, n = in[i] & 7 trips (divergent), register limit 8: loop-carried webs live in the stack", 128, 2, 0, 0, build, ref,
                                       .notes = "register limit 8: the loop-carried values are spilled as whole webs; stack frame in the kernel-table entry",
                                       .ra_limit = 8, .in_words = 76};
