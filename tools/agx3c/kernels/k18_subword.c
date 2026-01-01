// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k18: sub-word memory (S5 item 1): u8, i8, u16, i16 loads with the documented extension rules, 8 / 16-bit stores of the low bits.
 *   in is read as bytes: u8 at byte i, i8 at byte 64 + i, u16 at byte 128 + 2i, i16 at byte 256 + 2i
 *   out[i]       = u8 + i8*3 + (u16 ^ i16)
 *   out[64 + i]  = (u8 << 3) - i16                        (to check the extensions separately: i8 and i16 sign-extended, u8 and u16 zero-extended)
 *   byte  1024 + i      <- (uint8) (u8 + i8 + u16 + i16)    (store 8)
 *   half  1280 + 2i     <- (uint16)(u16 ^ (i8 << 4))        (store 16)
 *   byte  1536 + i      <- i8 loaded and stored back as it is (a load into the low half stored from the low half)
 * The bytes of the out buffer that no store writes keep the sentinel. */
#include <string.h>
#include "kb.h"
static nir_shader *build(void)
{
   struct kb k = kb_begin("k18");
   nir_builder *b = &k.b;
   nir_def *u8 = nir_u2u32(b, kb_ldw(&k, 0, k.gid, 1, 8, 1));
   nir_def *raw8 = kb_ldw(&k, 0, nir_iadd_imm(b, k.gid, 64), 1, 8, 1);
   nir_def *i8 = nir_i2i32(b, raw8);
   nir_def *h = nir_ishl_imm(b, k.gid, 1);
   nir_def *u16 = nir_u2u32(b, kb_ldw(&k, 0, nir_iadd_imm(b, h, 128), 1, 16, 2));
   nir_def *i16 = nir_i2i32(b, kb_ldw(&k, 0, nir_iadd_imm(b, h, 256), 1, 16, 2));
   kb_st(&k, 1, k.byte_off, nir_iadd(b, nir_iadd(b, u8, nir_imul_imm(b, i8, 3)), nir_ixor(b, u16, i16)));
   kb_st(&k, 1, nir_iadd_imm(b, k.byte_off, 256), nir_isub(b, nir_ishl_imm(b, u8, 3), i16));
   nir_def *sum = nir_iadd(b, nir_iadd(b, u8, i8), nir_iadd(b, u16, i16));
   nir_store_ssbo(b, nir_u2u8(b, sum), nir_imm_int(b, 1), nir_iadd_imm(b, k.gid, 1024), .write_mask = 1, .align_mul = 1);
   nir_store_ssbo(b, nir_u2u16(b, nir_ixor(b, u16, nir_ishl_imm(b, i8, 4))), nir_imm_int(b, 1), nir_iadd_imm(b, h, 1280), .write_mask = 1, .align_mul = 2);
   nir_store_ssbo(b, raw8, nir_imm_int(b, 1), nir_iadd_imm(b, k.gid, 1536), .write_mask = 1, .align_mul = 1);
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i)
{
   const uint8_t *in = (const uint8_t *)io->in;
   uint8_t *out = (uint8_t *)io->out;
   uint32_t u8 = in[i], i8 = (uint32_t)(int32_t)(int8_t)in[64 + i];
   uint16_t w16, v16;
   memcpy(&w16, in + 128 + 2 * i, 2);
   memcpy(&v16, in + 256 + 2 * i, 2);
   uint32_t u16 = w16, i16 = (uint32_t)(int32_t)(int16_t)v16;
   io->out[i] = u8 + i8 * 3u + (u16 ^ i16);
   io->out[64 + i] = (u8 << 3) - i16;
   out[1024 + i] = (uint8_t)(u8 + i8 + u16 + i16);
   uint16_t s16 = (uint16_t)(u16 ^ (i8 << 4));
   memcpy(out + 1280 + 2 * i, &s16, 2);
   out[1536 + i] = in[64 + i];
}
const struct agx3c_kernel agx3c_k18 = {"k18", "u8 / i8 / u16 / i16 loads (zero and sign extension), 8 / 16-bit stores",
                                       400, 2, 0, 0, build, ref, .in_words = 128,
                                       .notes = "sub-word loads write the low half of the destination (g3_ld8_lo, g3_ld16_lo); extensions: op11084 (g3_i16_sx), shl + ashr (g3_i8_sx), mask"};
