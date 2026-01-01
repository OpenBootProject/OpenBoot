// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k22: boolean handling (S5 item 6): a boolean stored to memory, a select of booleans, a select with a constant boolean arm, boolean logic feeding a select.
 *   a = in[i], c = in2[i];   p = a < c (signed), q = a < c (unsigned), r = (a & 1) != 0
 *   out[i]       = p ? 0xffffffff : 0                   (NIR's true: the boolean is stored as ~0)
 *   out[64 + i]  = (p ? q : r) ? 0xffffffff : 0         (bcsel selecting booleans)
 *   out[128 + i] = (r ? true : q) ? 111 : 222           (a constant boolean arm)
 *   out[192 + i] = ((p & q) | !r) ? a : c               (boolean logic feeding a select)
 * Float compares feeding selects stay refused (docs/BACKEND.md). */
#include "kb.h"
static nir_shader *build(void)
{
   struct kb k = kb_begin("k22");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off), *c = kb_ld(&k, 2, k.byte_off);
   nir_def *p = nir_ilt(b, a, c), *q = nir_ult(b, a, c), *r = nir_ine_imm(b, nir_iand_imm(b, a, 1), 0);
   kb_st(&k, 1, k.byte_off, nir_b2b32(b, p));
   nir_def *s1 = nir_bcsel(b, p, q, r);
   kb_st(&k, 1, nir_iadd_imm(b, k.byte_off, 256), nir_b2b32(b, s1));
   nir_def *s2 = nir_bcsel(b, r, nir_imm_true(b), q);
   kb_st(&k, 1, nir_iadd_imm(b, k.byte_off, 512), nir_bcsel(b, s2, nir_imm_int(b, 111), nir_imm_int(b, 222)));
   nir_def *lg = nir_ior(b, nir_iand(b, p, q), nir_inot(b, r));
   kb_st(&k, 1, nir_iadd_imm(b, k.byte_off, 768), nir_bcsel(b, lg, a, c));
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   uint32_t a = io->in[i], c = io->in2[i];
   bool p = (int32_t)a < (int32_t)c, q = a < c, r = (a & 1) != 0;
   io->out[i] = p ? 0xffffffffu : 0;
   io->out[64 + i] = (p ? q : r) ? 0xffffffffu : 0;
   io->out[128 + i] = (r ? true : q) ? 111 : 222;
   io->out[192 + i] = ((p && q) || !r) ? a : c;
}
const struct agx3c_kernel agx3c_k22 = {"k22", "booleans: stored as ~0, selected, with a constant arm, logic feeding a select", 256, 3, 0, 1, build, ref};
