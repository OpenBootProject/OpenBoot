// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_smpdesc.c - see agxumd_smpdesc.h.  Mirrors SamplerStateFields field by field, including its float arithmetic (x * 64, truncation toward zero). */
#include <string.h>
#include "agxumd_smpdesc.h"

static uint32_t lod64(float v)                   /* fVar * 64.0, clamp to 960 (15.0), negative -> 0, 10 bits */
{
    float x = v * 64.0f;

    if (!(0.0f <= x))
        return 0;
    if (!(x <= 960.0f))
        x = 960.0f;
    return (uint32_t)(int)x & 0x3ffu;
}

static uint32_t addr_field(uint32_t a, int pixel)
{
    switch (a) {
    case AGX_SMP_CLAMP: return 0;
    case AGX_SMP_REPEAT: return pixel ? 0u : 1u;
    case AGX_SMP_MIRROR: return pixel ? 0u : 2u;
    case AGX_SMP_BORDER: return 3;
    case AGX_SMP_MIRROR_ONCE: return 5;
    default: return 4;                            /* Apple's fall-through value for an address mode it does not know */
    }
}

uint64_t agx_smpdesc_encode(const agx_smpdesc_in *in)
{
    const int norm = !in->pixel_coords;
    float lmin = in->lod_min < in->lod_max ? in->lod_min : in->lod_max;     /* min > max: Apple takes the max for both */
    uint64_t w;
    int32_t bias;

    w = lod64(lmin) | (uint64_t)lod64(in->lod_max) << 10;
    if (norm && in->max_aniso > 1) {
        uint32_t l = 0;

        while ((1u << l) < in->max_aniso && l < 7)
            l++;
        w |= (uint64_t)(l & 7u) << 20;
    }
    if (in->mag_linear)
        w |= 1ull << 23;
    if (in->min_linear)
        w |= 1ull << 25;
    if (norm && in->mip == AGX_SMP_MIP_NEAREST)
        w |= 1ull << 27;
    else if (norm && in->mip == AGX_SMP_MIP_LINEAR)
        w |= 1ull << 28;
    for (unsigned i = 0; i < 3; i++)
        w |= (uint64_t)addr_field(in->addr[i], in->pixel_coords) << (29 + 3 * i);
    if (in->pixel_coords)
        w |= 1ull << 38;
    if (in->reduction == AGX_SMP_RED_MIN)
        w |= 1ull << 39;
    else if (in->reduction == AGX_SMP_RED_MAX)
        w |= 1ull << 40;
    else
        w |= (uint64_t)(in->compare ? (in->cmp_func & 7u) : AGX_SMP_CMP_NEVER) << 39 | 1ull << 42;
    {
        float b = in->lod_bias * 64.0f;

        if (!(b > -2000.0f))                      /* also NaN: the cast would be undefined */
            b = -2000.0f;
        if (b > 2000.0f)
            b = 2000.0f;
        bias = (int32_t)b;
        if (bias < -0x3ff)
            bias = -0x400;
        if (bias > 0x3fe)
            bias = 0x3ff;
        w |= (uint64_t)((uint32_t)bias & 0x7ffu) << 43;
    }
    w |= (uint64_t)(in->border & 3u) << 61;
    return w;
}

static const uint8_t cmp_of_d3d11[9] = { AGX_SMP_CMP_NEVER, AGX_SMP_CMP_NEVER, AGX_SMP_CMP_LESS, AGX_SMP_CMP_EQUAL, AGX_SMP_CMP_LEQUAL, AGX_SMP_CMP_GREATER, AGX_SMP_CMP_NOT_EQUAL,
                                         AGX_SMP_CMP_GEQUAL, AGX_SMP_CMP_ALWAYS };

int agx_smpdesc_from_d3d11(uint32_t filter, const uint32_t addr[3], float lod_bias, uint32_t max_aniso, uint32_t cmp, const float border[4], float lod_min, float lod_max, agx_smpdesc_in *out)
{
    static const uint8_t am[6] = { 0xff, AGX_SMP_REPEAT, AGX_SMP_MIRROR, AGX_SMP_CLAMP, AGX_SMP_BORDER, AGX_SMP_MIRROR_ONCE };
    uint32_t red = (filter >> 7) & 3u;
    int rc = 0, bad = 0;

    memset(out, 0, sizeof *out);
    out->mip = AGX_SMP_MIP_NEAREST;
    out->max_aniso = 1;
    out->lod_min = lod_min;
    out->lod_max = lod_max;
    out->lod_bias = lod_bias;
    if (filter & ~0x1d5u)
        bad = 1;
    if (filter & 0x40u) {                                             /* anisotropic: all linear */
        out->min_linear = out->mag_linear = 1;
        out->mip = AGX_SMP_MIP_LINEAR;
        out->max_aniso = max_aniso < 1 ? 1 : (max_aniso > 16 ? 16 : max_aniso);
    } else {
        out->min_linear = (filter >> 4) & 1;
        out->mag_linear = (filter >> 2) & 1;
        out->mip = (filter & 1u) ? AGX_SMP_MIP_LINEAR : AGX_SMP_MIP_NEAREST;
    }
    for (unsigned i = 0; i < 3; i++) {
        if (addr[i] < 1 || addr[i] > 5) {
            bad = 1;
            out->addr[i] = AGX_SMP_CLAMP;
        } else
            out->addr[i] = am[addr[i]];
    }
    if (red == 1) {
        out->compare = 1;
        if (cmp < 1 || cmp > 8)
            bad = 1;
        else
            out->cmp_func = cmp_of_d3d11[cmp];
    } else if (red == 2)
        out->reduction = AGX_SMP_RED_MIN;
    else if (red == 3)
        out->reduction = AGX_SMP_RED_MAX;
    {
        /* nearest of the three hardware colours: transparent black (0,0,0,0), opaque black (0,0,0,1), opaque white (1,1,1,1) */
        static const float c[3][4] = { { 0, 0, 0, 0 }, { 0, 0, 0, 1 }, { 1, 1, 1, 1 } };
        float best = 1e30f;

        for (unsigned k = 0; k < 3; k++) {
            float d = 0;

            for (unsigned i = 0; i < 4; i++) {
                float e = border[i] - c[k][i];

                d += e * e;
            }
            if (d < best) {
                best = d;
                out->border = k;
            }
        }
        if (best != 0.0f)
            rc = 1;
    }
    if (bad) {
        memset(out, 0, sizeof *out);
        out->mip = AGX_SMP_MIP_NEAREST;
        out->max_aniso = 1;
        out->lod_max = 3.402823466e+38f;
        return -1;
    }
    return rc;
}
