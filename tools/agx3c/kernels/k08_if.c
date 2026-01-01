// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k08: a = in[i]; if (a > 5u) out[i] = a + 1;   (else the sentinel stays)
 * (if scope, store under the mask) */
#include "kb.h"
static nir_shader *build(void)
{
   struct kb k = kb_begin("k08");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off);
   nir_push_if(b, nir_ult(b, nir_imm_int(b, 5), a));
   kb_st(&k, 1, k.byte_off, nir_iadd_imm(b, a, 1));
   nir_pop_if(b, NULL);
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   uint32_t a = io->in[i];
   if (a > 5u)
      io->out[i] = a + 1;
}
const struct agx3c_kernel agx3c_k08 = {"k08", "if (a > 5u) out[i] = a + 1", AGX3C_LANES, 2, 0, 0, build, ref};
