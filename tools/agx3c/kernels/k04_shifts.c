// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k04: a = in[i], s = in2[i];
 *   out[0*64+i] = a ushr (s & 31)   out[1*64+i] = a ishr s   out[2*64+i] = a ishl s
 * (second input buffer, variable shifts; NIR masks the amount of ishr/ishl itself) */
#include "kb.h"
static nir_shader *build(void)
{
   struct kb k = kb_begin("k04");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_def *s = kb_ld(&k, 2, k.byte_off);
   kb_st(&k, 1, k.byte_off, nir_ushr(b, a, nir_iand_imm(b, s, 31)));
   kb_st(&k, 1, nir_iadd_imm(b, k.byte_off, 256), nir_ishr(b, a, s));
   kb_st(&k, 1, nir_iadd_imm(b, k.byte_off, 512), nir_ishl(b, a, s));
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   uint32_t a = io->in[i], s = io->in2[i];
   io->out[i] = a >> (s & 31);
   io->out[64 + i] = (uint32_t)((int32_t)a >> (s & 31));
   io->out[128 + i] = a << (s & 31);
}
const struct agx3c_kernel agx3c_k04 = {"k04", "out[i]=a>>(s&31) logical; out[64+i]=a>>s arith; out[128+i]=a<<s (s=in2[i])", 3 * AGX3C_LANES, 3, 0, 1, build, ref};
