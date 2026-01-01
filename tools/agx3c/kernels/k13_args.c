// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k13: four buffers and kernel arguments passed by buffer (S5 items 1, 3):
 *   slot 0 = in, 1 = out, 2 = in2, 3 = args (scalars at constant byte offsets 0, 4 and 0x7c)
 *   out[i] = ((in[i] * args[0] + in2[i]) ^ (args[1] + (i << (args[31] & 7)))) + in[64]
 * in[64] is a constant-address load at byte offset 0x100, beyond the 0xfc immediate of the hardware kernels (it goes through an index register). */
#include "kb.h"
static nir_shader *build(void)
{
   struct kb k = kb_begin("k13");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off), *c = kb_ld(&k, 2, k.byte_off);
   nir_def *s = kb_ld(&k, 3, nir_imm_int(b, 0)), *t = kb_ld(&k, 3, nir_imm_int(b, 4)), *u = kb_ld(&k, 3, nir_imm_int(b, 0x7c));
   nir_def *w = kb_ld(&k, 0, nir_imm_int(b, 0x100));
   nir_def *x = nir_iadd(b, nir_imul(b, a, s), c);
   nir_def *y = nir_iadd(b, t, nir_ishl(b, k.gid, nir_iand_imm(b, u, 7)));
   kb_st(&k, 1, k.byte_off, nir_iadd(b, nir_ixor(b, x, y), w));
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   uint32_t a = io->in[i], c = io->in2[i], s = io->x[3][0], t = io->x[3][1], u = io->x[3][31];
   io->out[i] = (((a * s + c) ^ (t + (i << (u & 7)))) + io->in[64]);
}
const struct agx3c_kernel agx3c_k13 = {"k13", "((in*args[0] + in2) ^ (args[1] + (i << (args[31]&7)))) + in[64]  (4 buffers, arguments by buffer)",
                                       AGX3C_LANES, 4, 0, 1, build, ref,
                                       .notes = "kernel arguments through a buffer (slot 3): the uniform / push-constant path waits for request R2"};
