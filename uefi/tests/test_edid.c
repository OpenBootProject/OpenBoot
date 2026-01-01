// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests for the pure EDID 1.4 builder (openboot/src/edid.c). */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "edid.h"

static const uint8_t golden[128] = {
  0x00,0xff,0xff,0xff,0xff,0xff,0xff,0x00, 0x3c,0x54,0x56,0x34,0x00,0x00,0x00,0x00,
  0x00,0x24,0x01,0x04,0xa5,0x22,0x16,0x78, 0x06,0xee,0x91,0xa3,0x54,0x4c,0x99,0x26,
  0x0f,0x50,0x54,0x00,0x00,0x00,0x01,0x01, 0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,
  0x01,0x01,0x01,0x01,0x01,0x01,0x48,0xc9, 0x80,0xa0,0xd0,0xba,0x8d,0x80,0x30,0x20,
  0x3a,0x00,0x59,0xdf,0x10,0x00,0x00,0x1a, 0x00,0x00,0x00,0xfc,0x00,0x4f,0x70,0x65,
  0x6e,0x42,0x6f,0x6f,0x74,0x0a,0x20,0x20, 0x20,0x20,0x00,0x00,0x00,0x10,0x00,0x00,
  0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x10,
  0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xa4 };

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static unsigned sum(const uint8_t *b)
{
    unsigned s = 0;
    for (unsigned i = 0; i < EDID_SIZE; i++) s += b[i];
    return s & 0xff;
}

static void edid_golden_3456x2234_at_254_6_ppi(void)
{
    uint8_t b[EDID_SIZE];
    CHECK(edid_build(b, 3456, 2234, 254600));
    CHECK(memcmp(b, golden, 128) == 0);
}

static void edid_checksum_sums_to_zero(void)
{
    uint8_t b[EDID_SIZE];
    CHECK(edid_build(b, 3456, 2234, 254600));
    CHECK(sum(b) == 0);
    CHECK(edid_build(b, 1920, 1080, 96000));
    CHECK(sum(b) == 0);
}

static void edid_dtd_fields_decode_to_the_panel(void)
{
    uint8_t b[EDID_SIZE];
    CHECK(edid_build(b, 3456, 2234, 254600));
    CHECK((b[54] | b[55] << 8) == 51528);
    CHECK((b[56] | (b[58] >> 4) << 8) == 3456);
    CHECK((b[59] | (b[61] >> 4) << 8) == 2234);
    CHECK((b[66] | (b[68] >> 4) << 8) == 345);
    CHECK((b[67] | (b[68] & 0xf) << 8) == 223);
    CHECK(b[21] == 34 && b[22] == 22);
    CHECK(b[126] == 0);
}

static void edid_mm_and_cm_round_from_the_unrounded_size(void)
{
    CHECK(edid_mm(3456, 254600) == 345);
    CHECK(edid_mm(2234, 254600) == 223);
    CHECK(edid_cm(3456, 254600) == 34);
    CHECK(edid_cm(2234, 254600) == 22);
    CHECK(edid_mm(3456, 96000) == 914);
    CHECK(edid_cm(3456, 96000) == 91);
    CHECK(edid_mm(3456, 0) == 0);
    CHECK(edid_cm(3456, 0) == 0);
}

static void f32_to_milli_decodes_dot_pitch_float(void)
{
    CHECK(edid_f32_to_milli(0x437e999a) == 254600);
    CHECK(edid_f32_to_milli(0x42c00000) == 96000);
    CHECK(edid_f32_to_milli(0x3f800000) == 1000);
}

static void f32_to_milli_rejects_zero_negative_nan_inf(void)
{
    static const uint32_t bad[] = { 0x00000000, 0x80000000, 0xc37e999a, 0x7f800000,
                                    0x7fc00000, 0x00000001, 0x3f000000, 0x47800000 };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(edid_f32_to_milli(bad[i]) == 0);
}

static void refused(uint32_t w, uint32_t h, uint32_t ppi)
{
    uint8_t b[EDID_SIZE];
    memset(b, 0xAA, sizeof(b));
    CHECK(!edid_build(b, w, h, ppi));
    for (unsigned i = 0; i < EDID_SIZE; i++) CHECK(b[i] == 0xAA);
}

static void edid_build_refuses_unencodable_geometry(void)
{
    uint8_t b[EDID_SIZE];
    refused(4096, 2234, 254600);
    refused(3456, 0, 254600);
    refused(3456, 2234, 0);
    refused(3456, 2234, 20000);   /* mm 4389 */
    refused(4095, 4095, 254600);  /* clock 108145 */
    CHECK(edid_build(b, 1920, 1080, 96000));
}

int main(void)
{
    edid_golden_3456x2234_at_254_6_ppi();
    edid_checksum_sums_to_zero();
    edid_dtd_fields_decode_to_the_panel();
    edid_mm_and_cm_round_from_the_unrounded_size();
    f32_to_milli_decodes_dot_pitch_float();
    f32_to_milli_rejects_zero_negative_nan_inf();
    edid_build_refuses_unencodable_geometry();
    puts("EDID tests OK");
    return 0;
}
