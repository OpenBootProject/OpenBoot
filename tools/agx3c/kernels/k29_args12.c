// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k29 (S6): all twelve argument words (the 6 raw slots 2..7 of the kernel table, the maximum): out[i] = sum over j of a_j * (i + j + 1) (xor-folded with a_j for odd j). */
#include "kb.h"
static nir_def *arg(nir_builder *b, unsigned j) { return nir_load_push_constant(b, 1, 32, nir_imm_int(b, 4 * j), .base = 0, .range = 48); }
static nir_shader *build(void)
{
   struct kb k = kb_begin("k29");
   nir_builder *b = &k.b;
   nir_def *s = nir_imm_int(b, 0);
   for (unsigned j = 0; j < 12; j++) {
      nir_def *m = nir_imul(b, arg(b, j), nir_iadd_imm(b, k.gid, j + 1));
      s = (j & 1) ? nir_ixor(b, nir_iadd(b, s, m), arg(b, j)) : nir_iadd(b, s, m);
   }
   kb_st(&k, 1, k.byte_off, s);
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   uint32_t s = 0;
   for (uint32_t j = 0; j < 12; j++) {
      uint32_t m = io->args[j] * (i + j + 1);
      s = (j & 1) ? ((s + m) ^ io->args[j]) : s + m;
   }
   io->out[i] = s;
}
const struct agx3c_kernel agx3c_k29 = {"k29", "twelve argument words (6 raw slots, the limit)", 64, 2, 0, 0, build, ref, .nargs = 12,
                                       .notes = "arguments: raw pointer-table slots 2..7 (ktabx rawmask 0xfc)"};
