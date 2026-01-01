// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GG3V (GG3SPEC R.1): the render-target view encoder against the five r3_rt_* / r2_clrdraw captures of GG3SPEC 1.3 (raw D1 words, cap/scenes3), and the geometry rules of agx_rtview_make. */
#include <stdio.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_gen1.h"
#include "agxumd_texdesc.h"

#define ALLOC 0x100000000ull       /* the relocated allocation base: the captures' RT0 */

typedef struct cap {
    const char *name;
    uint32_t dim, layers, mips, level, slice;
    uint32_t w0, w1;               /* words 0 and 1 of the write state */
    uint64_t base, tag;            /* offsets from RT0 */
    uint32_t depth_m1, unk_b26, level_f, levels_m1;   /* word 3 bits 12..25 / 26..28, word 5 bits 12..15 / 16..23 */
} cap;

static const cap caps[5] = {
    { "r2_clrdraw_C_S", AGX_D11_DIM_TEX2D, 1, 1, 0, 0, 0x3fe40a22, 0x20001f80, 0x0,    0x4000,  0, 0, 0, 0 },
    { "r3_rt_mip1",     AGX_D11_DIM_TEX2D, 1, 4, 1, 0, 0x3fe40a22, 0x30001f80, 0x0,    0x5680,  0, 0, 1, 3 },
    { "r3_rt_slice1",   AGX_D11_DIM_TEX2D, 4, 1, 0, 1, 0x3fe40a22, 0x20001f80, 0x4000, 0x10080, 0, 4, 0, 0 },
    { "r3_rt_3d2",      AGX_D11_DIM_TEX3D, 4, 1, 0, 2, 0x3fe40a25, 0x20001f80, 0x8000, 0x10100, 1, 4, 0, 0 },
    { "r3_rt_cube3",    AGX_D11_DIM_CUBE,  6, 1, 0, 3, 0x3fe40a22, 0x20001f80, 0xc000, 0x18180, 0, 4, 0, 0 },
};

/* GGRETIRE3: RTV3DTYPE2D is unconditional: a 3-D plane keeps the 2-D state type (low byte 0x22), Apple's captures have Tex3D (0x25) */
static uint32_t t2d(uint32_t w0) { return (w0 & 0xffu) == 0x25u ? (w0 & ~0xffu) | 0x22u : w0; }

static uint64_t addr(const uint32_t *w, int lo, int hi_w) { return ((uint64_t)(w[hi_w] & 0xfffu) << 32 | w[lo]) << 4; }

TEST(rtview_write_state_words_equal_the_five_captures)
{
    agx_gg_set(AGX_GG_DEFAULT);                                    /* RTV3DTYPE2D is retired (GGRETIRE3): a 3-D plane keeps the 2-D state type, the captures have Tex3D (type byte compared below) */
    for (unsigned i = 0; i < 5; i++) {
        const cap *c = &caps[i];
        agx_rtview v;
        uint32_t wr[8], rd[8];

        CHECK_EQ(agx_rtview_make(c->dim, 64, 64, c->layers, c->mips, agx_fmt_get(28), c->level, c->slice, &v), 0);
        CHECK_EQ(agx_gen1_rtview_states(28, &v, ALLOC, wr, rd), 0);
        if (wr[0] != t2d(c->w0) || wr[1] != c->w1)
            printf("      %s: w0 %08x w1 %08x (want %08x %08x)\n", c->name, wr[0], wr[1], t2d(c->w0), c->w1);
        CHECK_EQ(wr[0], t2d(c->w0));
        CHECK_EQ(wr[1], c->w1);
        CHECK_EQ(addr(wr, 2, 3), ALLOC + c->base);
        CHECK_EQ(addr(wr, 4, 5), ALLOC + c->tag);
        CHECK_EQ(wr[3] >> 12 & 0x3fff, c->depth_m1);
        CHECK_EQ(wr[3] >> 26 & 7, c->unk_b26);
        CHECK_EQ(wr[5] >> 12 & 0xf, c->level_f);
        CHECK_EQ(wr[5] >> 16 & 0xff, c->levels_m1);
        CHECK_EQ(wr[3] >> 31, 1);                                              /* compressed_w3 stays */
        CHECK_EQ(v.w, 64u >> c->level);                                         /* the pass extent is the level's */
    }    agx_gg_set(AGX_GG_DEFAULT);
}

TEST(rtview_geometry_follows_the_captured_layouts)
{
    agx_rtview v;

    CHECK_EQ(agx_rtview_make(AGX_D11_DIM_TEX2D, 64, 64, 1, 4, agx_fmt_get(28), 1, 0, &v), 0);
    CHECK_EQ(v.level_off, 0x4000u);                                             /* the trailer entry of r3_rt_mip1: RT0 + 0x4000 */
    CHECK_EQ(v.level_bytes / 128, 0x20u);                                       /* size_128b 0x20 */
    CHECK_EQ(v.data_total, 0x5680u);                                            /* the whole chain to 1 x 1, tag plane behind it */
    CHECK_EQ(v.alloc_bytes, 0x8000u);
    CHECK_EQ(v.w, 32u);
    CHECK_EQ(agx_rtview_make(AGX_D11_DIM_TEX2D, 64, 64, 4, 1, agx_fmt_get(28), 0, 3, &v), 0);   /* 4 slices: data 0x4000 each, tag base 0x10000, 0x80 per slice */
    CHECK_EQ(v.base_off, 0xc000u);
    CHECK_EQ(v.tag_off, 0x10000u + 3 * 0x80);
    CHECK_EQ(v.alloc_bytes, 0x14000u);                                          /* 0x10000 data + 4 x 0x80 tags, rounded up to 16 KiB */
    /* a level 2 view of a 3-level array of 3 slices: slice 1 of level 2 = base of slice 1, level fields 2 / levels_m1 2 */
    CHECK_EQ(agx_rtview_make(AGX_D11_DIM_TEX2D, 64, 64, 3, 3, agx_fmt_get(28), 2, 1, &v), 0);
    CHECK_EQ(v.w, 16u);
    CHECK_EQ(v.base_off, v.data_total / 3);
    {
        agx_rtview_wstate ws;

        agx_rtview_wfields(&v, &ws);
        CHECK_EQ(ws.level, 2u);
        CHECK_EQ(ws.levels_m1, 2u);
        CHECK_EQ(ws.multi_level, 1u);
        CHECK_EQ(ws.slice_view, 4u);
        CHECK_EQ(ws.width_m1, 63u);                                              /* level 0 size in the write state */
    }
    /* refusals: a level past the application's chain, a slice past the array, 1-D and MS shapes, a 3-D slice past the level's depth */
    CHECK_EQ(agx_rtview_make(AGX_D11_DIM_TEX2D, 64, 64, 1, 3, agx_fmt_get(28), 3, 0, &v), -1);
    CHECK_EQ(agx_rtview_make(AGX_D11_DIM_TEX2D, 64, 64, 4, 1, agx_fmt_get(28), 0, 4, &v), -1);
    CHECK_EQ(agx_rtview_make(AGX_D11_DIM_TEX1D, 64, 1, 1, 1, agx_fmt_get(28), 0, 0, &v), -1);
    CHECK_EQ(agx_rtview_make(AGX_D11_DIM_TEX3D, 64, 64, 4, 3, agx_fmt_get(28), 1, 2, &v), -1);   /* level 1 of a depth-4 volume has 2 slices */
    CHECK_EQ(agx_rtview_make(AGX_D11_DIM_TEX3D, 64, 64, 4, 3, agx_fmt_get(28), 1, 1, &v), 0);
    CHECK_EQ(v.depth_lv, 2u);
}

TEST(rtview_read_state_of_a_mip_view_has_the_level_fields)
{
    agx_rtview v;
    uint32_t wr[8], rd[8];

    CHECK_EQ(agx_rtview_make(AGX_D11_DIM_TEX2D, 64, 64, 1, 4, agx_fmt_get(28), 1, 0, &v), 0);
    CHECK_EQ(agx_gen1_rtview_states(28, &v, ALLOC, wr, rd), 0);
    CHECK_EQ(rd[5] >> 12 & 0xf, 1u);                                            /* level 1 in bits 172..175 */
    CHECK_EQ(rd[5] >> 16 & 0xff, 1u);                                           /* r3_rt_mip1 compact read state: levels_m1 1 */
    CHECK_EQ(rd[1] >> 28 & 1, 1u);                                              /* multi_level */
    CHECK_EQ(addr(rd, 2, 3), ALLOC);
    CHECK_EQ(addr(rd, 4, 5), ALLOC + 0x5680);
    CHECK_EQ(agx_gen1_rtview_states(0, &v, ALLOC, wr, rd), -1);                 /* not a render-target format */
}

/* RTVFIX: with AGX_GG_RTVIEW the tag plane of a slice follows the metadata-tile rule (hardware fact: 8 bytes per 16 x 16 tile, 16 x 8 for 16 B/px, power-of-two grid, 128-byte rounding; the chain's
 * levels of 16 px and more one after the other, G3DEC 6).  The captured 64 x 64 rgba8 shapes keep 0x80 per slice; the other shapes move.  Bit clear: the old data / 128 rule (GG3B's zview too) */
#include "agxumd_gg.h"
TEST(rtvfix_slice_tag_bytes_follow_the_metadata_tile_rule)
{
    static const struct { uint32_t w, layers, mips, dxgi; uint64_t tag1, old1; } t[] = {
        { 64, 4, 1, 28, 0x80, 0x80 },        /* r3_rt_slice1: unchanged */
        { 64, 4, 1, 2, 0x100, 0x200 },       /* RGBA32F 64 x 64: 4 x 8 tiles of 16 x 8 = 0x100 (data / 128 = 0x200) */
        { 64, 4, 1, 10, 0x80, 0x100 },       /* RGBA16F: 16 tiles = 0x80 (data / 128 = 0x100) */
        { 256, 2, 1, 61, 0x800, 0x200 },     /* R8 256 x 256: 256 tiles = 0x800 (data / 128 = 0x200: the old plane was too short) */
        { 32, 2, 2, 28, 0x100, 0x80 },       /* 32 x 32 rgba8, 2 levels x 2 layers: level 0 0x80 + level 1 0x80 (layer stride 0x4000 / 128 = 0x80) */
        { 64, 2, 4, 28, 0x180, 0x100 },      /* the r3_rt_mip1 chain as an array: 0x80 + 0x80 + 0x80 (levels 64, 32, 16) */
    };
    agx_rtview v;

    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
        agx_gg_set(AGX_GG_DEFAULT);
        CHECK_EQ(agx_rtview_make(AGX_D11_DIM_TEX2D, t[i].w, t[i].w, t[i].layers, t[i].mips, agx_fmt_get(t[i].dxgi), 0, 1, &v), 0);
        CHECK_EQ(v.tag_off - v.data_total, t[i].tag1);
        if (t[i].w == 32)
            CHECK_EQ(v.data_total, 2u * 0x1800u);                    /* G4B R3: the 0x1680 chain of 32 x 32 at Apple's 0x1800 (g5_rtv_arrmip), not the page */
        CHECK(v.alloc_bytes >= v.data_total + t[i].layers * t[i].tag1);
    }
    agx_gg_set(0);
}

/* G4B (G4DEC 5, C): the view states and the whole-allocation read states against the g5_rtv_* capture words, all 8 words byte for byte, at the captures' own allocation VAs.  Views of
 * ./scratch/agxcap-m5-2026-11-27-g4/scenes (d000 + d002): write = D1+0xc0 (Load) / +0x120 (Clear), view read = D1+0x20, whole read = D1+0x20 / +0x320, the chain SRV = D5+0xba0 */
typedef struct g5cap {
    const char *name;
    uint32_t dim, w, layers, mips, level, slice, dxgi;
    uint64_t va;
    uint32_t write[6], read[6];    /* words 0..5 (6 / 7 are zero); read = the view read state (Load / compact set A), 0 = not compared */
    uint32_t first, last, whole[6];/* the whole-allocation read state over levels first..last, 0 = none */
} g5cap;

static const g5cap g5[] = {
    { "g5_rtv_mip0_load", AGX_D11_DIM_TEX2D, 32, 1, 2, 0, 0, 28, 0x1000001d000ull,
      { 0x1fe40a22, 0x30000f80, 0x00001d00, 0x80000010, 0x00001e68, 0x00010010 }, { 0xf6880a22, 0x3000f801, 0x00001d00, 0x80000010, 0x00001e68, 0x00000010 },
      0, 0, { 0xf6880a22, 0x3000f801, 0x00001d00, 0x80000010, 0x00001e68, 0x00000010 } },
    { "g5_rtv_mip1_load", AGX_D11_DIM_TEX2D, 32, 1, 2, 1, 0, 28, 0x1000001d000ull,
      { 0x1fe40a22, 0x30000f80, 0x00001d00, 0x80000010, 0x00001e68, 0x00011010 }, { 0xf6880a22, 0x3000f801, 0x00001d00, 0x80000010, 0x00001e68, 0x00011010 },
      0, 0, { 0xf6880a22, 0x3000f801, 0x00001d00, 0x80000010, 0x00001e68, 0x00000010 } },
    { "g5_rtv_slice_load", AGX_D11_DIM_TEX2D, 32, 6, 1, 0, 3, 28, 0x10000080000ull,
      { 0x1fe40a22, 0x20000f80, 0x00008300, 0x80000010, 0x00008618, 0x00000010 }, { 0 },
      0, 0, { 0xf6880a23, 0x2000f801, 0x00008000, 0x80014010, 0x00008600, 0x00000010 } },
    { "g5_rtv_3d_load", AGX_D11_DIM_TEX3D, 32, 4, 1, 0, 2, 28, 0x10000080000ull,
      { 0x1fe40a25, 0x20000f80, 0x00008200, 0x80001010, 0x00008410, 0x00000010 }, { 0 },
      0, 0, { 0xf6880a25, 0x2000f801, 0x00008000, 0x8000c010, 0x00008400, 0x00000010 } },
    { "g5_rtv_arrmip", AGX_D11_DIM_TEX2D, 32, 2, 2, 1, 1, 28, 0x1000001d000ull,
      { 0x1fe40a22, 0x30000f80, 0x00001e80, 0x80000010, 0x00002010, 0x00011010 }, { 0 },
      1, 1, { 0xf6880a23, 0x3000f801, 0x00001d00, 0x80004010, 0x00002000, 0x00011010 } },
    { "g5_rtv_arrmip+0x320", AGX_D11_DIM_TEX2D, 32, 2, 2, 1, 1, 28, 0x1000001d000ull,
      { 0x1fe40a22, 0x30000f80, 0x00001e80, 0x80000010, 0x00002010, 0x00011010 }, { 0 },
      0, 0, { 0xf6880a23, 0x3000f801, 0x00001d00, 0x80004010, 0x00002000, 0x00000010 } },
    { "g5_rtv_f16_slice", AGX_D11_DIM_TEX2D, 64, 4, 1, 0, 1, 10, 0x10000080000ull,
      { 0x3fe48ca2, 0x20001f80, 0x00008800, 0x90000010, 0x0000a008, 0x00000010 }, { 0 },
      0, 0, { 0xf6888ca3, 0x2001f803, 0x00008000, 0xc000c010, 0x0000a000, 0x00000010 } },
    { "g5_rtv_f32_slice", AGX_D11_DIM_TEX2D, 64, 4, 1, 0, 1, 2, 0x10000080000ull,
      { 0x3fe48e22, 0x20001f80, 0x00009000, 0x90000010, 0x0000c010, 0x00000010 }, { 0 },
      0, 0, { 0xf6888e23, 0x2001f803, 0x00008000, 0xc000c010, 0x0000c000, 0x00000010 } },
    { "g5_rtv_r8_slice", AGX_D11_DIM_TEX2D, 256, 2, 1, 0, 1, 61, 0x10000080000ull,
      { 0xff000022, 0x20007f80, 0x00009000, 0x90000010, 0x0000a080, 0x00000010 }, { 0 },
      0, 0, { 0xf9680023, 0x2007f80f, 0x00008000, 0xc0004010, 0x0000a000, 0x00000010 } },
    { "g5_rtv_chain_srv", AGX_D11_DIM_TEX2D, 32, 1, 6, 0, 0, 28, 0x1000001d000ull,
      { 0 }, { 0 },
      0, 5, { 0xf6880a22, 0x3000f801, 0x00001d00, 0x80000010, 0x00001e68, 0x00050010 } },
};

static int words_eq(const char *name, const char *what, const uint32_t *got, const uint32_t *want)
{
    if (!want[0])
        return 1;
    for (unsigned k = 0; k < 8; k++)
        if (got[k] != (k < 6 ? (k == 0 && strcmp(what, "whole read") ? t2d(want[k]) : want[k]) : 0u)) {
            printf("      %s %s: word %u %08x, capture %08x\n", name, what, k, got[k], k < 6 ? want[k] : 0u);
            return 0;
        }
    return 1;
}

TEST(g4b_view_and_whole_allocation_states_equal_the_g5_captures)
{
    agx_gg_set(AGX_GG_DEFAULT);
    for (unsigned i = 0; i < sizeof g5 / sizeof g5[0]; i++) {
        const g5cap *c = &g5[i];
        agx_rtview v;
        uint32_t wr[8], rd[8], wh[8];

        CHECK_EQ(agx_rtview_make(c->dim, c->w, c->w, c->layers, c->mips, agx_fmt_get(c->dxgi), c->level, c->slice, &v), 0);
        CHECK_EQ(agx_gen1_rtview_states(c->dxgi, &v, c->va, wr, rd), 0);
        CHECK(words_eq(c->name, "write", wr, c->write));
        CHECK(words_eq(c->name, "view read", rd, c->read));
        CHECK_EQ(agx_gen1_rtview_whole_read(c->dxgi, &v, c->first, c->last, c->va, wh), 0);
        CHECK(words_eq(c->name, "whole read", wh, c->whole));
    }
    agx_gg_set(0);
}

/* G4B R1 / R3: the bit decides; clear, the GG3V / RTVFIX geometry (page stride, a one-level-looking level 0) as before */
TEST(g4b_packing_and_whole_read_range)
{
    agx_rtview v;

    agx_gg_set(AGX_GG_DEFAULT);
    CHECK_EQ(agx_rtview_make(AGX_D11_DIM_TEX2D, 32, 32, 6, 1, agx_fmt_get(28), 0, 3, &v), 0);
    CHECK_EQ(v.base_off, 3u * 0x1000u);
    CHECK_EQ(v.alloc_bytes, 0x8000u);                                            /* 6 x 0x1000 + 6 x 0x80 tags, rounded to 16 KiB */
    CHECK_EQ(agx_gen1_rtview_whole_read(28, &v, 0, 1, 0x10000080000ull, (uint32_t[8]){ 0 }), -1);   /* a level past the chain */
    agx_gg_set(0);
}

/* LAYOUT3D: the bit alone lays resources out with G4B's packing (the same capture words as RTVIEW); the per-level tag offsets of a chain follow hardware fact (32x32 rgba8: level 1 behind level 0's 0x80) */
TEST(layout3d_gives_the_g5_packing_and_level_tags)
{
    agx_gg_set(AGX_GG_D202);   /* the retired bits are unconditional: no registered bit set (RTV3DTYPE2D clear) */
    for (unsigned i = 0; i < sizeof g5 / sizeof g5[0]; i++) {
        const g5cap *c = &g5[i];
        agx_rtview v;
        uint32_t wr[8], rd[8], wh[8];

        CHECK_EQ(agx_rtview_make(c->dim, c->w, c->w, c->layers, c->mips, agx_fmt_get(c->dxgi), c->level, c->slice, &v), 0);
        CHECK_EQ(agx_gen1_rtview_states(c->dxgi, &v, c->va, wr, rd), 0);
        CHECK(words_eq(c->name, "write", wr, c->write));
        CHECK_EQ(agx_gen1_rtview_whole_read(c->dxgi, &v, c->first, c->last, c->va, wh), 0);
        CHECK(words_eq(c->name, "whole read", wh, c->whole));
    }
    {
        agx_rtview v;

        CHECK_EQ(agx_rtview_make(AGX_D11_DIM_TEX2D, 32, 32, 2, 2, agx_fmt_get(28), 1, 1, &v), 0);   /* g5_rtv_arrmip L1 s1 */
        CHECK_EQ(v.base_off + v.level_off, 0x2800u);
        CHECK_EQ(v.tag_off, 0x3100u);
        CHECK_EQ(v.level_tag_off, 0x80u);
        CHECK_EQ(v.level_comp, 1u);
        CHECK_EQ(agx_rtview_make(AGX_D11_DIM_TEX2D, 32, 32, 1, 6, agx_fmt_get(28), 2, 0, &v), 0);   /* 8 x 8: past the tag loop */
        CHECK_EQ(v.level_comp, 0u);
    }
    agx_gg_set(0);
}

/* TYPELESS2 (G6DEC 2): a PixelFormatView-usage texture is plain twiddled at any size; the state words equal Apple's four g6_view_* captures (the allocation base 0x10000080000, no tag).  The sRGB RTV's
 * write state has no sRGB bit (it is the UNORM one), its read state has word 3 bit 12; the uint view differs only in the code 0x04a; with nocomp clear the same 64x64 target is the compressed one */
static int words6(const uint32_t *a, const uint32_t *b, int n)
{
    return memcmp(a, b, (size_t)n * 4) == 0;
}

TEST(typeless2_plain_view_states_equal_the_g6_view_captures)
{
    static const uint32_t cap_srgb_rtv_write[4] = { 0x3fe40a22, 0x00001f80, 0x00008000, 0x00000010 };            /* g6_view_srgb_rtv store state */
    static const uint32_t cap_srgb_read[6] = { 0xf6880a22, 0x0001f803, 0x00008000, 0x00001010, 0, 0 };           /* g6_view_srgb / _srgb_rtv attach read */
    static const uint32_t cap_uint_read[6] = { 0xf6884a22, 0x0001f803, 0x00008000, 0x00000010, 0, 0 };          /* g6_view_uint */
    static const uint32_t cap_nopfv_read[6] = { 0xf6880a22, 0x2001f803, 0x00008000, 0x80000010, 0x00008400, 0x00000010 };   /* g6_view_nopfv: compressed, tag +0x4000 */
    const uint64_t base = 0x10000080000ull;
    agx_rtview v;
    uint32_t wr[8], rd[8], wr_unorm[8], rd_unorm[8];

    agx_gg_set(AGX_GG_DEFAULT | AGX_GG_TYPELESS2 | AGX_GG_INTRT);   /* INTRT: the uint view has a render row */
    CHECK_EQ(agx_rtview_make(AGX_D11_DIM_TEX2D, 64, 64, 1, 1, agx_fmt_get(28), 0, 0, &v), 0);
    v.nocomp = 1;
    CHECK_EQ(agx_gen1_rtview_states(29, &v, base, wr, rd), 0);                    /* the sRGB view as the render target */
    CHECK(words6(wr, cap_srgb_rtv_write, 4));
    CHECK_EQ(wr[4] | wr[5], 0u);                                                  /* no tag plane */
    CHECK(words6(rd, cap_srgb_read, 6));
    CHECK_EQ(wr[1] >> 29 & 1, 0u);                                                /* w1 bit 29 / w3 bit 31 clear: not compressed */
    CHECK_EQ(wr[3] >> 31, 0u);
    CHECK_EQ(agx_gen1_rtview_states(28, &v, base, wr_unorm, rd_unorm), 0);        /* the UNORM view: the same write state, the read state without the sRGB bit */
    CHECK(words6(wr_unorm, wr, 4));
    CHECK_EQ(rd_unorm[3], cap_srgb_read[3] & ~0x1000u);
    CHECK_EQ(rd_unorm[0], cap_srgb_read[0]);
    CHECK_EQ(rd_unorm[1], cap_srgb_read[1]);
    CHECK_EQ(agx_gen1_rtview_states(30, &v, base, wr, rd), 0);                    /* the uint view: only the format code 0x04a differs */
    CHECK(words6(rd, cap_uint_read, 6));
    CHECK_EQ(wr[0], 0x3fe44a22u);
    v.nocomp = 0;
    CHECK_EQ(agx_gen1_rtview_states(28, &v, base, wr, rd), 0);                    /* the same 64x64 texture without the usage: compressed, the tag behind it */
    CHECK_EQ(rd[0], cap_nopfv_read[0]);
    CHECK_EQ(rd[1], cap_nopfv_read[1]);
    CHECK_EQ(rd[3] >> 31, 1u);
    CHECK_EQ(wr[1] >> 29 & 1, 1u);
    agx_gg_set(0);
}


/* LAYERED2 (AGX_GG_RTV3DTYPE2D): a plane view of a 3-D target keeps the 2-D state type in the PBE write and the attach read state (hardware: the Tex3D (0x25) type writes nothing,
 * rtvprobe 14 cases on package 202; with the bit the planes land and rtv_depth_slice passes).  Bit clear: Tex3D exactly as Apple's g8_rt3d_* / r3_rt_3d2 captures (above). */
TEST(rtv3dtype2d_keeps_the_2d_state_type_of_a_plane_view)
{
    agx_rtview v;
    uint32_t wr[8], rd[8];

    agx_gg_set(AGX_GG_DEFAULT);                         /* RTV3DTYPE2D is retired (GGRETIRE3): no Tex3D form is left to compare with */
    CHECK_EQ(agx_rtview_make(AGX_D11_DIM_TEX3D, 64, 64, 4, 1, agx_fmt_get(28), 0, 2, &v), 0);
    CHECK_EQ(agx_gen1_rtview_states(28, &v, ALLOC, wr, rd), 0);
    CHECK((wr[0] & 0xffu) != 0x25u);                    /* the 2-D type (Apple's r3_rt_3d2 C has the Tex3D type 0x3fe40a25, which writes nothing on hardware) */
    CHECK((rd[0] & 0xffu) != 0x25u);
    agx_gg_set(0);
}

/* LAYERED4 (LAYERPASS, unconditional since GGRETIRE6): a whole-array view of 8 slices writes Apple's layered PBE state: g8_layer_vs_rgba32f (16x16x8 RGBA32F, 3 mips, base 0x10000080000, level 0) and g9_layer_vs_level1 (level 1):
 * write `0fe48e23 30000780 00008000 80007010 00008c00 0002N010` (type 0x23, depth_m1 = n - 1, level in word 5 bits 12..15).  A view with layered_n unset is the single-slice 0x22 one. */
TEST(layerpass_write_state_of_a_whole_array_view_is_apples_layered_state)
{
    static const uint32_t want[2][6] = {
        { 0x0fe48e23u, 0x30000780u, 0x00008000u, 0x80007010u, 0x00008c00u, 0x00020010u },
        { 0x0fe48e23u, 0x30000780u, 0x00008000u, 0x80007010u, 0x00008c00u, 0x00021010u },
    };
    const uint64_t va = 0x10000080000ull;
    uint32_t wr[8], rd[8], plain[8];

    for (uint32_t lv = 0; lv < 2; lv++) {
        agx_rtview v;

        agx_gg_set(AGX_GG_DEFAULT);
        CHECK_EQ(agx_rtview_make(AGX_D11_DIM_TEX2D, 16, 16, 8, 3, agx_fmt_get(2), lv, 0, &v), 0);
        CHECK_EQ(agx_gen1_rtview_states(2, &v, va, plain, rd), 0);
        CHECK_EQ(plain[0] & 0xffu, 0x22u);                                  /* the single-slice view of the same slice 0 (layered_n not set) */
        v.layered_n = 8;
        CHECK_EQ(agx_gen1_rtview_states(2, &v, va, wr, rd), 0);
        for (int k = 0; k < 6; k++) {
            if (wr[k] != want[lv][k])
                printf("      level %u word %d: %08x want %08x\n", lv, k, wr[k], want[lv][k]);
            CHECK_EQ(wr[k], want[lv][k]);
        }
    }
    agx_gg_set(0);
}
