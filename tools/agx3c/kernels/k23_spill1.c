// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k23 (S6): the smallest spill round trip of the compiler's own: compiled with a register limit under which exactly one value is spilled (docs/BACKEND.md S6).
 *   a = in[i]; b = in[i+1]; c = in[i+2]; out[i] = ((b * c) ^ b) + a
 * a is loaded first and read last: with 3 usable registers one value (a) is stored into the stack after its load and reloaded at its single use: the compiler-generated
 * twin of ktabx kernel 223 kx_spill_frame4 (one store, one reload, frame 4). */
#include "kb.h"
static nir_shader *build(void)
{
   struct kb k = kb_begin("k23");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off), *bb = kb_ld(&k, 0, nir_iadd_imm(b, k.byte_off, 4)), *c = kb_ld(&k, 0, nir_iadd_imm(b, k.byte_off, 8));
   nir_def *x = nir_ixor(b, nir_imul(b, bb, c), bb);
   kb_st(&k, 1, k.byte_off, nir_iadd(b, x, a));
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   uint32_t a = io->in[i], b = io->in[i + 1], c = io->in[i + 2];
   io->out[i] = ((b * c) ^ b) + a;
}
const struct agx3c_kernel agx3c_k23 = {"k23", "((b*c) ^ b) + a with a, b, c = in[i], in[i+1], in[i+2] under a register limit (one spill)",
                                       AGX3C_LANES, 2, 0, 0, build, ref,
                                       .notes = "register limit 3 (usable registers R0..R2): exactly one value is spilled to the stack; needs the stack frame declared in the kernel-table entry (cfg.frame)",
                                       .ra_limit = 3};
