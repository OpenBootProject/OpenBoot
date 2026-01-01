// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k24 (S6): many spills in straight-line code: 130 values live at once (126 registers exist), the 130-value stress kernel s03 of S4 with two result sites.
 *   x[j] = (a + 0x9e3779b1 * (j + 1)) ^ ((c + 77 j + 5) >> (1 + j % 29)),  a = in[i], c = in[i+1]
 *   s = x[0]; s = (s ^ x[j]) + j for j = 1..129;  out[i] = s;  out[64 + i] = x[7] ^ x[100] */
#include "kb.h"
#define NV 130
static nir_shader *build(void)
{
   struct kb k = kb_begin("k24");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off), *c = kb_ld(&k, 0, nir_iadd_imm(b, k.byte_off, 4));
   nir_def *x[NV];
   for (unsigned j = 0; j < NV; j++)
      x[j] = nir_ixor(b, nir_iadd_imm(b, a, (int)(0x9e3779b1u * (j + 1))), nir_ushr_imm(b, nir_iadd_imm(b, c, (int)(j * 77 + 5)), 1 + j % 29));
   nir_def *s = x[0];
   for (unsigned j = 1; j < NV; j++)
      s = nir_iadd(b, nir_ixor(b, s, x[j]), nir_imm_int(b, j));
   kb_st(&k, 1, k.byte_off, s);
   kb_st(&k, 1, nir_iadd_imm(b, k.byte_off, 256), nir_ixor(b, x[7], x[100]));
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   uint32_t a = io->in[i], c = io->in[i + 1], x[NV];
   for (uint32_t j = 0; j < NV; j++)
      x[j] = (a + 0x9e3779b1u * (j + 1)) ^ ((c + j * 77 + 5) >> (1 + j % 29));
   uint32_t s = x[0];
   for (uint32_t j = 1; j < NV; j++)
      s = (s ^ x[j]) + j;
   io->out[i] = s;
   io->out[64 + i] = x[7] ^ x[100];
}
const struct agx3c_kernel agx3c_k24 = {"k24", "130 values live at once, chained xor / add; two result sites (spills in straight-line code)", 128, 2, 0, 0, build, ref,
                                       .notes = "130 live values on 126 registers: the compiler spills a handful (stack frame in the kernel-table entry)"};
