// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k03: a = in[i]; out[i] = (a*0x9e3779b1 + 0x811c9dc5) ^ ((a >> 3) | (a << 7))
 * (imul/imad fusion, constant shifts, logic, several live values) */
#include "kb.h"
static nir_shader *build(void)
{
   struct kb k = kb_begin("k03");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_def *m = nir_iadd_imm(b, nir_imul_imm(b, a, 0x9e3779b1u), 0x811c9dc5u);
   nir_def *r = nir_ior(b, nir_ushr_imm(b, a, 3), nir_ishl_imm(b, a, 7));
   kb_st(&k, 1, k.byte_off, nir_ixor(b, m, r));
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   uint32_t a = io->in[i];
   io->out[i] = (a * 0x9e3779b1u + 0x811c9dc5u) ^ ((a >> 3) | (a << 7));
}
const struct agx3c_kernel agx3c_k03 = {"k03", "(a*0x9e3779b1 + 0x811c9dc5) ^ ((a >> 3) | (a << 7))", AGX3C_LANES, 2, 0, 1, build, ref};
