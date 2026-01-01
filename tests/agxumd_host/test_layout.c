// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GG1 item 2: agxumd_layout (a port of Mesa ail + the LINEAR memory-only form) against the capture oracles and the code it replaces for CPU chains.
 * Oracles: gpudb #1201 (32x32 RGBA8 x 6 levels: offsets 0 / 0x1000 / 0x1400 / 0x1500 / 0x1580 / 0x1600, tag plane at 0x1680), #1200 (8x8 RGBA8 array: slice s at s * 0x100), #2259 (ail.py reproduces both)
 * and the python port ./scratch/globalgen/ail.py for the 40 random shapes of ail_rows (generated once with seed 1127; the python port is the design's own, so these rows cross-check the C port, they are not Apple data). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_layout.h"
#include "agxumd_gen1.h"

static const agx_fmt *fmt_of_bpp(unsigned bpp)
{
    switch (bpp) {
    case 1: return agx_fmt_get(61);
    case 2: return agx_fmt_get(49);
    case 4: return agx_fmt_get(28);
    case 8: return agx_fmt_get(10);
    default: return agx_fmt_get(2);
    }
}

static int make(agx_layout *L, uint32_t dim, uint32_t w, uint32_t h, uint32_t depth, uint32_t mips, const agx_fmt *f, uint32_t tiling, int writeable)
{
    agx_layout_in in;

    memset(&in, 0, sizeof in);
    in.dim = dim; in.w = w; in.h = h; in.depth = depth; in.mips = mips; in.samples = 1; in.fmt = f; in.tiling = tiling; in.writeable = writeable;
    return agx_layout_make(&in, L);
}

TEST(gpu_layout_equals_the_capture_values)
{
    agx_layout L;
    static const uint64_t want[6] = { 0, 0x1000, 0x1400, 0x1500, 0x1580, 0x1600 };

    CHECK_EQ(make(&L, AGX_D11_DIM_TEX2D, 32, 32, 1, 6, agx_fmt_get(28), AGX_TILING_GPU, 0), 0);      /* #1201 */
    for (unsigned l = 0; l < 6; l++)
        CHECK_EQ(L.level_off[l], want[l]);
    CHECK_EQ(L.level_off[6], 0x1680);                        /* the tag plane starts here */
    CHECK_EQ(make(&L, AGX_D11_DIM_TEX2D, 8, 8, 6, 1, agx_fmt_get(28), AGX_TILING_GPU, 0), 0);        /* #1200: layer s at s * 0x100 */
    CHECK_EQ(L.layer_stride, 0x100);
    CHECK_EQ(agx_layout_sub_off(&L, 0, 5, 0), 5 * 0x100);
    CHECK_EQ(L.size, 6 * 0x100);
}

TEST(gpu_layout_512x1_and_100x60_match_the_python_port)
{
    static const uint64_t a[10] = { 0, 0x800, 0xc00, 0xe00, 0xf00, 0xf80, 0x1000, 0x1080, 0x1100, 0x1180 };
    static const uint64_t b[7] = { 0, 0x8000, 0xa000, 0xa800, 0xaa00, 0xaa80, 0xab00 };
    agx_layout L;

    CHECK_EQ(make(&L, AGX_D11_DIM_TEX1D, 512, 1, 1, 10, agx_fmt_get(28), AGX_TILING_GPU, 0), 0);
    for (unsigned l = 0; l < 10; l++)
        CHECK_EQ(L.level_off[l], a[l]);
    CHECK_EQ(L.level_off[10], 0x1200);
    CHECK_EQ(make(&L, AGX_D11_DIM_TEX2D, 100, 60, 1, 7, agx_fmt_get(28), AGX_TILING_GPU, 0), 0);
    for (unsigned l = 0; l < 7; l++)
        CHECK_EQ(L.level_off[l], b[l]);
    CHECK_EQ(L.level_off[7], 0xab80);
}

static const struct { uint32_t w, h, bpp, levels, depth; int writeable; uint64_t off[12]; uint64_t end, stride; } ail_rows[] = {
    { 33, 31, 8, 1, 1, 0, { 0x0 }, 0x4000, 0x4000 },
    { 64, 16, 16, 1, 3, 0, { 0x0 }, 0x4000, 0x4000 },
    { 2049, 1, 2, 8, 3, 0, { 0x0, 0x2000, 0x3000, 0x3800, 0x3c00, 0x3e00, 0x3f00, 0x3f80 }, 0x4000, 0x4000 },
    { 300, 16, 16, 9, 1, 0, { 0x0, 0x20000, 0x28000, 0x2a000, 0x2a800, 0x2aa00, 0x2ab00, 0x2ab80, 0x2ac00 }, 0x2ac80, 0x2ac80 },
    { 1, 31, 8, 4, 1, 1, { 0x0, 0x100, 0x180, 0x200 }, 0x280, 0x4000 },
    { 300, 31, 8, 6, 1, 1, { 0x0, 0x20000, 0x28000, 0x2a000, 0x2a800, 0x2aa00 }, 0x2aa80, 0x2c000 },
    { 3, 31, 1, 4, 3, 1, { 0x0, 0x80, 0x100, 0x180 }, 0x200, 0x4000 },
    { 3, 7, 2, 1, 1, 0, { 0x0 }, 0x80, 0x80 },
    { 3, 60, 4, 5, 3, 1, { 0x0, 0x400, 0x500, 0x580, 0x600 }, 0x680, 0x4000 },
    { 1, 200, 16, 8, 1, 1, { 0x0, 0x1000, 0x1800, 0x1c00, 0x1e00, 0x1f00, 0x1f80, 0x2000 }, 0x2080, 0x4000 },
    { 33, 65, 4, 2, 3, 0, { 0x0, 0x8000 }, 0xa000, 0xc000 },
    { 100, 7, 16, 3, 1, 1, { 0x0, 0x4000, 0x5000 }, 0x5400, 0x8000 },
    { 128, 64, 1, 2, 3, 0, { 0x0, 0x2000 }, 0x2800, 0x2800 },
    { 33, 16, 8, 2, 1, 0, { 0x0, 0x2000 }, 0x2800, 0x2800 },
    { 129, 513, 1, 9, 3, 1, { 0x0, 0x28000, 0x2c000, 0x2d000, 0x2d400, 0x2d500, 0x2d580, 0x2d600, 0x2d680 }, 0x2d700, 0x30000 },
    { 3, 200, 4, 7, 1, 0, { 0x0, 0x1000, 0x1400, 0x1500, 0x1580, 0x1600, 0x1680 }, 0x1700, 0x1700 },
    { 300, 128, 2, 2, 3, 0, { 0x0, 0x18000 }, 0x20000, 0x20000 },
    { 100, 64, 2, 6, 1, 1, { 0x0, 0x4000, 0x5000, 0x5400, 0x5500, 0x5580 }, 0x5600, 0x8000 },
    { 1024, 2, 1, 1, 3, 0, { 0x0 }, 0x800, 0x800 },
    { 512, 513, 1, 8, 3, 1, { 0x0, 0x50000, 0x6c000, 0x74000, 0x75000, 0x75400, 0x75500, 0x75580 }, 0x75600, 0x78000 },
    { 1024, 2, 1, 11, 1, 0, { 0x0, 0x800, 0xa00, 0xb00, 0xb80, 0xc00, 0xc80, 0xd00, 0xd80, 0xe00, 0xe80 }, 0xf00, 0xf00 },
    { 1000, 1, 8, 6, 1, 0, { 0x0, 0x2000, 0x3000, 0x3800, 0x3c00, 0x3e00 }, 0x3f00, 0x3f00 },
    { 128, 65, 4, 6, 3, 0, { 0x0, 0x10000, 0x12000, 0x12800, 0x12a00, 0x12a80 }, 0x12b00, 0x14000 },
    { 300, 128, 1, 2, 1, 1, { 0x0, 0xc000 }, 0x10000, 0x10000 },
    { 129, 513, 2, 2, 1, 1, { 0x0, 0x48000 }, 0x50000, 0x50000 },
    { 1000, 128, 4, 6, 1, 1, { 0x0, 0x80000, 0xa0000, 0xa8000, 0xaa000, 0xaa800 }, 0xaaa00, 0xac000 },
    { 8, 7, 2, 1, 1, 0, { 0x0 }, 0x80, 0x80 },
    { 8, 60, 16, 5, 1, 1, { 0x0, 0x2000, 0x2800, 0x2a00, 0x2a80 }, 0x2b00, 0x4000 },
    { 129, 65, 8, 6, 3, 0, { 0x0, 0x24000, 0x38000, 0x39000, 0x39400, 0x39500 }, 0x39580, 0x3c000 },
    { 128, 200, 8, 6, 3, 0, { 0x0, 0x38000, 0x48000, 0x4c000, 0x4d000, 0x4d400 }, 0x4d500, 0x50000 },
    { 17, 60, 8, 1, 1, 0, { 0x0 }, 0x4000, 0x4000 },
    { 128, 128, 1, 4, 1, 1, { 0x0, 0x4000, 0x5000, 0x5400 }, 0x5500, 0x8000 },
    { 1024, 65, 4, 9, 1, 0, { 0x0, 0x80000, 0x90000, 0x94000, 0x95000, 0x95400, 0x95500, 0x95580, 0x95600 }, 0x95680, 0x95680 },
    { 1024, 16, 4, 7, 1, 1, { 0x0, 0x10000, 0x14000, 0x15000, 0x15400, 0x15500, 0x15580 }, 0x15600, 0x18000 },
    { 65, 31, 1, 3, 1, 1, { 0x0, 0x1000, 0x1400 }, 0x1500, 0x4000 },
    { 1, 65, 4, 6, 3, 0, { 0x0, 0x200, 0x300, 0x380, 0x400, 0x480 }, 0x500, 0x500 },
    { 100, 31, 8, 5, 1, 1, { 0x0, 0x8000, 0xa000, 0xa800, 0xaa00 }, 0xaa80, 0xc000 },
    { 100, 128, 1, 2, 1, 1, { 0x0, 0x4000 }, 0x5000, 0x8000 },
    { 512, 7, 1, 4, 1, 1, { 0x0, 0x1000, 0x1400, 0x1500 }, 0x1580, 0x4000 },
    { 3, 7, 1, 3, 1, 1, { 0x0, 0x80, 0x100 }, 0x180, 0x4000 },
};

TEST(gpu_layout_random_shapes_match_the_python_port)
{
    for (unsigned i = 0; i < sizeof ail_rows / sizeof ail_rows[0]; i++) {
        agx_layout L;
        const typeof(ail_rows[0]) *r = &ail_rows[i];

        CHECK_EQ(make(&L, AGX_D11_DIM_TEX2D, r->w, r->h, r->depth, r->levels, fmt_of_bpp(r->bpp), AGX_TILING_GPU, r->writeable), 0);
        for (unsigned l = 0; l < r->levels; l++)
            CHECK_EQ(L.level_off[l], r->off[l]);
        CHECK_EQ(L.level_off[r->levels], r->end);
        CHECK_EQ(L.layer_stride, r->stride);
        CHECK_EQ(L.size, (r->stride * r->depth + 127) & ~127ull);
    }
}

TEST(linear_layout_equals_the_existing_cpu_chain)
{
    static const uint32_t dxgi[] = { 28, 87, 29, 61, 49, 24, 10, 2, 54, 41, 34, 65, 71, 77, 80, 83, 95, 98 };
    unsigned seed = 77;

    for (unsigned n = 0; n < 40; n++) {
        const agx_fmt *f;
        const agx_gen1_texfmt *tf;
        agx_layout L;
        uint32_t w, h, mips;

        seed = seed * 1103515245u + 12345u;
        f = agx_fmt_get(dxgi[(seed >> 16) % (sizeof dxgi / sizeof dxgi[0])]);
        tf = agx_gen1_tex_format(f->dxgi);
        CHECK(tf != NULL);
        seed = seed * 1103515245u + 12345u;
        w = 1 + (seed >> 16) % 700;
        seed = seed * 1103515245u + 12345u;
        h = 1 + (seed >> 16) % 300;
        seed = seed * 1103515245u + 12345u;
        mips = 1 + (seed >> 16) % 10;
        CHECK_EQ(make(&L, AGX_D11_DIM_TEX2D, w, h, 1, mips, f, AGX_TILING_LINEAR, 0), 0);
        for (uint32_t l = 0; l < mips; l++) {
            CHECK_EQ(L.level_off[l], agx_gen1_mip_offset(tf, w, h, l));
            CHECK_EQ(L.row_bytes[l], agx_gen1_mip_pitch(tf, w, l));
        }
        CHECK_EQ(L.level_off[mips], agx_gen1_mip_chain_bytes(tf, w, h, mips));
        CHECK_EQ(L.layer_stride, (agx_gen1_mip_chain_bytes(tf, w, h, mips) + 255) & ~255ull);
        CHECK_EQ(L.size, (L.layer_stride + 127) & ~127ull);
    }
}

TEST(linear_3d_and_array_addressing)
{
    agx_layout L;

    /* 3-D 4x4x4 RGBA8: rows of 64 bytes (the linear rule), a slice is 4 rows = 256 bytes; level 1 is 2x2x2 behind it, 256-aligned */
    CHECK_EQ(make(&L, AGX_D11_DIM_TEX3D, 4, 4, 4, 3, agx_fmt_get(28), AGX_TILING_LINEAR, 0), 0);
    CHECK_EQ(L.row_bytes[0], 64);
    CHECK_EQ(agx_layout_sub_off(&L, 0, 0, 3), 3 * 256);
    CHECK_EQ(L.level_off[1], 1024);
    CHECK_EQ(L.slices[1], 2);
    CHECK_EQ(agx_layout_sub_off(&L, 1, 0, 1), 1024 + 64 * 2);
    CHECK_EQ(L.slices[2], 1);
    CHECK_EQ(L.layers, 1);
    /* the same 3-D shape GPU-tiled: depth is treated as layers, a 4x4 RGBA8 plane is 64 bytes of data padded to the 128-byte cache line (ail).  gpudb #1330 (hypothesis, no capture) expects a 64-byte
     * slice stride: that contradicts ail's ALIGN_POT(.., AIL_CACHELINE); phase 2 settles it on hardware, this test pins what the port gives */
    CHECK_EQ(make(&L, AGX_D11_DIM_TEX3D, 4, 4, 4, 1, agx_fmt_get(28), AGX_TILING_GPU, 0), 0);
    CHECK_EQ(L.layer_stride, 128);
    /* a linear array: layers at the 256-aligned chain */
    CHECK_EQ(make(&L, AGX_D11_DIM_TEX2D, 100, 50, 5, 3, agx_fmt_get(28), AGX_TILING_LINEAR, 0), 0);
    CHECK_EQ(agx_layout_sub_off(&L, 2, 4, 0), L.level_off[2] + 4 * L.layer_stride);
    CHECK_EQ(L.size, (L.layer_stride * 5 + 127) & ~127ull);
    /* a block format: rows of blocks */
    CHECK_EQ(make(&L, AGX_D11_DIM_TEX2D, 10, 10, 1, 1, agx_fmt_get(71), AGX_TILING_LINEAR, 0), 0);
    CHECK_EQ(L.rows[0], 3);
    CHECK_EQ(L.row_bytes[0], 64);                            /* 3 blocks * 8 bytes, padded to 64 */
    /* 1-D forces h = 1 */
    CHECK_EQ(make(&L, AGX_D11_DIM_TEX1D, 300, 77, 1, 1, agx_fmt_get(28), AGX_TILING_LINEAR, 0), 0);
    CHECK_EQ(L.rows[0], 1);
}

TEST(layout_refuses_only_shapes_outside_the_ranges)
{
    agx_layout L;

    CHECK_EQ(make(&L, AGX_D11_DIM_TEX2D, 16385, 4, 1, 1, agx_fmt_get(28), AGX_TILING_LINEAR, 0), -1);
    CHECK_EQ(make(&L, AGX_D11_DIM_TEX2D, 4, 4, 1, 17, agx_fmt_get(28), AGX_TILING_LINEAR, 0), -1);
    CHECK_EQ(make(&L, AGX_D11_DIM_TEX2D, 4, 4, 2049, 1, agx_fmt_get(28), AGX_TILING_LINEAR, 0), -1);
    CHECK_EQ(make(&L, AGX_D11_DIM_TEX2D, 4, 4, 1, 1, NULL, AGX_TILING_LINEAR, 0), -1);
    CHECK_EQ(make(&L, AGX_D11_DIM_TEX2D, 16384, 16384, 2048, 16, agx_fmt_get(2), AGX_TILING_LINEAR, 0), 0);   /* huge but addressable: no overflow */
    CHECK(L.size > (1ull << 40));
}

/* TEX3DMIP (M5 tag probe tex3dmip, 2026-12-01): the sampler strides the layers (z) of a 3-D GPU-tiled mip chain by the FULL chain (to 1 x 1 x 1), whatever the view / resource level count */
static int make3d(agx_layout *L, uint32_t w, uint32_t h, uint32_t d, uint32_t mips, int chain_all)
{
    agx_layout_in in;

    memset(&in, 0, sizeof in);
    in.dim = AGX_D11_DIM_TEX3D; in.w = w; in.h = h; in.depth = d; in.mips = mips; in.samples = 1; in.fmt = agx_fmt_get(42); in.tiling = AGX_TILING_GPU; in.chain_all = chain_all;
    return agx_layout_make(&in, L);
}

TEST(tex3dmip_partial_chain_takes_the_full_chain_layer_stride)
{
    agx_layout L, F;

    CHECK_EQ(make3d(&L, 2, 2, 4, 2, 0), 0);                  /* old rule: the 2 levels' chain, 0x100 per slice (texture-mips.shader_test 2x2x4: the failing case) */
    CHECK_EQ(L.layer_stride, 256);
    CHECK_EQ(L.size, 1024);
    CHECK_EQ(make3d(&L, 2, 2, 4, 2, 1), 0);                  /* TEX3DMIP: levels 2x2x4 / 1x1x2 / 1x1x1 -> 0x180 per slice, the level offsets stay */
    CHECK_EQ(L.layer_stride, 384);
    CHECK_EQ(L.size, 1536);
    CHECK_EQ(L.level_off[0], 0);
    CHECK_EQ(L.level_off[1], 128);
    CHECK_EQ(L.level_off[2], 256);
    CHECK_EQ(agx_layout_sub_off(&L, 1, 1, 0), 384 + 128);     /* L1, z 1 (probe: the sampler's (L1, z1) address = the old (L0, z2) place 512 when the stride is wrong) */
    CHECK_EQ(agx_layout_sub_off(&L, 0, 2, 0), 768);
    CHECK_EQ(make3d(&L, 4, 2, 8, 2, 1), 0);                  /* depth counts for the chain length: 4 levels, 0x200 per slice */
    CHECK_EQ(L.layer_stride, 512);
    CHECK_EQ(make3d(&L, 8, 8, 8, 2, 1), 0);
    CHECK_EQ(L.layer_stride, 640);
    /* a full chain, a single level, and the flag clear are untouched; the full-chain stride is what a chain of every level has */
    CHECK_EQ(make3d(&F, 2, 2, 4, 3, 0), 0);
    CHECK_EQ(make3d(&L, 2, 2, 4, 3, 1), 0);
    CHECK_EQ(L.layer_stride, F.layer_stride);
    CHECK_EQ(L.size, F.size);
    CHECK_EQ(make3d(&F, 2, 2, 4, 1, 0), 0);
    CHECK_EQ(make3d(&L, 2, 2, 4, 1, 1), 0);
    CHECK_EQ(L.layer_stride, F.layer_stride);
    CHECK_EQ(L.size, F.size);
    /* the flag does nothing to 2-D */
    {
        agx_layout_in in;

        memset(&in, 0, sizeof in);
        in.dim = AGX_D11_DIM_TEX2D; in.w = 8; in.h = 8; in.depth = 4; in.mips = 2; in.samples = 1; in.fmt = agx_fmt_get(42); in.tiling = AGX_TILING_GPU;
        CHECK_EQ(agx_layout_make(&in, &F), 0);
        in.chain_all = 1;
        CHECK_EQ(agx_layout_make(&in, &L), 0);
        CHECK_EQ(L.layer_stride, F.layer_stride);
    }
}
