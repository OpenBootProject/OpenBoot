// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k28 (S6): kernel arguments as uniform SOURCE operands: iadd / imul of two arguments read the uniforms directly (the form of ktabx kernel 224).
 *   s = a0 + a2; p = a0 * a2; q = a1 + a3;   out[i] = (in[i] ^ s) + p      out[64 + i] = (in[i] + q) ^ p   (p has two readers, so the multiply is not fused into an imad) */
#include "kb.h"
static nir_def *arg(nir_builder *b, unsigned j) { return nir_load_push_constant(b, 1, 32, nir_imm_int(b, 4 * j), .base = 0, .range = 16); }
static nir_shader *build(void)
{
   struct kb k = kb_begin("k28");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_def *s = nir_iadd(b, arg(b, 0), arg(b, 2)), *p = nir_imul(b, arg(b, 0), arg(b, 2)), *q = nir_iadd(b, arg(b, 1), arg(b, 3));
   kb_st(&k, 1, k.byte_off, nir_iadd(b, nir_ixor(b, a, s), p));
   kb_st(&k, 1, nir_iadd_imm(b, k.byte_off, 256), nir_ixor(b, nir_iadd(b, a, q), p));
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   const uint32_t *g = io->args;
   io->out[i] = (io->in[i] ^ (g[0] + g[2])) + g[0] * g[2];
   io->out[64 + i] = (io->in[i] + (g[1] + g[3])) ^ (g[0] * g[2]);
}
const struct agx3c_kernel agx3c_k28 = {"k28", "arguments a0..a3 as uniform source operands of iadd / imul (ktabx kernel 224 form)", 128, 2, 0, 0, build, ref,
                                       .flags = AGX3C_K_ARGS_USRC, .nargs = 4,
                                       .notes = "shape not hardware-proven: uniform registers as source operands of op11082 / op11756 (ktabx kernel 224, itself not run on hardware yet)"};
