// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k07: a = in[i]; b = in[i+1]; out[i] = (int)a < (int)b ? a*3 : a+i
 * (bool materialisation, bcsel, byte-offset load +4, tid as an ALU value) */
#include "kb.h"
static nir_shader *build(void)
{
   struct kb k = kb_begin("k07");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_def *n = kb_ld(&k, 0, nir_iadd_imm(b, k.byte_off, 4));
   nir_def *c = nir_ilt(b, a, n);
   nir_def *v = nir_bcsel(b, c, nir_imul_imm(b, a, 3), nir_iadd(b, a, k.gid));
   kb_st(&k, 1, k.byte_off, v);
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   uint32_t a = io->in[i], n = io->in[i + 1];
   io->out[i] = (int32_t)a < (int32_t)n ? a * 3u : a + i;
}
const struct agx3c_kernel agx3c_k07 = {"k07", "(int)a < (int)in[i+1] ? a*3 : a+i", AGX3C_LANES, 2, 0, 1, build, ref};
