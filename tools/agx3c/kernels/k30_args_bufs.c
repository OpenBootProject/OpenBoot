// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k30 (S6): arguments after buffers: slots 0..3 are buffers (in, out, in2, in3), the two argument words live in the NEXT raw slot (4): u8, u9.
 *   out[i] = (in[i] + in2[i]) * a0 + (in3[i] ^ a1) */
#include "kb.h"
static nir_def *arg(nir_builder *b, unsigned j) { return nir_load_push_constant(b, 1, 32, nir_imm_int(b, 4 * j), .base = 0, .range = 8); }
static nir_shader *build(void)
{
   struct kb k = kb_begin("k30");
   nir_builder *b = &k.b;
   nir_def *x = kb_ld(&k, 0, k.byte_off), *y = kb_ld(&k, 2, k.byte_off), *z = kb_ld(&k, 3, k.byte_off);
   kb_st(&k, 1, k.byte_off, nir_iadd(b, nir_imul(b, nir_iadd(b, x, y), arg(b, 0)), nir_ixor(b, z, arg(b, 1))));
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   io->out[i] = (io->in[i] + io->x[2][i]) * io->args[0] + (io->x[3][i] ^ io->args[1]);
}
const struct agx3c_kernel agx3c_k30 = {"k30", "two argument words in the raw slot after three input buffers", 64, 4, 0, 0, build, ref, .nargs = 2,
                                       .notes = "arguments: raw pointer-table slot 4 (rawmask 0x10) after the buffers 0..3"};
