// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k05: x = float((int)in[i]); out[i] = bits(fmax(fma(x,1.7,0.3) - x*0.25, -0.75))
 * (f32 add/sub/mul/fma/max, flushing in both oracles). All operations are exact (no fusing). */
#include "kb.h"
#include "agx3c_ref_float.h"
static nir_shader *build(void)
{
   struct kb k = kb_begin("k05");
   nir_builder *b = &k.b;
   nir_def *x = nir_i2f32(b, kb_ld(&k, 0, k.byte_off));
   nir_def *t = nir_ffma(b, x, nir_imm_float(b, 1.7f), nir_imm_float(b, 0.3f));
   nir_def *u = nir_fmul(b, x, nir_imm_float(b, 0.25f));
   nir_def *d = nir_fadd(b, t, nir_fneg(b, u));
   kb_st(&k, 1, k.byte_off, nir_fmax(b, d, nir_imm_float(b, -0.75f)));
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   float x = (float)(int32_t)io->in[i];
   float t = ref_ffma(x, 1.7f, 0.3f);
   float u = ref_fmul(x, 0.25f);
   float d = ref_fadd(t, -u);
   io->out[i] = agx3c_f2u(fmaxf(d, -0.75f));
}
const struct agx3c_kernel agx3c_k05 = {"k05", "x=float((int)a); fmax(fma(x,1.7,0.3) - x*0.25, -0.75)", AGX3C_LANES, 2, 1, 1, build, ref};
