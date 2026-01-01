// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k06: a = in[i]; out[i] = f2i32_sat(u2f(a) * 0.5) + f2i32_sat(i2f((int)a))
 * (int/float conversions, saturation, NaN -> 0 by the saturating opcode) */
#include "kb.h"
#include "agx3c_ref_float.h"
static nir_shader *build(void)
{
   struct kb k = kb_begin("k06");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_def *h = nir_fmul(b, nir_u2f32(b, a), nir_imm_float(b, 0.5f));
   nir_def *v1 = nir_f2i32_sat(b, h);
   nir_def *v2 = nir_f2i32_sat(b, nir_i2f32(b, a));
   kb_st(&k, 1, k.byte_off, nir_iadd(b, v1, v2));
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   uint32_t a = io->in[i];
   int32_t v1 = ref_f2i32_sat(ref_fmul((float)a, 0.5f));
   int32_t v2 = ref_f2i32_sat((float)(int32_t)a);
   io->out[i] = (uint32_t)v1 + (uint32_t)v2;
}
const struct agx3c_kernel agx3c_k06 = {"k06", "f2i_sat(u2f(a)*0.5) + f2i_sat(i2f((int)a))", AGX3C_LANES, 2, 1, 1, build, ref};
