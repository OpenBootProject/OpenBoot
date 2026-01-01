// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GG3SPEC M (GG3M, AGX_GG_MSAA): the MSAA words, the quality-level / format-support answers, the surface sizes.  The expected numbers are agxgen's (tools/agxgen rules.MSAA_USER / SAMPLE_POSITIONS /
 * msaa_target_mask, formats.ms_layout / MS_FACTOR: r_ms2 / r_ms4 / r_ms8, HW-proven, hardware fact); the passes built through generator v1 are compared with agxgen's own containers below. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_d3d11dev.h"
#include "agxumd_d3d11.h"
#include "agxumd_gen1.h"
#include "agxumd_gg.h"
#include "agxumd_msaa.h"
/* FMTALL and ALULINK joined the default in package 203; the MSAA family tests (R11: MSAA stays opt-in) start from the default without them.  MSAA + FMTALL: msaa_levels of one family format of the first MSAA loop answers 0 (open, see PKG203.md) */
#define MSAA_BASE (AGX_GG_DEFAULT & ~(AGX_GG_MSAA | AGX_GG_INTRT | AGX_GG_MSDEPTH))   /* DEF217: MSAA + INTRT are in the default; DEF218: MSDEPTH too; the bit-clear checks start without them */

TEST(msaa_words_equal_the_agxgen_rules)
{
    static const uint32_t mode[3] = { 0x20000u, 0x40000u, 0x40000u }, tw[3] = { 32, 32, 16 }, th[3] = { 32, 16, 16 }, mask[3] = { 0x50, 0xa0, 0xf0 }, code[3] = { 0, 1, 2 };
    static const uint8_t pos[3][8][2] = {
        { { 12, 12 }, { 4, 4 } },
        { { 6, 2 }, { 14, 6 }, { 2, 10 }, { 10, 14 } },
        { { 9, 5 }, { 7, 11 }, { 13, 9 }, { 5, 3 }, { 3, 13 }, { 1, 7 }, { 11, 15 }, { 15, 1 } } };
    static const uint32_t sx[3] = { 1, 2, 4 }, sy[3] = { 2, 2, 2 };
    uint32_t k;

    for (k = 0; k < 3; k++) {
        const uint32_t n = 2u << k;
        uint32_t m, w, h, x, y, a, b, i;

        CHECK(agx_msaa_count_ok(n));
        agx_msaa_user(n, &m, &w, &h);
        CHECK_EQ(m, mode[k]);
        CHECK_EQ(w, tw[k]);
        CHECK_EQ(h, th[k]);
        CHECK_EQ(agx_msaa_target_mask(n), mask[k] >> 4);   /* the field value at word bit 8 (was << 4 at bit 4: the same word) */
        CHECK_EQ(agx_msaa_code(n), code[k]);
        agx_msaa_stretch(n, &a, &b);
        CHECK_EQ(a, sx[k]);
        CHECK_EQ(b, sy[k]);
        for (i = 0; i < n; i++) {
            CHECK_EQ(agx_msaa_position(n, i, &x, &y), 0);
            CHECK_EQ(x, (uint32_t)pos[k][i][0]);
            CHECK_EQ(y, (uint32_t)pos[k][i][1]);
        }
        CHECK_EQ(agx_msaa_position(n, n, &x, &y), -1);
    }
    CHECK(!agx_msaa_count_ok(1) && !agx_msaa_count_ok(3) && !agx_msaa_count_ok(16) && !agx_msaa_count_ok(32));
    {   /* the 1-sample pass: centre sample, no msaa mode */
        uint32_t m, w, h, x, y;

        agx_msaa_user(1, &m, &w, &h);
        CHECK_EQ(m, 0u);
        CHECK_EQ(w, 32u);
        CHECK_EQ(h, 32u);
        CHECK_EQ(agx_msaa_position(1, 0, &x, &y), 0);
        CHECK(x == 8u && y == 8u);
    }
}

TEST(smalls_the_d3d_standard_sample_positions_are_the_hardwares)
{
    /* D3D11 spec standard pattern (Wine standard_pos4 and the D3D11 table for 2x / 8x), in 1/16 pixel from the pixel centre; dxil-spirv's GetSamplePosition table (entry N - 1 + i) carries the same
     * numbers.  Apple's sample_pos_f (rules.SAMPLE_POSITIONS, 1/16 from the top-left corner, centre 8) minus 8 must equal them (SMALLS.md). */
    static const int d3d[3][8][2] = {
        { {  4,  4 }, { -4, -4 } },
        { { -2, -6 }, {  6, -2 }, { -6,  2 }, {  2,  6 } },
        { {  1, -3 }, { -1,  3 }, {  5,  1 }, { -3, -5 }, { -5,  5 }, { -7, -1 }, {  3,  7 }, {  7, -7 } },
    };
    uint32_t k, i, x, y;

    for (k = 0; k < 3; k++)
        for (i = 0; i < (2u << k); i++) {
            CHECK_EQ(agx_msaa_position(2u << k, i, &x, &y), 0);
            CHECK_EQ((int)x - 8, d3d[k][i][0]);
            CHECK_EQ((int)y - 8, d3d[k][i][1]);
        }
}

TEST(msaa_surface_sizes_equal_formats_ms_layout)
{
    /* formats.ms_layout(fmt, w, h, s) -> (data, tag, segment) of agxgen */
    static const struct { uint32_t dxgi, w, h, s, data, tag, seg; } c[] = {
        { AGX_DXGI_R8G8B8A8_UNORM, 64, 64, 2, 32768, 256, 49152 },
        { AGX_DXGI_R8G8B8A8_UNORM, 64, 64, 4, 65536, 512, 81920 },
        { AGX_DXGI_R8G8B8A8_UNORM, 64, 64, 8, 131072, 1024, 147456 },
        { AGX_DXGI_R8G8B8A8_UNORM, 100, 50, 4, 131072, 1024, 147456 },
        { AGX_DXGI_R8G8B8A8_UNORM, 8, 8, 4, 1024, 128, 16384 },
        { AGX_DXGI_R16G16B16A16_FLOAT, 64, 64, 2, 65536, 256, 81920 } };
    uint32_t i;

    for (i = 0; i < sizeof c / sizeof c[0]; i++) {
        agx_gen1_rtsize rs;

        CHECK_EQ(agx_gen1_ms_size(agx_gen1_rt_format(c[i].dxgi), c[i].w, c[i].h, c[i].s, &rs), 0);
        CHECK_EQ(rs.data, c[i].data);
        CHECK_EQ(rs.tag, c[i].tag);
        CHECK_EQ(rs.alloc, c[i].seg);
    }
    {
        agx_gen1_rtsize rs;

        CHECK_EQ(agx_gen1_ms_size(agx_gen1_rt_format(AGX_DXGI_R8G8B8A8_UNORM), 64, 64, 3, &rs), -1);
        CHECK_EQ(agx_gen1_ms_size(agx_gen1_rt_format(AGX_DXGI_R8G8B8A8_UNORM), 64, 64, 1, &rs), -1);
        CHECK_EQ(agx_gen1_ms_size(NULL, 64, 64, 4, &rs), -1);
    }
}

TEST(msaa_quality_levels_follow_the_bit)
{
    const uint32_t fm[] = { AGX_DXGI_R8G8B8A8_UNORM, AGX_DXGI_B8G8R8A8_UNORM, AGX_DXGI_R8G8B8A8_UNORM_SRGB, AGX_DXGI_R16G16B16A16_FLOAT, AGX_DXGI_R16G16_FLOAT, AGX_DXGI_R8_UNORM };
    const uint32_t ms[] = { AGX_DXGI_B8G8R8A8_UNORM, AGX_DXGI_B8G8R8A8_UNORM_SRGB, AGX_DXGI_R8_UNORM, 62u, 63u, 64u };
    uint32_t i, s;

    agx_gg_set(MSAA_BASE);                 /* the bit clear: package 183 */
    for (i = 0; i < sizeof fm / sizeof fm[0]; i++) {
        CHECK_EQ(agx_d3d11_msaa_levels(fm[i], 1), 1u);
        for (s = 2; s <= 32; s *= 2)
            CHECK_EQ(agx_d3d11_msaa_levels(fm[i], s), 0u);
        CHECK_EQ(agx_d3d11_format_support(fm[i]), agx_format_support(fm[i]));
    }
    agx_gg_set(MSAA_BASE | AGX_GG_MSAA);
    for (i = 0; i < sizeof ms / sizeof ms[0]; i++) {     /* MSFIX2: families whose every MSAA-allowed member is one of our colour targets */
        CHECK_EQ(agx_d3d11_msaa_levels(ms[i], 1), 1u);
        CHECK_EQ(agx_d3d11_msaa_levels(ms[i], 2), 1u);
        CHECK_EQ(agx_d3d11_msaa_levels(ms[i], 4), 1u);
        CHECK_EQ(agx_d3d11_msaa_levels(ms[i], 8), 1u);
        CHECK_EQ(agx_d3d11_msaa_levels(ms[i], 16), 0u);
        CHECK_EQ(agx_d3d11_msaa_levels(ms[i], 32), 0u);
        CHECK_EQ(agx_d3d11_msaa_levels(ms[i], 3), 0u);
        CHECK_EQ(agx_d3d11_format_support(ms[i]), agx_format_support(ms[i]) | AGX_FSUP_MS_RENDERTARGET | AGX_FSUP_MS_LOAD);
    }
    for (i = 0; i < sizeof fm / sizeof fm[0]; i++) {     /* MSFIX2: a sibling that is not our target (R8G8B8A8_UINT / SINT, R16G16B16A16_UINT, R16G16_UINT, ...) takes MSAA from the whole family */
        if (fm[i] == AGX_DXGI_B8G8R8A8_UNORM || fm[i] == AGX_DXGI_R8_UNORM)
            continue;
        CHECK_EQ(agx_d3d11_msaa_levels(fm[i], 4), 0u);
        CHECK_EQ(agx_d3d11_format_support(fm[i]), agx_format_support(fm[i]));
    }
    CHECK_EQ(agx_d3d11_msaa_levels(90u, 4), 1u);        /* B8G8R8A8_TYPELESS: the family's levels, no MS bit of its own */
    CHECK_EQ(agx_d3d11_format_support(90u), agx_format_support(90u));
    /* not a target format: a BC texture, a vertex-only format, an unknown format -> nothing */
    CHECK_EQ(agx_d3d11_msaa_levels(AGX_DXGI_BC1_UNORM, 4), 0u);
    CHECK_EQ(agx_d3d11_msaa_levels(AGX_DXGI_R32G32B32_FLOAT, 4), 0u);
    CHECK_EQ(agx_d3d11_msaa_levels(0, 4), 0u);
    CHECK_EQ(agx_d3d11_format_support(AGX_DXGI_BC1_UNORM), agx_format_support(AGX_DXGI_BC1_UNORM));
    CHECK_EQ(agx_d3d11_format_support(AGX_DXGI_R32G32B32_FLOAT), agx_format_support(AGX_DXGI_R32G32B32_FLOAT));
    /* the wide colour formats (16 bytes per sample) are outside the captured envelope */
    CHECK_EQ(agx_d3d11_msaa_levels(AGX_DXGI_R32G32B32A32_FLOAT, 4), 0u);
    agx_gg_set(MSAA_BASE);
}

/* The rules the D3D11 runtime applies to a driver's format caps at device creation (d3d10umddi.h bit values; MSFIX.md): the MS bits are DDI bits (0x8 / 0x10, nothing else added), they sit on
 * render-target formats only, and a format has multisample quality levels at a count above 1 exactly when MULTISAMPLE_RENDERTARGET is set; the required counts 2 / 4 / 8 are then all present. */
TEST(msaa_caps_are_consistent_for_the_runtime)
{
    const uint32_t ddi_ms = 0x00000008u | 0x00000010u;   /* D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET | _MULTISAMPLE_LOAD */
    uint32_t f, s, nms = 0;
    const uint8_t *fam;
    unsigned nfam;

    CHECK_EQ(AGX_FSUP_MS_RENDERTARGET, 0x8u);
    CHECK_EQ(AGX_FSUP_MS_LOAD, 0x10u);
    for (f = 0; f < 200; f++) {
        uint32_t off, on, added;

        agx_gg_set(MSAA_BASE);
        off = agx_d3d11_format_support(f);
        CHECK_EQ(off & ddi_ms, 0u);                      /* default: no MS bit, as 184 */
        for (s = 2; s <= 32; s++)
            CHECK_EQ(agx_d3d11_msaa_levels(f, s), 0u);
        agx_gg_set(MSAA_BASE | AGX_GG_MSAA);
        on = agx_d3d11_format_support(f);
        added = on ^ off;
        CHECK_EQ(added & ~ddi_ms, 0u);                   /* the bit adds only DDI multisample bits (the API values 0x20000 / 0x40000 / 0x400000 are other DDI bits) */
        CHECK_EQ(on & off, off);
        CHECK_EQ(!!(on & AGX_FSUP_MS_RENDERTARGET), !!(on & AGX_FSUP_MS_LOAD));
        if (on & ddi_ms)
            CHECK(on & AGX_FSUP_RENDERTARGET);           /* MS_RENDERTARGET needs RENDERTARGET */
        for (s = 1; s <= 32; s++) {
            uint32_t q = agx_d3d11_msaa_levels(f, s);

            if (s == 1)
                CHECK_EQ(q, (on & (AGX_FSUP_RENDERTARGET | AGX_FSUP_SHADER_SAMPLE)) ? 1u : 0u);
            else if ((s == 2 || s == 4 || s == 8) && !(agx_msaa_cast_family(f, &fam, &nfam) && fam[0] == f))
                CHECK_EQ(q != 0, (on & AGX_FSUP_MS_RENDERTARGET) != 0);   /* levels > 0 exactly when the format says MS render target (a typeless format: the family's levels, MSFIX2) */
            else if (s == 2 || s == 4 || s == 8)
                CHECK_EQ(on & AGX_FSUP_MS_RENDERTARGET, 0u);
            else
                CHECK_EQ(q, 0u);
        }
        if (on & AGX_FSUP_MS_RENDERTARGET)
            nms++;
    }
    CHECK(nms > 0);
    agx_gg_set(MSAA_BASE);
}

/* MSFIX2: d3d11.dll's own device-creation check, re-done over our answers (CDevice::LLOCompleteLayerConstruction, 10.0.28000 arm64 0x180177a54 .. 0x180177ed4; the tables are the runtime's
 * CD3D11FormatHelper::s_FormatDetail cast sets and the 2-bit MSAA field of s_D3D11_WDDM_2_3_FormatRequirements / _Win8_ (bits 12..13 of word 1; 3 = MSAA not allowed), read from the same binary).
 * For each TYPELESS format P: levels L(P, n), n = 2 .. 31; P with MULTISAMPLE_RENDERTARGET while its detail says block / video format -> fail; then for each other member S of P's cast set: S with the bit
 * while not allowed -> fail; the allowed members disagree on the bit -> fail; S with the bit and L(S, n) != L(P, n) ("MSAA quality for parent != child"), or S without it and L(S, n) != 0 -> fail.
 * The 185 answers (MSFIX) failed it at the first family, R16G16B16A16_TYPELESS: L(9, 2) = 0, while R16G16B16A16_FLOAT had the bit and 1 level. */
static int runtime_msaa_check(int *bad_fmt)
{
    static const uint8_t cast[][8] = {      /* typeless first, 0-terminated */
        { 1, 2, 3, 4 }, { 5, 6, 7, 8 }, { 9, 10, 11, 12, 13, 14 }, { 15, 16, 17, 18 }, { 19, 20, 21, 22 }, { 23, 24, 25, 89 }, { 27, 28, 29, 30, 31, 32 }, { 33, 34, 35, 36, 37, 38 },
        { 39, 40, 41, 42, 43 }, { 44, 45, 46, 47 }, { 48, 49, 50, 51, 52 }, { 53, 54, 55, 56, 57, 58, 59 }, { 60, 61, 62, 63, 64 }, { 70, 71, 72 }, { 73, 74, 75 }, { 76, 77, 78 },
        { 79, 80, 81 }, { 82, 83, 84 }, { 90, 87, 91 }, { 92, 88, 93 }, { 94, 95, 96 }, { 97, 98, 99 },
    };
    static const uint8_t forbid[] = { 21, 22, 46, 47, 89, 71, 72, 74, 75, 77, 78, 80, 81, 83, 84, 95, 96, 98, 99 };   /* MSAA field 3 among the non-typeless members */

    for (unsigned i = 0; i < sizeof cast / sizeof cast[0]; i++) {
        uint32_t p = cast[i][0], lp[32];
        int seen = 0, agree = 0;

        if ((agx_d3d11_format_support(p) & 0x8u) && p >= 70)    /* BC typeless: "Driver claimed MSAA support when it shouldn't" */
            return *bad_fmt = (int)p, -1;
        for (uint32_t n = 2; n < 32; n++)
            lp[n] = agx_d3d11_msaa_levels(p, n);
        for (unsigned k = 1; k < 8 && cast[i][k]; k++) {
            uint32_t sfmt = cast[i][k];
            int ms = (agx_d3d11_format_support(sfmt) & 0x8u) != 0, no = memchr(forbid, (int)sfmt, sizeof forbid) != NULL;

            if (ms && no)
                return *bad_fmt = (int)sfmt, -2;
            if (!no) {
                if (seen && agree != ms)
                    return *bad_fmt = (int)sfmt, -3;
                seen = 1;
                agree = ms;
            }
            for (uint32_t n = 2; n < 32; n++)
                if (agx_d3d11_msaa_levels(sfmt, n) != (ms ? lp[n] : 0u))
                    return *bad_fmt = (int)sfmt, ms ? -4 : -5;
        }
    }
    return 0;
}

TEST(msaa_caps_pass_the_runtime_cast_set_check)
{
    int bad = 0, nfam = 0;
    uint32_t f;

    agx_gg_set(MSAA_BASE);
    CHECK_EQ(runtime_msaa_check(&bad), 0);
    agx_gg_set(MSAA_BASE | AGX_GG_MSAA);
    CHECK_EQ(runtime_msaa_check(&bad), 0);
    if (bad)
        fprintf(stderr, "runtime cast-set check fails at DXGI %d\n", bad);
    for (f = 1; f < 100; f++)                      /* the bit still turns MSAA on somewhere (B8G8R8A8, R8, R32G32 families) */
        nfam += (agx_d3d11_format_support(f) & AGX_FSUP_MS_RENDERTARGET) != 0;
    CHECK(nfam >= 6);
    CHECK_EQ(agx_d3d11_msaa_levels(AGX_DXGI_R8G8B8A8_UNORM, 4), 0u);   /* R8G8B8A8_UINT / SINT are not our targets: the whole family stays single-sample */
    agx_gg_set(MSAA_BASE);
}

/* INTRT: with the integer targets (AGX_GG_INTRT) every MSAA-allowed member of the RGBA8 / RGBA16 / RG16 / RG8 / RGB10A2 families is a colour target of at most 8 bytes, so those families claim MSAA
 * under MSFIX2's rule, and the runtime's cast-set check still passes.  The depth families (R32 with D32_FLOAT, R16 with D16_UNORM, R24G8) and the 16-byte RGBA32 family stay single-sample */
TEST(intrt_families_claim_msaa_and_pass_the_runtime_check)
{
    static const uint8_t fam[][7] = { { 27, 28, 29, 30, 31, 32 }, { 9, 10, 11, 12, 13, 14 }, { 33, 34, 35, 36, 37, 38 }, { 48, 49, 50, 51, 52 }, { 23, 24, 25 } };
    static const uint8_t off[] = { 39, 41, 42, 53, 54, 57, 1, 2, 3 };
    int bad = 0;

    agx_gg_set(MSAA_BASE | AGX_GG_INTRT);                 /* MSAA clear: no MS bit, levels 0 (MSFIX2's default answer) */
    CHECK_EQ(runtime_msaa_check(&bad), 0);
    for (unsigned i = 0; i < sizeof fam / sizeof fam[0]; i++)
        for (unsigned k = 0; k < 7 && fam[i][k]; k++)
            CHECK_EQ(agx_d3d11_msaa_levels(fam[i][k], 4), 0u);
    agx_gg_set(MSAA_BASE | AGX_GG_MSAA | AGX_GG_INTRT);
    CHECK_EQ(runtime_msaa_check(&bad), 0);
    if (bad)
        fprintf(stderr, "runtime cast-set check fails at DXGI %d\n", bad);
    for (unsigned i = 0; i < sizeof fam / sizeof fam[0]; i++)
        for (unsigned k = 0; k < 7 && fam[i][k]; k++) {
            const uint32_t f = fam[i][k];

            CHECK_EQ(agx_d3d11_msaa_levels(f, 2), 1u);
            CHECK_EQ(agx_d3d11_msaa_levels(f, 4), 1u);
            CHECK_EQ(agx_d3d11_msaa_levels(f, 8), 1u);
            CHECK_EQ(agx_d3d11_msaa_levels(f, 16), 0u);
            CHECK_EQ(agx_d3d11_format_support(f) & AGX_FSUP_MS_RENDERTARGET, k == 0 ? 0u : AGX_FSUP_MS_RENDERTARGET);   /* the typeless format: levels, no bit */
        }
    for (unsigned i = 0; i < sizeof off; i++)
        CHECK_EQ(agx_d3d11_msaa_levels(off[i], 4), 0u);
    agx_gg_set(MSAA_BASE | AGX_GG_MSAA);                  /* INTRT clear: MSFIX2's answers (RGBA8 single-sample) */
    CHECK_EQ(agx_d3d11_msaa_levels(AGX_DXGI_R8G8B8A8_UNORM, 4), 0u);
    agx_gg_set(MSAA_BASE);
}

/* MSDEPTH: D32_FLOAT is a member of the R32 cast family {39 R32_TYPELESS, 40 D32_FLOAT, 41 R32_FLOAT, 42 R32_UINT, 43 R32_SINT} (MSFIX2's all-or-nothing rule: d3d11.dll's cast-set check).  R32_FLOAT,
 * R32_UINT and R32_SINT are real 4-byte colour targets (INTRT in the default), so D32_FLOAT was the only member keeping the whole family at 0 levels: with MSAA + MSDEPTH the family answers 1 level at
 * 2 / 4 / 8 (decision: R32 4x colour targets are claimed with it, as the RGBA8 / RG16 families are by INTRT; the typeless format takes the family's answer), without the bit 0 as before.  Every other
 * format is unchanged by the bit (levels at 2 / 4 and the support word, all 256 formats) */
TEST(msdepth_r32_family_levels_and_every_other_family_unchanged)
{
    uint32_t f, s, k;
    uint32_t off[2][256][3];                 /* [bit][format][samples 2 / 4 / 8] levels and support */

    for (k = 0; k < 2; k++) {
        agx_gg_set(MSAA_BASE | AGX_GG_MSAA | AGX_GG_INTRT | (k ? AGX_GG_MSDEPTH : 0));
        for (f = 0; f < 256; f++) {
            off[k][f][0] = agx_d3d11_msaa_levels(f, 2);
            off[k][f][1] = agx_d3d11_msaa_levels(f, 4);
            off[k][f][2] = agx_d3d11_format_support(f);
        }
    }
    for (f = 0; f < 256; f++) {
        if (f >= 39 && f <= 43)
            continue;
        for (s = 0; s < 3; s++)
            CHECK_EQ(off[1][f][s], off[0][f][s]);
    }
    for (f = 40; f <= 43; f++) {             /* one answer over the whole family, at every count */
        CHECK_EQ(off[0][f][1], off[0][39][1]);
        CHECK_EQ(off[1][f][1], off[1][39][1]);
        CHECK_EQ(off[1][f][0], off[1][39][0]);
    }
    for (f = 39; f <= 43; f++) {
        CHECK_EQ(off[0][f][0], 0u);
        CHECK_EQ(off[0][f][1], 0u);
        CHECK_EQ(off[1][f][0], 1u);
        CHECK_EQ(off[1][f][1], 1u);
    }
    CHECK_EQ(off[0][40][2] & AGX_FSUP_MS_RENDERTARGET, 0u);
    CHECK_EQ(off[1][40][2] & (AGX_FSUP_MS_RENDERTARGET | AGX_FSUP_MS_LOAD), (uint32_t)(AGX_FSUP_MS_RENDERTARGET | AGX_FSUP_MS_LOAD));
    CHECK_EQ(off[1][39][2] & AGX_FSUP_MS_RENDERTARGET, 0u);                      /* the typeless format: levels, no bit */
    { int bad = 0; CHECK_EQ(runtime_msaa_check(&bad), 0); }                                         /* d3d11.dll's cast-set rule still holds with MSAA + MSDEPTH */
    CHECK_EQ(agx_d3d11_msaa_levels(40, 8), 1u);
    CHECK_EQ(agx_d3d11_msaa_levels(40, 16), 0u);
    agx_gg_set(MSAA_BASE | AGX_GG_MSAA | AGX_GG_INTRT | AGX_GG_MSDEPTH);
    CHECK_EQ(agx_d3d11_msaa_levels(AGX_DXGI_D32_FLOAT, 1), 1u);                  /* the single-sample answer is the old rule */
    agx_gg_set(MSAA_BASE);
    for (f = 39; f <= 43; f++)
        CHECK_EQ(agx_d3d11_msaa_levels(f, 4), 0u);                               /* MSAA clear: nothing, with or without MSDEPTH */
    agx_gg_set(MSAA_BASE | AGX_GG_MSDEPTH);
    for (f = 39; f <= 43; f++)
        CHECK_EQ(agx_d3d11_msaa_levels(f, 4), 0u);
    agx_gg_set(MSAA_BASE);
}
