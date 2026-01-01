// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_msaa.c - see agxumd_msaa.h */
#include "agxumd_msaa.h"
#include "agxumd_gg.h"

int agx_msaa_count_ok(uint32_t s) { return s == 2u || s == 4u || s == 8u; }

uint32_t agx_msaa_code(uint32_t s) { return s == 4u ? 1u : s == 8u ? 2u : 0u; }   /* build.py: samples.bit_length() - 2 if samples > 2 else 0 */

void agx_msaa_stretch(uint32_t s, uint32_t *sx, uint32_t *sy)
{
    *sx = s == 8u ? 4u : s == 4u ? 2u : 1u;
    *sy = s > 1u ? 2u : 1u;
}

void agx_msaa_user(uint32_t s, uint32_t *mode, uint32_t *tw, uint32_t *th)
{
    *mode = s == 2u ? 0x20000u : s >= 4u ? 0x40000u : 0u;
    *tw = s == 8u ? 0x10u : 0x20u;
    *th = s == 8u ? 0x10u : s == 4u ? 0x10u : 0x20u;
}

int agx_msaa_position(uint32_t s, uint32_t i, uint32_t *x, uint32_t *y)
{
    static const uint8_t p1[1][2] = { { 8, 8 } };
    static const uint8_t p2[2][2] = { { 12, 12 }, { 4, 4 } };
    static const uint8_t p4[4][2] = { { 6, 2 }, { 14, 6 }, { 2, 10 }, { 10, 14 } };
    static const uint8_t p8[8][2] = { { 9, 5 }, { 7, 11 }, { 13, 9 }, { 5, 3 }, { 3, 13 }, { 1, 7 }, { 11, 15 }, { 15, 1 } };
    const uint8_t (*t)[2] = s == 1u ? p1 : s == 2u ? p2 : s == 4u ? p4 : s == 8u ? p8 : 0;

    if (!t || i >= s)
        return -1;
    *x = t[i][0];
    *y = t[i][1];
    return 0;
}

uint32_t agx_msaa_target_mask(uint32_t s)
{
    uint32_t l = 0;

    while ((2u << l) <= s)
        l++;
    return 5u * l;
}

uint32_t agx_msaa_levels(uint32_t samples, uint32_t rt_or_depth, uint32_t bytes)
{
    if (!(agx_gg_bits() & AGX_GG_MSAA) || !agx_msaa_count_ok(samples))
        return 0;
    return rt_or_depth && bytes && bytes <= AGX_MSAA_MAX_BYTES ? 1u : 0u;
}

uint32_t agx_msaa_format_bits(uint32_t rt_or_depth, uint32_t bytes)
{
    if (!(agx_gg_bits() & AGX_GG_MSAA) || !rt_or_depth || !bytes || bytes > AGX_MSAA_MAX_BYTES)
        return 0;
    return AGX_FSUP_MS_RENDERTARGET | AGX_FSUP_MS_LOAD;
}

/* the D3D11 cast sets with a TYPELESS format (fam[0]), only the members whose requirement allows MSAA; 21 / 22 / 46 / 47 / 89 and the BC / R9G9B9E5 families are never MSAA (agxumd_msaa.h) */
static const uint8_t ms_fam[][8] = {     /* 0-terminated */
    { 1, 2, 3, 4 }, { 5, 6, 7, 8 }, { 9, 10, 11, 12, 13, 14 }, { 15, 16, 17, 18 }, { 19, 20 }, { 23, 24, 25 }, { 27, 28, 29, 30, 31, 32 }, { 33, 34, 35, 36, 37, 38 },
    { 39, 40, 41, 42, 43 }, { 44, 45 }, { 48, 49, 50, 51, 52 }, { 53, 54, 55, 56, 57, 58, 59 }, { 60, 61, 62, 63, 64 }, { 90, 87, 91 }, { 92, 88, 93 },
};

int agx_msaa_cast_family(uint32_t dxgi, const uint8_t **fam, unsigned *n)
{
    for (unsigned i = 0; dxgi && i < sizeof ms_fam / sizeof ms_fam[0]; i++) {
        unsigned k = 0, hit = 0;

        for (; k < 8 && ms_fam[i][k]; k++)
            hit |= ms_fam[i][k] == dxgi;
        if (hit) {
            *fam = ms_fam[i];
            *n = k;
            return 1;
        }
    }
    return 0;
}
