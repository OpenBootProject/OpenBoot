// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k21: per-lane device atomics without a result (S5 item 4), the shape of the hardware kernels g3_atoml_*: every lane updates its own words, the out buffer
 * starts from init words.
 *   region j is out[64 * j + i], j = 0..5:   add in[i]   umin in2[i]   smax in[i]^in2[i]   and in2[i]   or in[i]   xor in[i]+in2[i]
 * Atomics with a result, exchange, compare-exchange and addresses that several lanes share are refused (docs/BACKEND.md). */
#include "kb.h"
static uint32_t init_words[384];
static nir_shader *build(void)
{
   struct kb k = kb_begin("k21");
   nir_builder *b = &k.b;
   nir_def *a = kb_ld(&k, 0, k.byte_off), *c = kb_ld(&k, 2, k.byte_off);
   nir_def *vals[6] = {a, c, nir_ixor(b, a, c), c, a, nir_iadd(b, a, c)};
   nir_atomic_op ops[6] = {nir_atomic_op_iadd, nir_atomic_op_umin, nir_atomic_op_imax, nir_atomic_op_iand, nir_atomic_op_ior, nir_atomic_op_ixor};
   for (unsigned j = 0; j < 6; j++)
      nir_ssbo_atomic(b, 32, nir_imm_int(b, 1), nir_iadd_imm(b, k.byte_off, 256 * j), vals[j], .atomic_op = ops[j]);
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   uint32_t a = io->in[i], c = io->in2[i];
   uint32_t *o = io->out;
   o[i] += a;
   o[64 + i] = o[64 + i] < c ? o[64 + i] : c;
   o[128 + i] = (int32_t)o[128 + i] > (int32_t)(a ^ c) ? o[128 + i] : (a ^ c);
   o[192 + i] &= c;
   o[256 + i] |= a;
   o[320 + i] ^= a + c;
}
static void init_k21(void) __attribute__((constructor));
static void init_k21(void)
{
   for (unsigned i = 0; i < 384; i++)
      init_words[i] = i * 0x9e3779b1u + 0x1234567u;
}
const struct agx3c_kernel agx3c_k21 = {"k21", "six per-lane atomics without result (add umin smax and or xor) on out words that start from init words", 384, 3, 0, 0, build, ref,
                                       .init = init_words, .ninit = 384,
                                       .notes = "no result, one word per lane (index = global_invocation_id.x of a one-dimensional dispatch)"};
