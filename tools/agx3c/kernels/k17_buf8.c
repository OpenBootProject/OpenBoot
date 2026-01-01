// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k17: the eight pointer-table slots: seven inputs (slots 0, 2..7) and the output (slot 1), the shape of the hardware kernel g3_buf8 with different arithmetic:
 *   out[i] = in0[i] + in2[i]*3 + (in3[i] ^ in4[i]) + (in5[i] << (in6[i] & 7)) - in7[i] */
#include "kb.h"
static nir_shader *build(void)
{
   struct kb k = kb_begin("k17");
   nir_builder *b = &k.b;
   nir_def *v[8];
   for (unsigned s = 0; s < 8; s++)
      v[s] = s == 1 ? NULL : kb_ld(&k, s, k.byte_off);
   nir_def *r = nir_iadd(b, v[0], nir_imul_imm(b, v[2], 3));
   r = nir_iadd(b, r, nir_ixor(b, v[3], v[4]));
   r = nir_iadd(b, r, nir_ishl(b, v[5], nir_iand_imm(b, v[6], 7)));
   r = nir_isub(b, r, v[7]);
   kb_st(&k, 1, k.byte_off, r);
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   const uint32_t *x = (const uint32_t *)io->x[0];
   (void)x;
   io->out[i] = io->x[0][i] + io->x[2][i] * 3u + (io->x[3][i] ^ io->x[4][i]) + (io->x[5][i] << (io->x[6][i] & 7)) - io->x[7][i];
}
const struct agx3c_kernel agx3c_k17 = {"k17", "in0 + in2*3 + (in3^in4) + (in5 << (in6&7)) - in7  (8 buffers)", AGX3C_LANES, 8, 0, 1, build, ref};
