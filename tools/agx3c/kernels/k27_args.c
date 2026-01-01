// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k27 (S6): kernel arguments by raw pointer-table slot, register-only form: 8 argument words a0..a7 = 4 raw slots (slots 2..5, low word first).
 *   out[i] = ((((in[i] * a0 + a1) ^ a2) - a3) >> (a4 & 15)) + a5 * a6) ^ a7      out[64 + i] = (a0 + a1) * a2 + i   (arguments only, then the lane id) */
#include "kb.h"
static nir_def *arg(nir_builder *b, unsigned j) { return nir_load_push_constant(b, 1, 32, nir_imm_int(b, 4 * j), .base = 0, .range = 48); }
static nir_shader *build(void)
{
   struct kb k = kb_begin("k27");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_def *t = nir_isub(b, nir_ixor(b, nir_iadd(b, nir_imul(b, a, arg(b, 0)), arg(b, 1)), arg(b, 2)), arg(b, 3));
   nir_def *u = nir_iadd(b, nir_ushr(b, t, nir_iand_imm(b, arg(b, 4), 15)), nir_imul(b, arg(b, 5), arg(b, 6)));
   kb_st(&k, 1, k.byte_off, nir_ixor(b, u, arg(b, 7)));
   kb_st(&k, 1, nir_iadd_imm(b, k.byte_off, 256), nir_iadd(b, nir_imul(b, nir_iadd(b, arg(b, 0), arg(b, 1)), arg(b, 2)), k.gid));
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   const uint32_t *g = io->args;
   uint32_t t = (((io->in[i] * g[0] + g[1]) ^ g[2]) - g[3]);
   uint32_t u = (t >> (g[4] & 15)) + g[5] * g[6];
   io->out[i] = u ^ g[7];
   io->out[64 + i] = (g[0] + g[1]) * g[2] + i;
}
const struct agx3c_kernel agx3c_k27 = {"k27", "scalar kernel arguments a0..a7 by raw pointer-table slots 2..5 (register-only form)", 128, 2, 0, 0, build, ref,
                                       .notes = "arguments: raw pointer-table slots (ktabx rawmask / raw[]); each is moved into a register by op606 R, #0, U<n>/4, #0", .nargs = 8};
