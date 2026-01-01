// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GG2C2: agx_tile_store / agx_tile_load (port of Mesa ail_tile / ail_detile) against
 *  - an independent per-element model of the layout (tile index and Morton offset by division, no incremental walk),
 *  - store -> load round trips for 21 shapes x 6 formats (1, 2, 4, 8, 16 byte elements and a BC block), mips and arrays included, whole levels and random sub-rectangles,
 *  - "a store touches only its own level", exact-size allocations under ASan,
 *  - the captured tiled images of the M5 (macOS, scenes2 of agxcap-m5-2026-11-20: c2_tmip_read 32x32 x6 levels, c2_tarr_read_cpu, c2_tcube_read, c2_tcpu_*): the CPU fill pattern of the
 *    scene run through agx_tile_store equals the dumped GPU allocation byte for byte (data/gg2c2, one file per scene) and agx_tile_load of the capture gives the pattern back,
 *  - the speed of a 2048 x 2048 RGBA8 store (asserted only in the -O2 build without sanitizers: make tile_perf). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "agx_test.h"
#include "agxumd_layout.h"

static uint32_t rng_state = 0x2c2c2c2cu;
static uint32_t rnd(void) { rng_state = rng_state * 1103515245u + 12345u; return rng_state >> 8; }

static uint32_t minify(uint32_t v, uint32_t l) { v >>= l; return v ? v : 1u; }
static uint32_t nblk(uint32_t px, uint32_t b) { return (px + b - 1) / b; }

static int make(agx_layout *L, uint32_t dim, uint32_t w, uint32_t h, uint32_t depth, uint32_t mips, const agx_fmt *f, uint32_t tiling)
{
    agx_layout_in in;

    memset(&in, 0, sizeof in);
    in.dim = dim; in.w = w; in.h = h; in.depth = depth; in.mips = mips; in.samples = 1; in.fmt = f; in.tiling = tiling;
    return agx_layout_make(&in, L);
}

static const uint32_t fmts[6] = { 61, 49, 28, 10, 2, 71 };   /* R8, R16 (2 B), RGBA8, RGBA16F, RGBA32F, BC1 (8 B blocks) */

static const struct { uint32_t w, h, layers, mips; } shapes[21] = {
    { 1, 1, 1, 1 },   { 1, 1, 1, 1 },    { 3, 5, 1, 1 },   { 7, 1, 1, 3 },    { 1, 9, 1, 4 },   { 16, 16, 1, 5 },  { 17, 13, 1, 1 },
    { 32, 32, 1, 6 }, { 33, 31, 1, 6 },  { 64, 64, 1, 7 }, { 65, 65, 1, 3 },  { 100, 60, 1, 7 }, { 127, 129, 1, 8 },
    { 128, 128, 1, 8 }, { 255, 3, 1, 8 }, { 300, 16, 1, 9 }, { 8, 8, 4, 1 },   { 32, 32, 5, 3 }, { 129, 513, 1, 9 }, { 2049, 1, 1, 8 },
    { 513, 70, 2, 4 },
};

/* the independent model: offset of element (x, y) of (level, layer), from the layout's tile and stride, by division */
static uint64_t model_off(const agx_layout *L, uint32_t level, uint32_t layer, uint32_t x, uint32_t y)
{
    uint32_t tw = L->tile_w[level], th = L->tile_h[level], E = L->elem_B;
    uint32_t tpr = (L->row_bytes[level] / E + tw - 1) / tw;
    uint32_t xi = x % tw, yi = y % th, m = 0;
    uint64_t tile = (uint64_t)(y / th) * tpr + x / tw;

    /* Z-order: bit i of x goes to position 2i, bit i of y to 2i + 1, for a square tile; the max tiles are 2:1 (w = 2h): the extra top x bit goes to bit 2 * log2(th) */
    {
        uint32_t pos = 0, xb = 0, yb = 0;

        while ((1u << xb) < tw || (1u << yb) < th) {
            if ((1u << xb) < tw) { m |= ((xi >> xb) & 1u) << pos; pos++; xb++; }
            if ((1u << yb) < th) { m |= ((yi >> yb) & 1u) << pos; pos++; yb++; }
        }
    }
    return agx_layout_sub_off(L, level, layer, 0) + (tile * tw * th + m) * E;
}

static void fill_rand(uint8_t *p, size_t n) { for (size_t i = 0; i < n; i++) p[i] = (uint8_t)rnd(); }

TEST(tile_matches_the_model_and_round_trips_21_shapes_x_6_formats)
{
    unsigned n_rt = 0, n_model = 0;

    for (unsigned si = 0; si < 21; si++) {
        for (unsigned fi = 0; fi < 6; fi++) {
            const agx_fmt *f = agx_fmt_get(fmts[fi]);
            agx_layout L;
            uint8_t *mem, *shadow;
            uint32_t E;

            CHECK(f != NULL);
            /* the shape's mips are limited to the chain that exists (a level is at least 1 texel); BC levels below 4 texels stay one block */
            CHECK_EQ(make(&L, AGX_D11_DIM_TEX2D, shapes[si].w, shapes[si].h, shapes[si].layers, shapes[si].mips, f, AGX_TILING_GPU), 0);
            E = L.elem_B;
            CHECK_EQ(E, f->bytes);
            mem = malloc(L.size);               /* exactly the allocation: ASan sees any write past it */
            shadow = malloc(L.size);
            CHECK(mem && shadow);
            memset(mem, 0xcd, L.size);
            memset(shadow, 0xcd, L.size);
            for (uint32_t l = 0; l < L.levels; l++) {
                uint32_t lw = minify(shapes[si].w, l), lh = minify(shapes[si].h, l);
                uint32_t nx = nblk(lw, f->bw), ny = nblk(lh, f->bh);
                size_t pitch = (size_t)nx * E + (l & 1 ? 5 : 0);   /* a pitch with slack on odd levels */
                uint8_t *src = malloc(pitch * ny), *back = malloc(pitch * ny);

                for (uint32_t z = 0; z < L.layers; z++) {
                    memset(back, 0, pitch * ny);
                    fill_rand(src, pitch * ny);
                    agx_tile_store(&L, l, z, src, (uint32_t)pitch, 0, 0, lw, lh, mem);
                    for (uint32_t y = 0; y < ny; y++)
                        for (uint32_t x = 0; x < nx; x++)
                            memcpy(shadow + model_off(&L, l, z, x, y), src + y * pitch + (size_t)x * E, E);
                    n_model++;
                    /* the level is intact straight after the store, even though other levels / layers follow */
                    agx_tile_load(&L, l, z, back, (uint32_t)pitch, 0, 0, lw, lh, mem);
                    for (uint32_t y = 0; y < ny; y++)
                        CHECK_MEM(back + y * pitch, src + y * pitch, (size_t)nx * E);
                    n_rt++;
                }
                free(src);
                free(back);
            }
            CHECK_MEM(mem, shadow, L.size);     /* the CPU result equals the model everywhere (padding stays 0xcd) */
            free(mem);
            free(shadow);
        }
    }
    CHECK_EQ(n_rt, n_model);
    printf("tile round trips: %u (level, layer) images over 126 shapes x formats\n", n_rt);
    CHECK(n_rt >= 126);
}

TEST(tile_all_levels_and_layers_survive_each_other)
{
    for (unsigned si = 0; si < 21; si++) {
        for (unsigned fi = 0; fi < 6; fi++) {
            const agx_fmt *f = agx_fmt_get(fmts[fi]);
            agx_layout L;
            uint8_t *mem;
            uint8_t *img[AGX_LAYOUT_MAX_LEVELS][8];
            uint32_t layers;

            CHECK_EQ(make(&L, AGX_D11_DIM_TEX2D, shapes[si].w, shapes[si].h, shapes[si].layers, shapes[si].mips, f, AGX_TILING_GPU), 0);
            layers = L.layers < 8 ? L.layers : 8;
            mem = calloc(1, L.size);
            for (uint32_t l = 0; l < L.levels; l++)
                for (uint32_t z = 0; z < layers; z++) {
                    uint32_t nx = nblk(minify(shapes[si].w, l), f->bw), ny = nblk(minify(shapes[si].h, l), f->bh);

                    img[l][z] = malloc((size_t)nx * ny * L.elem_B);
                    fill_rand(img[l][z], (size_t)nx * ny * L.elem_B);
                    agx_tile_store(&L, l, z, img[l][z], nx * L.elem_B, 0, 0, minify(shapes[si].w, l), minify(shapes[si].h, l), mem);
                }
            for (uint32_t l = 0; l < L.levels; l++)
                for (uint32_t z = 0; z < layers; z++) {
                    uint32_t nx = nblk(minify(shapes[si].w, l), f->bw), ny = nblk(minify(shapes[si].h, l), f->bh);
                    uint8_t *back = malloc((size_t)nx * ny * L.elem_B);

                    agx_tile_load(&L, l, z, back, nx * L.elem_B, 0, 0, minify(shapes[si].w, l), minify(shapes[si].h, l), mem);
                    CHECK_MEM(back, img[l][z], (size_t)nx * ny * L.elem_B);
                    free(back);
                    free(img[l][z]);
                }
            free(mem);
        }
    }
}

TEST(tile_a_store_touches_only_its_own_level)
{
    for (unsigned si = 0; si < 21; si++) {
        const agx_fmt *f = agx_fmt_get(28);
        agx_layout L;

        CHECK_EQ(make(&L, AGX_D11_DIM_TEX2D, shapes[si].w, shapes[si].h, shapes[si].layers, shapes[si].mips, f, AGX_TILING_GPU), 0);
        for (uint32_t l = 0; l < L.levels; l++) {
            uint32_t lw = minify(shapes[si].w, l), lh = minify(shapes[si].h, l);
            uint32_t z = L.layers - 1;
            uint8_t *mem = malloc(L.size), *src = malloc((size_t)lw * lh * 4);
            uint64_t lo = agx_layout_sub_off(&L, l, z, 0), hi = L.level_off[l + 1] + (uint64_t)z * L.layer_stride;

            memset(mem, 0xa5, L.size);
            memset(src, 0x5a, (size_t)lw * lh * 4);
            agx_tile_store(&L, l, z, src, lw * 4, 0, 0, lw, lh, mem);
            for (uint64_t o = 0; o < L.size; o++)
                if (o < lo || o >= hi) {
                    if (mem[o] != 0xa5) {
                        CHECK(o >= lo && o < hi);   /* fail with the offset in the message of the first violation */
                        break;
                    }
                }
            free(mem);
            free(src);
        }
    }
}

TEST(tile_any_sub_rectangle_equals_the_whole_image_edit)
{
    for (unsigned it = 0; it < 300; it++) {
        const agx_fmt *f = agx_fmt_get(fmts[rnd() % 6]);
        uint32_t w = 1 + rnd() % 200, h = 1 + rnd() % 200, mips = 1 + rnd() % 5, l, lw, lh, nx, ny, bx, by, bw, bh, rw, rh;
        agx_layout L;
        uint8_t *mem, *full, *patch, *expect, *rb;
        uint32_t E;

        CHECK_EQ(make(&L, AGX_D11_DIM_TEX2D, w, h, 1, mips, f, AGX_TILING_GPU), 0);
        E = L.elem_B;
        l = rnd() % L.levels;
        lw = minify(w, l); lh = minify(h, l);
        nx = nblk(lw, f->bw); ny = nblk(lh, f->bh);
        mem = calloc(1, L.size);
        full = malloc((size_t)nx * ny * E);
        expect = malloc((size_t)nx * ny * E);
        fill_rand(full, (size_t)nx * ny * E);
        memcpy(expect, full, (size_t)nx * ny * E);
        agx_tile_store(&L, l, 0, full, nx * E, 0, 0, lw, lh, mem);
        /* a random block-aligned rectangle (texels; D3D11 requires block alignment for BC) */
        bx = rnd() % nx; by = rnd() % ny;
        rw = 1 + rnd() % (nx - bx); rh = 1 + rnd() % (ny - by);
        bw = rw; bh = rh;
        patch = malloc((size_t)bw * bh * E + 16);
        fill_rand(patch, (size_t)bw * bh * E);
        agx_tile_store(&L, l, 0, patch, bw * E, bx * f->bw, by * f->bh, bw * f->bw, bh * f->bh, mem);
        for (uint32_t y = 0; y < bh; y++)
            memcpy(expect + ((size_t)(by + y) * nx + bx) * E, patch + (size_t)y * bw * E, (size_t)bw * E);
        rb = malloc((size_t)nx * ny * E);
        agx_tile_load(&L, l, 0, rb, nx * E, 0, 0, lw, lh, mem);
        CHECK_MEM(rb, expect, (size_t)nx * ny * E);
        /* and the sub-rectangle read straight back */
        memset(patch, 0, (size_t)bw * bh * E);
        agx_tile_load(&L, l, 0, patch, bw * E, bx * f->bw, by * f->bh, bw * f->bw, bh * f->bh, mem);
        for (uint32_t y = 0; y < bh; y++)
            CHECK_MEM(patch + (size_t)y * bw * E, expect + ((size_t)(by + y) * nx + bx) * E, (size_t)bw * E);
        free(mem); free(full); free(patch); free(expect); free(rb);
    }
}

TEST(tile_linear_layout_and_wide_elements)
{
    /* LINEAR (memory-only form): row copy at the level's pitch; 3-D slice z */
    agx_layout L;
    uint8_t *mem, src[4 * 5 * 4], back[4 * 5 * 4];

    CHECK_EQ(make(&L, AGX_D11_DIM_TEX3D, 5, 4, 3, 2, agx_fmt_get(28), AGX_TILING_LINEAR), 0);
    mem = calloc(1, L.size);
    fill_rand(src, sizeof src);
    agx_tile_store(&L, 1, 0, src, 8, 0, 0, 2, 2, mem);        /* level 1 is 2x2x1 */
    agx_tile_store(&L, 0, 2, src, 20, 0, 0, 5, 4, mem);
    agx_tile_load(&L, 0, 2, back, 20, 0, 0, 5, 4, mem);
    CHECK_MEM(back, src, sizeof src);
    CHECK_MEM(mem + agx_layout_sub_off(&L, 0, 0, 2), src, 20);
    free(mem);
    /* 32-byte elements (MSAA x2 of RGBA32F): the generic path */
    {
        agx_layout_in in;
        uint8_t *m2, *s2, *b2;

        memset(&in, 0, sizeof in);
        in.dim = AGX_D11_DIM_TEX2D; in.w = 20; in.h = 12; in.depth = 1; in.mips = 1; in.samples = 2; in.fmt = agx_fmt_get(2); in.tiling = AGX_TILING_GPU;
        CHECK_EQ(agx_layout_make(&in, &L), 0);
        CHECK_EQ(L.elem_B, 32);
        m2 = calloc(1, L.size); s2 = malloc(20 * 12 * 32); b2 = malloc(20 * 12 * 32);
        fill_rand(s2, 20 * 12 * 32);
        agx_tile_store(&L, 0, 0, s2, 20 * 32, 0, 0, 20, 12, m2);
        agx_tile_load(&L, 0, 0, b2, 20 * 32, 0, 0, 20, 12, m2);
        CHECK_MEM(b2, s2, 20 * 12 * 32);
        free(m2); free(s2); free(b2);
    }
}

/* ---- the capture check ---- */

static uint32_t hash32(uint32_t x) { x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16; return x; }

static uint16_t f2h(float v)    /* IEEE binary16, round to nearest even, normal range and zero (the scene's values are k / 255 in [0, 1]) */
{
    union { float f; uint32_t u; } c;
    uint32_t m, e;

    c.f = v;
    if ((c.u & 0x7fffffffu) == 0)
        return 0;
    e = ((c.u >> 23) & 0xff) - 127 + 15;
    m = c.u & 0x7fffff;
    {
        uint32_t h = (e << 10) | (m >> 13), rem = m & 0x1fff;

        if (rem > 0x1000 || (rem == 0x1000 && (h & 1)))
            h++;
        return (uint16_t)h;
    }
}

/* tx_pattern of obcap_common2.h: kind 0 = hash bytes, 1 = half floats, 2 = floats */
static void cap_pattern(int kind, uint8_t *p, size_t n, uint32_t l, uint32_t s)
{
    if (kind == 1) {
        for (size_t k = 0; k < n / 2; k++) {
            uint16_t h = f2h((float)((k * 37 + l * 11 + s * 5) % 256) / 255.0f);

            memcpy(p + 2 * k, &h, 2);
        }
    } else if (kind == 2) {
        for (size_t k = 0; k < n / 4; k++) {
            float v = (float)((k * 37 + l * 11 + s * 5) % 256) / 255.0f;

            memcpy(p + 4 * k, &v, 4);
        }
    } else {
        for (size_t k = 0; k < n; k++)
            p[k] = (uint8_t)hash32((uint32_t)k + l * 977u + s * 131u + 7u);
    }
}

static const struct { const char *scene, *file; uint32_t dxgi, w, h, levels, layers; int kind; } caps[] = {
    { "c2_tmip_read", "c2_tmip_read.bin", 28, 32, 32, 6, 1, 0 },             /* 0x1680 bytes: levels at 0 / 0x1000 / 0x1400 / 0x1500 / 0x1580 / 0x1600 (#1201) */
    { "c2_tarr_read_cpu", "c2_tarr_read_cpu.bin", 28, 8, 8, 1, 4, 0 },      /* slice stride 0x100 (#1200) */
    { "c2_tcube_read", "c2_tcube_read.bin", 28, 8, 8, 1, 6, 0 },
    { "c2_tcpu_rgba8_17x13", "c2_tcpu_rgba8_17x13.bin", 28, 17, 13, 1, 1, 0 },   /* npot, two 16x16 tiles */
    { "c2_tcpu_r8", "c2_tcpu_r8.bin", 61, 16, 16, 1, 1, 0 },                  /* 1-byte elements */
    { "c2_tcpu_r16u", "c2_tcpu_r16u.bin", 57, 16, 16, 1, 1, 0 },              /* 2-byte */
    { "c2_tcpu_r32f", "c2_tcpu_r32f.bin", 41, 16, 16, 1, 1, 2 },              /* 4-byte */
    { "c2_tcpu_rgba16f", "c2_tcpu_rgba16f.bin", 10, 16, 16, 1, 1, 1 },        /* 8-byte */
    { "c2_tcpu_rgba32f", "c2_tcpu_rgba32f.bin", 2, 16, 16, 1, 1, 2 },         /* 16-byte */
    { "c2_tcpu_rgba8", "c2_tcpu_rgba8.bin", 28, 16, 16, 1, 1, 0 },
    { "c2_tcpu_rgba8_64", "c2_tcpu_rgba8_64.bin", 28, 64, 64, 1, 1, 0 },      /* one full 64x64 max tile */
};

static uint8_t *read_file(const char *name, size_t *n)
{
    char path[256];
    FILE *fp;
    uint8_t *b;

    snprintf(path, sizeof path, "data/gg2c2/%s", name);
    fp = fopen(path, "rb");
    if (!fp)
        return NULL;
    fseek(fp, 0, SEEK_END);
    *n = (size_t)ftell(fp);
    fseek(fp, 0, SEEK_SET);
    b = malloc(*n);
    if (fread(b, 1, *n, fp) != *n) {
        free(b);
        b = NULL;
    }
    fclose(fp);
    return b;
}

TEST(tile_equals_the_captured_gpu_images)
{
    unsigned checked = 0;

    for (unsigned ci = 0; ci < sizeof caps / sizeof caps[0]; ci++) {
        size_t cn;
        uint8_t *cap = read_file(caps[ci].file, &cn), *mem;
        const agx_fmt *f = agx_fmt_get(caps[ci].dxgi);
        agx_layout L;

        if (!cap) {
            printf("capture %s absent (data/gg2c2/%s)\n", caps[ci].scene, caps[ci].file);
            continue;
        }
        CHECK(f != NULL);
        CHECK_EQ(make(&L, AGX_D11_DIM_TEX2D, caps[ci].w, caps[ci].h, caps[ci].layers, caps[ci].levels, f, AGX_TILING_GPU), 0);
        /* the capture holds the allocation as the GPU has it: up to the end of the last level of the last layer */
        CHECK_EQ(cn, (L.layers - 1) * L.layer_stride + L.level_off[L.levels]);
        mem = malloc(L.size);
        memset(mem, 0, L.size);
        for (uint32_t l = 0; l < L.levels; l++)
            for (uint32_t z = 0; z < L.layers; z++) {
                uint32_t lw = minify(caps[ci].w, l), lh = minify(caps[ci].h, l);
                size_t n = (size_t)lw * lh * f->bytes;
                uint8_t *src = malloc(n), *back = malloc(n);

                cap_pattern(caps[ci].kind, src, n, l, z);
                agx_tile_store(&L, l, z, src, lw * f->bytes, 0, 0, lw, lh, mem);
                memset(back, 0xee, n);
                agx_tile_load(&L, l, z, back, lw * f->bytes, 0, 0, lw, lh, cap);   /* detile the CAPTURE: the pattern comes back */
                CHECK_MEM(back, src, n);
                free(src);
                free(back);
            }
        CHECK_MEM(mem, cap, cn);                /* tile the pattern: the captured bytes, including the padding the CPU fill leaves at 0 */
        checked++;
        free(mem);
        free(cap);
    }
    if (!checked)
        agx_skip("no capture file in data/gg2c2");
}

/* ---- speed ---- */

static double now_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

TEST(tile_2048x2048_rgba8_speed)
{
    agx_layout L;
    uint8_t *mem, *src;
    double t0, t1, t2;
    const size_t n = 2048u * 2048u * 4u;

    CHECK_EQ(make(&L, AGX_D11_DIM_TEX2D, 2048, 2048, 1, 1, agx_fmt_get(28), AGX_TILING_GPU), 0);
    mem = malloc(L.size);
    src = malloc(n);
    fill_rand(src, n);
    memset(mem, 0, L.size);
    agx_tile_store(&L, 0, 0, src, 2048 * 4, 0, 0, 2048, 2048, mem);   /* warm the pages */
    t0 = now_ms();
    agx_tile_store(&L, 0, 0, src, 2048 * 4, 0, 0, 2048, 2048, mem);
    t1 = now_ms();
    memset(src, 0, n);
    agx_tile_load(&L, 0, 0, src, 2048 * 4, 0, 0, 2048, 2048, mem);
    t2 = now_ms();
    printf("tile 2048x2048 RGBA8: store %.2f ms, load %.2f ms (%s)\n", t1 - t0, t2 - t1,
#ifdef AGX_TILE_PERF
           "-O2, no sanitizer"
#else
           "sanitizer build, not a measurement"
#endif
    );
#ifdef AGX_TILE_PERF
    CHECK(t1 - t0 < 50.0);
    CHECK(t2 - t1 < 50.0);
#endif
    free(mem);
    free(src);
}
