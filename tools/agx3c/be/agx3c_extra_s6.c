// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c S6: the constructs of the S6 stage that must be refused with a clean message (arguments by raw slot, spilling limits).
 * `agx3c unsupported-s6` prints "name | expected text | actual message" per case (tests/test_s6_args.py). */
#include "nir.h"
#include "nir_builder.h"
#include "kb.h"
#include "agx3_extra.h"

static nir_shader *build_u6_args13(void)
{
   struct kb k = kb_begin("u6_args13");
   nir_builder *b = &k.b;
   nir_def *s = nir_load_push_constant(b, 1, 32, nir_imm_int(b, 48), .base = 0, .range = 52);       /* argument word 12: the 13th */
   kb_st(&k, 1, k.byte_off, nir_iadd(b, kb_ld(&k, 0, k.byte_off), s));
   return kb_finish(&k);
}

static nir_shader *build_u6_args_sub(void)
{
   struct kb k = kb_begin("u6_args_sub");
   nir_builder *b = &k.b;
   nir_def *s = nir_load_push_constant(b, 1, 16, nir_imm_int(b, 0), .base = 0, .range = 4);
   kb_st(&k, 1, k.byte_off, nir_iadd(b, kb_ld(&k, 0, k.byte_off), nir_u2u32(b, s)));
   return kb_finish(&k);
}

static nir_shader *build_u6_args_slots(void)
{
   struct kb k = kb_begin("u6_args_slots");
   nir_builder *b = &k.b;
   nir_def *s = kb_ld(&k, 6, k.byte_off);                                                            /* buffers 0..6 used: 7 pointer-table slots */
   nir_def *a = nir_load_push_constant(b, 1, 32, nir_imm_int(b, 12), .base = 0, .range = 16);        /* word 3: a second raw slot -> 7 + 2 > 8 */
   kb_st(&k, 1, k.byte_off, nir_iadd(b, nir_iadd(b, kb_ld(&k, 0, k.byte_off), s), a));
   return kb_finish(&k);
}

static nir_shader *build_u6_args_vec_dyn(void)
{
   struct kb k = kb_begin("u6_args_dyn");
   nir_builder *b = &k.b;
   nir_def *s = nir_load_push_constant(b, 1, 32, k.byte_off, .base = 0, .range = 16);               /* offset from the thread id */
   kb_st(&k, 1, k.byte_off, nir_iadd(b, kb_ld(&k, 0, k.byte_off), s));
   return kb_finish(&k);
}

const struct agx3_extra agx3_unsupported_s6[] = {
   {"u6_args13", "only 12 argument words fit", 0, 2, build_u6_args13},
   {"u6_args_sub", "R2b", 0, 2, build_u6_args_sub},
   {"u6_args_slots", "exceed the 8 pointer-table slots", 0, 7, build_u6_args_slots},
   {"u6_args_dyn", "non-constant offset", 0, 2, build_u6_args_vec_dyn},
   {NULL, NULL, 0, 0, NULL},
};
