// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GG2C1 C.2: agx_texdesc_read / agx_texdesc_write against the 44 captured states of gpudb #1327 (data/texdesc_golden.h, generated from tests/agx3asm/test_texfmt.py of the agxgen tree),
 * plus the types, fields and refusals the captures do not cover (checked against the field table of agx3_desc.xml and the tpuState static analysis, GG2C1.md). */
#include <stdio.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_texdesc.h"
#include "data/texdesc_golden.h"
#include "agxumd_gg.h"

static uint32_t word(const uint8_t *b, unsigned i) { return (uint32_t)b[4 * i] | (uint32_t)b[4 * i + 1] << 8 | (uint32_t)b[4 * i + 2] << 16 | (uint32_t)b[4 * i + 3] << 24; }

static int hex(const char *h, uint8_t *o)
{
    for (int i = 0; i < 32; i++) {
        unsigned v;

        if (sscanf(h + 2 * i, "%2x", &v) != 1)
            return -1;
        o[i] = (uint8_t)v;
    }
    return 0;
}

static void make_layout(agx_layout *L, uint32_t dim, uint32_t w, uint32_t h, uint32_t depth, uint32_t mips, const agx_fmt *f)
{
    agx_layout_in in;

    memset(&in, 0, sizeof in);
    in.dim = dim; in.w = w; in.h = h; in.depth = depth; in.mips = mips; in.samples = 1; in.fmt = f; in.tiling = AGX_TILING_GPU;
    CHECK_EQ(agx_layout_make(&in, L), 0);
}

static agx_texview view_of(const agx_fmt *f, uint32_t dim, int array, uint32_t w, uint32_t h, uint32_t d, uint32_t levels, uint32_t layers)
{
    agx_texview v;

    memset(&v, 0, sizeof v);
    v.fmt = f; v.dim = dim; v.array = array; v.samples = 1; v.res_w = w; v.res_h = h; v.res_d = d; v.levels = levels; v.layers = layers; v.srgb = -1;
    return v;
}

TEST(captured_states_are_reproduced_byte_for_byte)
{
    unsigned n = sizeof texdesc_golden / sizeof texdesc_golden[0];

    CHECK_EQ(n, 44);
    for (unsigned i = 0; i < n; i++) {
        const typeof(texdesc_golden[0]) *g = &texdesc_golden[i];
        const agx_fmt *f = agx_fmt_get(g->dxgi);
        uint8_t want[32], got[32];
        agx_layout L;
        agx_texview v;
        uint32_t dim = g->type == AGX_TEX_3D ? AGX_D11_DIM_TEX3D : AGX_D11_DIM_TEX2D;
        int rc;

        CHECK(f != NULL);
        CHECK_EQ(hex(g->hex, want), 0);
        make_layout(&L, dim, g->w, g->h, g->type == AGX_TEX_2D_ARRAY || g->type == AGX_TEX_3D ? g->depth : 1, g->levels, f);
        v = view_of(f, dim, g->type == AGX_TEX_2D_ARRAY, g->w, g->h, g->depth, g->levels, g->type == AGX_TEX_2D_ARRAY ? g->depth : 1);
        memset(got, 0xcc, sizeof got);
        rc = g->write ? agx_texdesc_write_tag(&L, g->base, g->compressed ? g->tag : 0, &v, 0, 0, got) : agx_texdesc_read(&L, g->base, g->compressed ? g->tag : 0, &v, got);
        CHECK_EQ(rc, 0);
        if (memcmp(got, want, 32)) {
            fprintf(stderr, "MISMATCH %s state %d (%s)\n  got  ", g->scene, g->idx, g->write ? "write" : "read");
            for (int k = 0; k < 32; k++)
                fprintf(stderr, "%02x", got[k]);
            fprintf(stderr, "\n  want %s\n", g->hex);
        }
        CHECK_MEM(got, want, 32);
    }
}

TEST(layer_offset_goes_into_the_base_and_depth_counts_the_view)
{
    agx_layout L;
    const agx_fmt *f = agx_fmt_get(28);
    agx_texview v = view_of(f, AGX_D11_DIM_TEX2D, 1, 16, 16, 1, 1, 3);
    uint8_t a[32], b[32];

    make_layout(&L, AGX_D11_DIM_TEX2D, 16, 16, 8, 1, f);
    v.first_layer = 0;
    CHECK_EQ(agx_texdesc_read(&L, 0x10000000ull, 0, &v, a), 0);
    v.first_layer = 2;
    CHECK_EQ(agx_texdesc_read(&L, 0x10000000ull, 0, &v, b), 0);
    CHECK_EQ(word(a, 3) >> 14 & 0x3fff, 2);                                   /* depth_m1 = layers - 1 */
    CHECK_EQ(word(b, 3) >> 14 & 0x3fff, 2);
    CHECK_EQ(((uint64_t)(word(b, 3) & 0xfff) << 32 | word(b, 2)) << 4, 0x10000000ull + 2 * L.layer_stride);
    CHECK_EQ(word(a, 0), word(b, 0));
    v.first_layer = 6;                                                        /* 6 + 3 > 8 layers */
    CHECK_EQ(agx_texdesc_read(&L, 0x10000000ull, 0, &v, a), -1);
}

TEST(first_level_and_last_level_fields)
{
    agx_layout L;
    const agx_fmt *f = agx_fmt_get(28);
    agx_texview v = view_of(f, AGX_D11_DIM_TEX2D, 0, 64, 64, 1, 3, 1);
    uint8_t a[32];

    make_layout(&L, AGX_D11_DIM_TEX2D, 64, 64, 1, 7, f);
    v.first_level = 2;
    CHECK_EQ(agx_texdesc_read(&L, 0x10000000ull, 0, &v, a), 0);
    CHECK_EQ(word(a, 5) >> 12 & 15, 2);                                       /* unk_014_b12 = first level */
    CHECK_EQ(word(a, 5) >> 16 & 0xff, 4);                                     /* levels_m1 = last level (2 + 3 - 1) */
    CHECK_EQ(word(a, 1) >> 28 & 1, 1);                                        /* multi_level */
    CHECK_EQ(word(a, 3) >> 31, 1);
    CHECK_EQ(((word(a, 0) >> 28) | (word(a, 1) & 0x7ff) << 4) + 1, 64);       /* sizes stay those of level 0 of the resource */
    v.levels = 1;
    v.first_level = 0;
    CHECK_EQ(agx_texdesc_read(&L, 0x10000000ull, 0, &v, a), 0);               /* a single level 0: no level words at all */
    CHECK_EQ(word(a, 5), 0);
    CHECK_EQ(word(a, 1) >> 28 & 1, 0);
    v.levels = 7;
    v.first_level = 1;
    CHECK_EQ(agx_texdesc_read(&L, 0x10000000ull, 0, &v, a), -1);              /* beyond the layout */
}

/* TEXOPS: the pixel-shader size queries (agx3c lower_texops_instr, AGX3C_GG_TEXOPS) read these fields of the state; the same arithmetic here on states the UMD writes must give D3D's GetDimensions
 * results (Wine test_resinfo_instruction / test_sampleinfo_instruction rows, plus a view with a first level).  dim: 1 = 1-D, 2 = 2-D, 3 = 3-D, 4 = cube. */
static void texops_query(const uint8_t *a, uint32_t lod, unsigned dim, int arr, uint32_t out[4])
{
    uint32_t w0 = word(a, 0), w1 = word(a, 1), w3 = word(a, 3), w5 = word(a, 5), n = 0;
    uint32_t first = (w1 & 1u << 28) ? (w5 >> 12 & 15) : 0, l = first + lod, depth = (w3 >> 14 & 0x3fff) + 1, sz;

    sz = (((w0 >> 28) | (w1 & 0x7ff) << 4) + 1) >> (l & 31); out[n++] = sz ? sz : 1;
    if (dim != 1) { sz = ((w1 >> 11 & 0x7fff) + 1) >> (l & 31); out[n++] = sz ? sz : 1; }
    if (dim == 3) { sz = depth >> (l & 31); out[n++] = sz ? sz : 1; }
    if (arr) out[n++] = depth;                                 /* PKG205: CUBEARR (SAMPLING2 / 3) is in the default, a cube array counts cubes - 1 in the depth field: no division by 6 */
    while (n < 3) out[n++] = 1;
    out[3] = (w5 >> 16 & 15) + 1 - (w5 >> 12 & 15);            /* levels of the view */
}

TEST(texops_size_queries_read_the_view_fields)
{
    static const struct { uint32_t dim; int array; uint32_t w, h, d, mips, first, levels, layers, lod, want[4]; } t[] = {
        { AGX_D11_DIM_TEX2D, 0, 64, 64, 1, 1, 0, 1, 1, 0, { 64, 64, 1, 1 } },
        { AGX_D11_DIM_TEX2D, 0, 32, 16, 1, 3, 0, 3, 1, 1, { 16, 8, 1, 3 } },
        { AGX_D11_DIM_TEX2D, 0, 32, 16, 1, 3, 0, 3, 1, 2, { 8, 4, 1, 3 } },
        { AGX_D11_DIM_TEX2D, 1, 32, 16, 1, 3, 0, 3, 9, 0, { 32, 16, 9, 3 } },
        { AGX_D11_DIM_TEX2D, 1, 32, 16, 1, 3, 0, 3, 3, 2, { 8, 4, 3, 3 } },
        { AGX_D11_DIM_TEX3D, 0, 64, 64, 4, 2, 0, 2, 1, 1, { 32, 32, 2, 2 } },
        { AGX_D11_DIM_TEX3D, 0, 8, 8, 8, 4, 0, 4, 1, 3, { 1, 1, 1, 4 } },
        { AGX_D11_DIM_CUBE, 0, 32, 32, 1, 3, 0, 3, 6, 1, { 16, 16, 1, 3 } },
        { AGX_D11_DIM_CUBE, 1, 32, 32, 1, 3, 0, 3, 12, 0, { 32, 32, 2, 3 } },
        { AGX_D11_DIM_TEX1D, 0, 64, 1, 1, 7, 0, 7, 1, 2, { 16, 1, 1, 7 } },
        { AGX_D11_DIM_TEX2D, 0, 64, 32, 1, 7, 2, 3, 1, 1, { 8, 4, 1, 3 } },   /* MostDetailedMip 2, MipLevels 3: sizes of level 2 + lod */
        { AGX_D11_DIM_TEX2D, 0, 64, 32, 1, 7, 1, 6, 1, 9, { 1, 1, 1, 6 } },   /* lod past the chain: Apple's max(1, x >> l) */
    };
    const agx_fmt *f = agx_fmt_get(28);

    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
        agx_layout L;
        agx_texview v = view_of(f, t[i].dim, t[i].array, t[i].w, t[i].h, t[i].d, t[i].levels, t[i].layers);
        uint8_t a[32];
        uint32_t got[4];

        v.first_level = t[i].first;
        make_layout(&L, t[i].dim == AGX_D11_DIM_TEX3D ? AGX_D11_DIM_TEX3D : t[i].dim == AGX_D11_DIM_TEX1D ? AGX_D11_DIM_TEX1D : AGX_D11_DIM_TEX2D, t[i].w, t[i].h,
                    t[i].dim == AGX_D11_DIM_TEX3D ? t[i].d : t[i].layers, t[i].mips, f);
        CHECK_EQ(agx_texdesc_read(&L, 0x4000ull, 0, &v, a), 0);
        texops_query(a, t[i].lod, t[i].dim == AGX_D11_DIM_TEX1D ? 1 : t[i].dim == AGX_D11_DIM_TEX3D ? 3 : t[i].dim == AGX_D11_DIM_CUBE ? 4 : 2, t[i].array, got);
        for (unsigned k = 0; k < 4; k++)
            CHECK_EQ(got[k], t[i].want[k]);
    }
}

TEST(texops_sample_count_reads_type_and_sample_code)
{
    static const struct { int array; uint32_t samples, want; } t[] = { { 0, 1, 1 }, { 0, 2, 2 }, { 0, 4, 4 }, { 0, 8, 8 }, { 1, 4, 4 }, { 1, 1, 1 } };
    const agx_fmt *f = agx_fmt_get(28);

    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
        agx_layout L;
        agx_texview v = view_of(f, AGX_D11_DIM_TEX2D, t[i].array, 16, 16, 1, 1, t[i].array ? 2 : 1);
        uint8_t a[32];
        uint32_t type;

        v.samples = t[i].samples;
        make_layout(&L, AGX_D11_DIM_TEX2D, 16, 16, t[i].array ? 2 : 1, 1, f);
        CHECK_EQ(agx_texdesc_read(&L, 0x4000ull, 0, &v, a), 0);
        type = word(a, 0) & 0x3f;                                  /* agx3c: samples = type 0x24 / 0x28 ? 2 << sample_code : 1 */
        CHECK_EQ(type == 0x24 || type == 0x28 ? 2u << (word(a, 1) >> 26 & 3) : 1u, t[i].want);
    }
}

TEST(types_of_every_view_shape)
{
    static const struct { uint32_t dim; int array; uint32_t samples, type; } t[] = {
        { AGX_D11_DIM_TEX1D, 0, 1, 0x20 }, { AGX_D11_DIM_TEX1D, 1, 1, 0x21 }, { AGX_D11_DIM_TEX2D, 0, 1, 0x22 }, { AGX_D11_DIM_TEX2D, 1, 1, 0x23 },
        { AGX_D11_DIM_TEX2D, 0, 4, 0x24 }, { AGX_D11_DIM_TEX3D, 0, 1, 0x25 }, { AGX_D11_DIM_CUBE, 0, 1, 0x26 }, { AGX_D11_DIM_CUBE, 1, 1, 0x27 }, { AGX_D11_DIM_TEX2D, 1, 4, 0x28 },
    };
    const agx_fmt *f = agx_fmt_get(28);

    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
        agx_layout L;
        agx_texview v = view_of(f, t[i].dim, t[i].array, 8, 8, 4, 1, t[i].dim == AGX_D11_DIM_CUBE ? (t[i].array ? 12 : 6) : 2);
        uint8_t a[32];

        v.samples = t[i].samples;
        agx_gg_set(AGX_GG_DEFAULT);                                             /* PKG204 ZVALCUBE + PKG205 CUBEARR: a cube / cube array counts cubes - 1 */
        make_layout(&L, t[i].dim == AGX_D11_DIM_TEX3D ? AGX_D11_DIM_TEX3D : AGX_D11_DIM_TEX2D, 8, 8, t[i].dim == AGX_D11_DIM_TEX3D ? 4 : 12, 1, f);
        CHECK_EQ(agx_texdesc_read(&L, 0x4000ull, 0, &v, a), 0);
        CHECK_EQ(word(a, 0) & 0x3f, t[i].type);
        CHECK_EQ(word(a, 1) >> 26 & 3, t[i].samples == 4 ? 1 : 0);              /* sample_code */
        if (t[i].dim == AGX_D11_DIM_CUBE)
            CHECK_EQ(word(a, 3) >> 14 & 0x3fff, t[i].array ? 1u : 0u);            /* cubes - 1 (12 layers = 2 cube arrays: 1; 6 layers = one cube: 0) */
        if (t[i].dim == AGX_D11_DIM_TEX3D)
            CHECK_EQ(word(a, 3) >> 14 & 0x3fff, 3);                              /* depth of level 0 - 1 */
        if (t[i].dim != AGX_D11_DIM_CUBE && !t[i].array && t[i].dim != AGX_D11_DIM_TEX3D)
            CHECK_EQ(word(a, 3) >> 14 & 0x3fff, 0);
    }
    agx_gg_set(AGX_GG_DEFAULT);
}

TEST(srgb_swizzle_and_format_code_follow_the_view)
{
    agx_layout L;
    agx_texview v = view_of(agx_fmt_get(29), AGX_D11_DIM_TEX2D, 0, 16, 16, 1, 1, 1);
    uint8_t a[32];
    const uint64_t gg_was = agx_gg_bits();

    agx_gg_set(AGX_GG_DEFAULT);

    make_layout(&L, AGX_D11_DIM_TEX2D, 16, 16, 1, 1, agx_fmt_get(28));        /* a typeless resource seen through an sRGB view */
    CHECK_EQ(agx_texdesc_read(&L, 0x4000ull, 0, &v, a), 0);
    CHECK_EQ(word(a, 3) >> 12 & 1, 1);   /* SRGBRD (retired): the sampled sRGB read state is w3 bit 12 */
    CHECK_EQ(word(a, 0) >> 6 & 3, 0);                                          /* code 0x00a shared with the UNORM view */
    CHECK_EQ(word(a, 0) >> 8 & 0xff, 0x0a);
    v.fmt = agx_fmt_get(28);
    CHECK_EQ(agx_texdesc_read(&L, 0x4000ull, 0, &v, a), 0);
    CHECK_EQ(word(a, 3) >> 12 & 1, 0);
    v.srgb = 1;                                                                /* explicit override */
    CHECK_EQ(agx_texdesc_read(&L, 0x4000ull, 0, &v, a), 0);
    CHECK_EQ(word(a, 3) >> 12 & 1, 1);   /* SRGBRD (retired): the sampled sRGB read state is w3 bit 12 */
    v.srgb = -1;
    v.swz_set = 1;                                                             /* BGRA through an RGBA8 view */
    v.swz[0] = AGX_SWZ_B; v.swz[1] = AGX_SWZ_G; v.swz[2] = AGX_SWZ_R; v.swz[3] = AGX_SWZ_ONE;
    CHECK_EQ(agx_texdesc_read(&L, 0x4000ull, 0, &v, a), 0);
    CHECK_EQ(word(a, 0) >> 16 & 0xfff, 0x2 | 1 << 3 | 0 << 6 | 4 << 9);
    CHECK_EQ(agx_texdesc_write(&L, 0x4000ull, &v, 0, 0, a), 0);
    CHECK_EQ(word(a, 0) >> 16 & 0xff, 2 | 1 << 2 | 0 << 4 | 3 << 6);          /* ONE -> its own index for 4 components */
    agx_gg_set(gg_was);
}

TEST(write_state_of_a_level_and_a_layer)
{
    agx_layout L;
    const agx_fmt *f = agx_fmt_get(28);
    agx_texview v = view_of(f, AGX_D11_DIM_TEX2D, 1, 32, 32, 1, 4, 2);
    uint8_t a[32];

    make_layout(&L, AGX_D11_DIM_TEX2D, 32, 32, 4, 4, f);
    CHECK_EQ(agx_texdesc_write(&L, 0x100000ull, &v, 2, 1, a), 0);
    CHECK_EQ(((uint64_t)(word(a, 3) & 0xfff) << 32 | word(a, 2)) << 4, 0x100000ull + L.level_off[2] + L.layer_stride);
    CHECK_EQ(((word(a, 0) >> 24) | (word(a, 1) & 0x7f) << 8) + 1, 8);          /* level 2 of 32 */
    CHECK_EQ((word(a, 1) >> 7 & 0x7fff) + 1, 8);
    CHECK_EQ(word(a, 1) >> 28 & 1, 0);                                         /* no level fields for a single level */
    CHECK_EQ(word(a, 3) >> 12 & 0x3fff, 1);                                    /* depth_m1 of the write form at bit 12 */
    CHECK_EQ(agx_texdesc_write(&L, 0x100000ull, &v, 0, 3, a), -1);             /* 3 + 2 layers > 4 */
    CHECK_EQ(agx_texdesc_write(&L, 0x100000ull, &v, 4, 0, a), -1);             /* level outside the view */
}

TEST(refusals)
{
    agx_layout L;
    const agx_fmt *f = agx_fmt_get(28);
    agx_texview v = view_of(f, AGX_D11_DIM_TEX2D, 0, 16, 16, 1, 1, 1);
    uint8_t a[32];

    make_layout(&L, AGX_D11_DIM_TEX2D, 16, 16, 1, 1, f);
    CHECK_EQ(agx_texdesc_read(&L, 0x4008ull, 0, &v, a), -1);                   /* not 16-byte aligned */
    CHECK_EQ(agx_texdesc_read(&L, 1ull << 48, 0, &v, a), -1);
    v.fmt = agx_fmt_get(27);                                                    /* typeless */
    CHECK_EQ(agx_texdesc_read(&L, 0x4000ull, 0, &v, a), -1);
    v.fmt = NULL;
    CHECK_EQ(agx_texdesc_read(&L, 0x4000ull, 0, &v, a), -1);
    v = view_of(f, AGX_D11_DIM_BUFFER, 0, 16, 16, 1, 1, 1);
    CHECK_EQ(agx_texdesc_read(&L, 0x4000ull, 0, &v, a), -1);
    v = view_of(f, AGX_D11_DIM_TEX2D, 0, 40000, 16, 1, 1, 1);
    CHECK_EQ(agx_texdesc_read(&L, 0x4000ull, 0, &v, a), -1);
}

/* TEXCOUNT (TEXCOUNT-DECODE 2a): typed-buffer state words of g8_frag_bufsize / g8_frag_buf50; w3 bits 14.. = (N-1)>>2 */
static uint32_t tc_rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
TEST(texcount_typed_buffer_state_w3_follows_the_count)
{
    static const struct { uint32_t dxgi, texels; uint64_t va; uint32_t w[4]; } c[] = {
        { 41u, 37u,  0x1000001cd00ull, { 0x49688842u, 0x00000002u, 0x00001cd0u, 0x00024010u } },
        { 41u, 100u, 0x1000001ce00ull, { 0x39688842u, 0x00000006u, 0x00001ce0u, 0x00060010u } },
        { 41u, 200u, 0x1000001d000ull, { 0x79688842u, 0x0000000cu, 0x00001d00u, 0x000c4010u } },
        { 28u, 4u,   0x1000001cd00ull, { 0x36880a02u, 0x00000000u, 0x00001cd0u, 0x00000010u } },
    };
    uint8_t s[32];
    unsigned i, k;

    for (i = 0; i < sizeof c / sizeof c[0]; i++) {
        CHECK_EQ(agx_texdesc_buffer_read(c[i].dxgi, c[i].va, c[i].texels, s), 0);
        for (k = 0; k < 4; k++)
            CHECK_EQ(tc_rd32(s + 4 * k), c[i].w[k]);
    }
}
