// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k16: integer divide and modulo, unsigned and signed, variable and constant divisors (S5 item 5).
 *   n = in[i], d = in2[i] >> (in[i+1] & 31)   (small divisors, many zeros and ones)
 *   out[ 0.. 63] = n / d (u)      out[ 64..127] = n % d (u)
 *   out[128..191] = n / d (s)     out[192..255] = n % d (s, truncated: irem)    out[256..319] = imod(n, d)
 *   out[320..383] = n / 7 (u)     out[384..447] = n % 10 (u)     out[448..511] = n / 8 (u: a shift, left to nir_opt_algebraic)
 *   out[512..575] = (int)n / -6   out[576..639] = imod((int)n, -5)
 * A zero divisor and INT_MIN / -1 give 0 (the rule of NIR's constant folder, documented in nir/agx3c_lower_idiv.c). */
#include "kb.h"
static nir_shader *build(void)
{
   struct kb k = kb_begin("k16");
   nir_builder *b = &k.b;
   nir_def *n = kb_ld(&k, 0, k.byte_off), *m = kb_ld(&k, 0, nir_iadd_imm(b, k.byte_off, 4)), *d0 = kb_ld(&k, 2, k.byte_off);
   nir_def *d = nir_ushr(b, d0, nir_iand_imm(b, m, 31));
   nir_def *o[10] = {
      nir_udiv(b, n, d), nir_umod(b, n, d), nir_idiv(b, n, d), nir_irem(b, n, d), nir_imod(b, n, d),
      nir_udiv_imm(b, n, 7), nir_umod_imm(b, n, 10), nir_udiv_imm(b, n, 8),
      nir_idiv(b, n, nir_imm_int(b, -6)), nir_imod(b, n, nir_imm_int(b, -5)),
   };
   for (unsigned j = 0; j < 10; j++)
      kb_st(&k, 1, nir_iadd_imm(b, k.byte_off, 256 * j), o[j]);
   return kb_finish(&k);
}
static uint32_t cdiv_u(uint32_t n, uint32_t d) { return d ? n / d : 0; }
static uint32_t cmod_u(uint32_t n, uint32_t d) { return d ? n % d : 0; }
static uint32_t cdiv_s(uint32_t n, uint32_t d)
{
   int32_t a = n, b = d;
   if (b == 0 || (a == INT32_MIN && b == -1))
      return 0;
   return (uint32_t)(a / b);
}
static uint32_t crem_s(uint32_t n, uint32_t d)
{
   int32_t a = n, b = d;
   if (b == 0 || (a == INT32_MIN && b == -1))
      return 0;
   return (uint32_t)(a % b);
}
static uint32_t cmod_s(uint32_t n, uint32_t d)
{
   int32_t a = n, b = d;
   if (b == 0 || (a == INT32_MIN && b == -1))
      return 0;
   int32_t r = a % b;
   return (uint32_t)((r == 0 || (a >= 0) == (b >= 0)) ? r : r + b);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   uint32_t n = io->in[i], m = io->in[i + 1], d = io->in2[i] >> (m & 31);
   io->out[i] = cdiv_u(n, d);
   io->out[64 + i] = cmod_u(n, d);
   io->out[128 + i] = cdiv_s(n, d);
   io->out[192 + i] = crem_s(n, d);
   io->out[256 + i] = cmod_s(n, d);
   io->out[320 + i] = n / 7u;
   io->out[384 + i] = n % 10u;
   io->out[448 + i] = n / 8u;
   io->out[512 + i] = cdiv_s(n, (uint32_t)-6);
   io->out[576 + i] = cmod_s(n, (uint32_t)-5);
}
const struct agx3c_kernel agx3c_k16 = {"k16", "udiv / umod / idiv / irem / imod by variable and constant divisors (zero divisor and INT_MIN/-1 give 0)",
                                       640, 3, 0, 1, build, ref,
                                       .notes = "no hardware divide sequence: lowered to a 32-step restoring division (nir/agx3c_lower_idiv.c), about 550 instructions per division"};
/* S6: k26 reuses this kernel under a register limit */
nir_shader *agx3c_k16_build(void) { return build(); }
void agx3c_k16_ref(const struct agx3c_io *io, uint32_t i) { ref(io, i); }
