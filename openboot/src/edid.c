/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

// Pure EDID 1.4 builder: integers only, no globals, no MMIO.

#include "edid.h"

#define EDID_H_BLANK 160U
#define EDID_H_FRONT 48U
#define EDID_H_SYNC  32U
#define EDID_V_BLANK 141U
#define EDID_V_FRONT 3U
#define EDID_V_SYNC  10U
#define EDID_REFRESH 60U

uint32_t edid_f32_to_milli(uint32_t bits)
{
    if (bits >> 31) return 0;
    uint32_t exp = (bits >> 23) & 0xffU;
    if (exp < 127U || exp > 142U) return 0; // < 1.0, denormal, >= 65536.0, Inf/NaN
    uint64_t m = (uint64_t)((bits & 0x7fffffU) | 0x800000U);
    uint32_t shift = 150U - exp;            // 8..23
    return (uint32_t)((m * 1000U + ((uint64_t)1 << (shift - 1))) >> shift);
}

uint32_t edid_mm(uint32_t pixels, uint32_t milli_ppi)
{
    if (milli_ppi == 0) return 0;
    return (uint32_t)(((uint64_t)pixels * 25400U + milli_ppi / 2U) / milli_ppi);
}

uint32_t edid_cm(uint32_t pixels, uint32_t milli_ppi)
{
    if (milli_ppi == 0) return 0;
    return (uint32_t)(((uint64_t)pixels * 2540U + milli_ppi / 2U) / milli_ppi);
}

static void put_dtd(uint8_t *d, uint32_t w, uint32_t h, uint32_t clock, uint32_t wmm, uint32_t hmm)
{
    d[0] = (uint8_t)clock;
    d[1] = (uint8_t)(clock >> 8);
    d[2] = (uint8_t)w;
    d[3] = (uint8_t)EDID_H_BLANK;
    d[4] = (uint8_t)(((w >> 8) << 4) | (EDID_H_BLANK >> 8));
    d[5] = (uint8_t)h;
    d[6] = (uint8_t)EDID_V_BLANK;
    d[7] = (uint8_t)(((h >> 8) << 4) | (EDID_V_BLANK >> 8));
    d[8] = (uint8_t)EDID_H_FRONT;
    d[9] = (uint8_t)EDID_H_SYNC;
    d[10] = (uint8_t)(((EDID_V_FRONT & 0xfU) << 4) | (EDID_V_SYNC & 0xfU));
    d[11] = 0;
    d[12] = (uint8_t)wmm;
    d[13] = (uint8_t)hmm;
    d[14] = (uint8_t)(((wmm >> 8) << 4) | (hmm >> 8));
    d[15] = 0;
    d[16] = 0;
    d[17] = 0x1a; // digital separate sync, +HSync, -VSync
}

bool edid_build(uint8_t out[EDID_SIZE], uint32_t width, uint32_t height, uint32_t milli_ppi)
{
    if (width == 0 || width > 4095U || height == 0 || height > 4095U || milli_ppi == 0) return false;
    uint32_t wmm = edid_mm(width, milli_ppi), hmm = edid_mm(height, milli_ppi);
    uint32_t wcm = edid_cm(width, milli_ppi), hcm = edid_cm(height, milli_ppi);
    if (wmm == 0 || wmm > 4095U || hmm == 0 || hmm > 4095U) return false;
    if (wcm > 255U || hcm > 255U) return false;
    uint64_t pix = (uint64_t)(width + EDID_H_BLANK) * (height + EDID_V_BLANK) * EDID_REFRESH;
    uint32_t clock = (uint32_t)((pix + 5000U) / 10000U); // 10 kHz units
    if (clock == 0 || clock > 65535U) return false;

    static const uint8_t head[38] = {
        0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00,
        0x3c, 0x54,             // manufacturer "OBT"
        0x56, 0x34,             // product 0x3456
        0, 0, 0, 0,             // serial
        0x00, 0x24,             // week 0, year 2026
        0x01, 0x04,             // EDID 1.4
        0xa5,                   // digital, 8 bpc, DisplayPort
        0, 0,                   // size in cm: patched below
        0x78,                   // gamma 2.2
        0x06,                   // sRGB, preferred timing is native
        0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54, // sRGB chromaticity
        0x00, 0x00, 0x00,       // no established timings
    };
    static const uint8_t name[18] = {
        0x00, 0x00, 0x00, 0xfc, 0x00, 'O', 'p', 'e', 'n', 'B', 'o', 'o', 't', 0x0a, 0x20, 0x20, 0x20, 0x20,
    };
    uint8_t b[EDID_SIZE];
    for (uint32_t i = 0; i < EDID_SIZE; i++) b[i] = 0;
    for (uint32_t i = 0; i < sizeof(head); i++) b[i] = head[i];
    b[21] = (uint8_t)wcm;
    b[22] = (uint8_t)hcm;
    for (uint32_t i = 38; i < 54; i++) b[i] = 0x01; // standard timings: unused
    put_dtd(&b[54], width, height, clock, wmm, hmm);
    for (uint32_t i = 0; i < sizeof(name); i++) b[72 + i] = name[i];
    b[93] = 0x10;  // descriptor 3: dummy
    b[111] = 0x10; // descriptor 4: dummy
    uint32_t sum = 0;
    for (uint32_t i = 0; i < 127U; i++) sum += b[i];
    b[127] = (uint8_t)(0U - sum);
    for (uint32_t i = 0; i < EDID_SIZE; i++) out[i] = b[i];
    return true;
}
