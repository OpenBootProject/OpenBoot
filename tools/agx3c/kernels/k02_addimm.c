// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k02: out[i] = in[i] + 0x13579bdf    (ldimm, iadd, last use of the final read) */
#include "kb.h"
static nir_shader *build(void)
{
   struct kb k = kb_begin("k02");
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   kb_st(&k, 1, k.byte_off, nir_iadd_imm(&k.b, a, 0x13579bdf));
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i) { io->out[i] = io->in[i] + 0x13579bdfu; }
const struct agx3c_kernel agx3c_k02 = {"k02", "out[i] = in[i] + 0x13579bdf", AGX3C_LANES, 2, 0, 1, build, ref};
