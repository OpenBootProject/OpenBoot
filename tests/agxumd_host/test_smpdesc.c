// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GG2C1 C.5: agx_smpdesc_encode / agx_smpdesc_from_d3d11.  Oracle 1: the 7 distinct sampler records of the capture corpus (r_tex_* / r3_tex_* scenes of the agxgen tree; the 8-byte record at +0x40 of the
 * scene block, which tools/agxgen/tests/test_checks_fix1.py proves equal to the hardware word of the descriptor).  Oracle 2: the static analysis of SamplerStateFields (the corner values below are read off its arithmetic).
 * The brief counted 16 captured words; 7 distinct ones exist in the corpus (the other scenes repeat them), see GG2C1.md. */
#include <float.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_smpdesc.h"

static agx_smpdesc_in base(void)
{
    agx_smpdesc_in s;

    memset(&s, 0, sizeof s);
    s.mip = AGX_SMP_MIP_NONE;
    s.max_aniso = 1;
    s.lod_max = FLT_MAX;
    return s;
}

TEST(corpus_samplers_equal_the_captured_words)
{
    agx_smpdesc_in s;

    s = base();                                                    /* r3_tex_astc_8x8: nearest, nearest, no mips, clamp */
    CHECK_EQ(agx_smpdesc_encode(&s), 0x780000f0000ull);
    s = base(); s.min_linear = s.mag_linear = 1; s.mip = AGX_SMP_MIP_LINEAR; s.max_aniso = 16;      /* r_tex_aniso */
    CHECK_EQ(agx_smpdesc_encode(&s), 0x78012cf0000ull);
    s = base(); s.min_linear = s.mag_linear = 1;                   /* r_tex_linear */
    CHECK_EQ(agx_smpdesc_encode(&s), 0x780028f0000ull);
    s = base(); s.min_linear = s.mag_linear = 1; s.mip = AGX_SMP_MIP_LINEAR;                        /* r_tex_lod */
    CHECK_EQ(agx_smpdesc_encode(&s), 0x780128f0000ull);
    s = base(); s.min_linear = s.mag_linear = 1; s.addr[0] = s.addr[1] = s.addr[2] = AGX_SMP_REPEAT;     /* r_tex_repeat */
    CHECK_EQ(agx_smpdesc_encode(&s), 0x789228f0000ull);
    s = base(); s.min_linear = s.mag_linear = 1; s.addr[0] = s.addr[1] = s.addr[2] = AGX_SMP_MIRROR;     /* r_tex_mirror */
    CHECK_EQ(agx_smpdesc_encode(&s), 0x792428f0000ull);
    s = base(); s.min_linear = s.mag_linear = 1; s.addr[0] = s.addr[1] = s.addr[2] = AGX_SMP_BORDER; s.border = AGX_SMP_BORDER_OPAQUE_WHITE;   /* r_tex_border */
    CHECK_EQ(agx_smpdesc_encode(&s), 0x4000079b628f0000ull);
}

TEST(lod_clamps)
{
    agx_smpdesc_in s = base();

    s.lod_min = 0; s.lod_max = 15.0f;
    CHECK_EQ(agx_smpdesc_encode(&s) & 0xfffff, 0x3c0u << 10);
    s.lod_max = 20.0f;                                             /* above 15: 960 */
    CHECK_EQ(agx_smpdesc_encode(&s) >> 10 & 0x3ff, 960);
    s.lod_max = FLT_MAX;
    CHECK_EQ(agx_smpdesc_encode(&s) >> 10 & 0x3ff, 960);
    s.lod_max = 3.5f; s.lod_min = 1.0f;
    CHECK_EQ(agx_smpdesc_encode(&s) & 0x3ff, 64);
    CHECK_EQ(agx_smpdesc_encode(&s) >> 10 & 0x3ff, 224);
    s.lod_min = 5.0f; s.lod_max = 2.0f;                            /* min > max: both are the max */
    CHECK_EQ(agx_smpdesc_encode(&s) & 0x3ff, 128);
    CHECK_EQ(agx_smpdesc_encode(&s) >> 10 & 0x3ff, 128);
    s.lod_min = -3.0f; s.lod_max = -1.0f;                          /* negative: 0 */
    CHECK_EQ(agx_smpdesc_encode(&s) & 0xfffff, 0);
    s.lod_min = 0.0f; s.lod_max = 0.0f;
    CHECK_EQ(agx_smpdesc_encode(&s) & 0xfffff, 0);
    s.lod_min = 0.999f; s.lod_max = 1.0f;                          /* truncation: 63.936 -> 63 */
    CHECK_EQ(agx_smpdesc_encode(&s) & 0x3ff, 63);
}

TEST(bias_limits)
{
    agx_smpdesc_in s = base();
    static const struct { float b; int field; } t[] = {
        { 0.0f, 0 }, { 1.5f, 96 }, { -2.0f, -128 }, { 15.98f, 1022 }, { 15.99f, 1023 }, { 16.0f, 1023 }, { 100.0f, 1023 }, { -15.98f, -1022 }, { -16.0f, -1024 }, { -17.0f, -1024 }, { -1000.0f, -1024 },
        { 0.0078125f, 0 }, { -0.0078125f, 0 },                     /* below 1/64: truncates to 0 */
    };

    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
        s.lod_bias = t[i].b;
        CHECK_EQ(agx_smpdesc_encode(&s) >> 43 & 0x7ff, (unsigned)t[i].field & 0x7ffu);
    }
    s.lod_bias = 1.0f / 0.0f;
    CHECK_EQ(agx_smpdesc_encode(&s) >> 43 & 0x7ff, 1023);
}

TEST(compare_functions_reduction_and_default)
{
    agx_smpdesc_in s = base();
    static const struct { uint32_t d3d, hw; } c[] = { { 1, 7 }, { 2, 2 }, { 3, 4 }, { 4, 0 }, { 5, 3 }, { 6, 5 }, { 7, 1 }, { 8, 6 } };
    const uint32_t addr[3] = { 3, 3, 3 };
    const float border[4] = { 0, 0, 0, 0 };

    CHECK_EQ(agx_smpdesc_encode(&s) >> 39 & 0xf, 0xfu);            /* no comparison: Metal's default NEVER with the enable bit (captured) */
    for (unsigned i = 0; i < 8; i++) {
        agx_smpdesc_in d;

        CHECK_EQ(agx_smpdesc_from_d3d11(0x80u | 0x15u, addr, 0, 1, c[i].d3d, border, 0, FLT_MAX, &d), 0);   /* COMPARISON_MIN_MAG_LINEAR_MIP_POINT-like */
        CHECK_EQ(agx_smpdesc_encode(&d) >> 39 & 0xf, c[i].hw | 8u);
    }
    s.reduction = AGX_SMP_RED_MIN;
    CHECK_EQ(agx_smpdesc_encode(&s) >> 39 & 0xf, 1);                // minimum: bit 39, no enable bit
    s.reduction = AGX_SMP_RED_MAX;
    CHECK_EQ(agx_smpdesc_encode(&s) >> 39 & 0xf, 2);
    s.reduction = AGX_SMP_RED_NONE; s.compare = 1; s.cmp_func = AGX_SMP_CMP_ALWAYS;
    CHECK_EQ(agx_smpdesc_encode(&s) >> 39 & 0xf, 6u | 8u);
}

TEST(addresses_pixel_coords_aniso_mips_border)
{
    agx_smpdesc_in s = base();

    s.addr[0] = AGX_SMP_MIRROR_ONCE; s.addr[1] = AGX_SMP_BORDER; s.addr[2] = AGX_SMP_MIRROR;
    CHECK_EQ(agx_smpdesc_encode(&s) >> 29 & 7, 5);
    CHECK_EQ(agx_smpdesc_encode(&s) >> 32 & 7, 3);
    CHECK_EQ(agx_smpdesc_encode(&s) >> 35 & 7, 2);
    s.addr[0] = 9;                                                 /* an unknown mode: Apple's 4 */
    CHECK_EQ(agx_smpdesc_encode(&s) >> 29 & 7, 4);
    s = base(); s.pixel_coords = 1; s.addr[0] = AGX_SMP_REPEAT; s.addr[1] = AGX_SMP_MIRROR; s.addr[2] = AGX_SMP_BORDER; s.max_aniso = 8; s.mip = AGX_SMP_MIP_LINEAR;
    CHECK_EQ(agx_smpdesc_encode(&s) >> 38 & 1, 1);
    CHECK_EQ(agx_smpdesc_encode(&s) >> 29 & 7, 0);                 /* repeat / mirror -> clamp with pixel coordinates */
    CHECK_EQ(agx_smpdesc_encode(&s) >> 32 & 7, 0);
    CHECK_EQ(agx_smpdesc_encode(&s) >> 35 & 7, 3);                 /* border stays */
    CHECK_EQ(agx_smpdesc_encode(&s) >> 20 & 7, 0);                 /* no anisotropy, no mip bits */
    CHECK_EQ(agx_smpdesc_encode(&s) >> 27 & 3, 0);
    {
        static const struct { uint32_t a, l; } an[] = { { 1, 0 }, { 2, 1 }, { 3, 2 }, { 4, 2 }, { 5, 3 }, { 8, 3 }, { 9, 4 }, { 16, 4 } };

        for (unsigned i = 0; i < sizeof an / sizeof an[0]; i++) {
            s = base(); s.max_aniso = an[i].a;
            CHECK_EQ(agx_smpdesc_encode(&s) >> 20 & 7, an[i].l);
        }
    }
    s = base(); s.mip = AGX_SMP_MIP_NEAREST;
    CHECK_EQ(agx_smpdesc_encode(&s) >> 27 & 3, 1);
    s.mip = AGX_SMP_MIP_LINEAR;
    CHECK_EQ(agx_smpdesc_encode(&s) >> 27 & 3, 2);
    s = base(); s.mag_linear = 1;
    CHECK_EQ(agx_smpdesc_encode(&s) >> 23 & 7, 1);
    s = base(); s.min_linear = 1;
    CHECK_EQ(agx_smpdesc_encode(&s) >> 23 & 7, 4);
    for (uint32_t b = 0; b < 3; b++) {
        s = base(); s.border = b;
        CHECK_EQ(agx_smpdesc_encode(&s) >> 61, b);
    }
}

TEST(d3d11_translation)
{
    agx_smpdesc_in d;
    const uint32_t wrap[3] = { 1, 1, 1 };
    const float tb[4] = { 0, 0, 0, 0 }, ob[4] = { 0, 0, 0, 1 }, ow[4] = { 1, 1, 1, 1 }, odd[4] = { 0.9f, 0.9f, 0.9f, 1.0f };

    CHECK_EQ(agx_smpdesc_from_d3d11(0x15, wrap, 0, 1, 1, tb, 0, FLT_MAX, &d), 0);             /* MIN_MAG_MIP_LINEAR */
    CHECK_EQ(d.min_linear && d.mag_linear && d.mip == AGX_SMP_MIP_LINEAR, 1);
    CHECK_EQ(agx_smpdesc_from_d3d11(0x00, wrap, 0, 1, 1, tb, 0, FLT_MAX, &d), 0);             /* MIN_MAG_MIP_POINT */
    CHECK_EQ(d.min_linear + d.mag_linear, 0);
    CHECK_EQ(d.mip, AGX_SMP_MIP_NEAREST);
    CHECK_EQ(agx_smpdesc_from_d3d11(0x14, wrap, 0, 1, 1, tb, 0, FLT_MAX, &d), 0);             /* MIN_LINEAR_MAG_POINT_MIP_LINEAR? bit 4 + bit 2 = min linear, mag linear */
    CHECK_EQ(d.min_linear, 1);
    CHECK_EQ(d.mag_linear, 1);
    CHECK_EQ(agx_smpdesc_from_d3d11(0x10, wrap, 0, 1, 1, tb, 0, FLT_MAX, &d), 0);             /* MIN_LINEAR_MAG_MIP_POINT */
    CHECK_EQ(d.min_linear, 1);
    CHECK_EQ(d.mag_linear, 0);
    CHECK_EQ(agx_smpdesc_from_d3d11(0x55, wrap, -1.0f, 12, 1, tb, 0, FLT_MAX, &d), 0);        /* ANISOTROPIC */
    CHECK_EQ(d.max_aniso, 12);
    CHECK_EQ(d.min_linear && d.mag_linear && d.mip == AGX_SMP_MIP_LINEAR, 1);
    CHECK_EQ(agx_smpdesc_from_d3d11(0x155, wrap, 0, 4, 1, tb, 0, FLT_MAX, &d), 0);            /* MINIMUM_ANISOTROPIC */
    CHECK_EQ(d.reduction, AGX_SMP_RED_MIN);
    CHECK_EQ(agx_smpdesc_from_d3d11(0x1d5, wrap, 0, 4, 1, tb, 0, FLT_MAX, &d), 0);            /* MAXIMUM_ANISOTROPIC */
    CHECK_EQ(d.reduction, AGX_SMP_RED_MAX);
    {
        const uint32_t am[3] = { 5, 4, 2 };

        CHECK_EQ(agx_smpdesc_from_d3d11(0x15, am, 0, 1, 1, ow, 0, FLT_MAX, &d), 0);
        CHECK_EQ(d.addr[0], AGX_SMP_MIRROR_ONCE);
        CHECK_EQ(d.addr[1], AGX_SMP_BORDER);
        CHECK_EQ(d.addr[2], AGX_SMP_MIRROR);
        CHECK_EQ(d.border, AGX_SMP_BORDER_OPAQUE_WHITE);
    }
    CHECK_EQ(agx_smpdesc_from_d3d11(0x15, wrap, 0, 1, 1, ob, 0, FLT_MAX, &d), 0);
    CHECK_EQ(d.border, AGX_SMP_BORDER_OPAQUE_BLACK);
    CHECK_EQ(agx_smpdesc_from_d3d11(0x15, wrap, 0, 1, 1, odd, 0, FLT_MAX, &d), 1);            /* rounded */
    CHECK_EQ(d.border, AGX_SMP_BORDER_OPAQUE_WHITE);
    {
        const uint32_t bad[3] = { 0, 1, 1 };

        CHECK_EQ(agx_smpdesc_from_d3d11(0x15, bad, 0, 1, 1, tb, 0, FLT_MAX, &d), -1);
        CHECK_EQ(agx_smpdesc_from_d3d11(0x2000, wrap, 0, 1, 1, tb, 0, FLT_MAX, &d), -1);
        CHECK_EQ(agx_smpdesc_from_d3d11(0x95, wrap, 0, 1, 0, tb, 0, FLT_MAX, &d), -1);        /* comparison filter with COMPARISON_FUNC 0 */
    }
}
