// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* CPUBURN.md: timings and output hashes of the UMD's CPU paths at the Wine tests' sizes (the memory-only resources: agx_tile_store / load, the per-level re-twiddle of a CPU upload
 * agx_gen1_tex_tw_level, the pattern fill of the CPU clears). Built twice by bench_cpupath.sh, against the old tree and the new one: the hash lines must be identical (byte-identical
 * output), the times are the before / after table. Without AGX_BENCH_NEWFILL the fill rows time the old memcpy-per-element loop; with it, agx_fill_pattern (only the new tree has it). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "agxumd_layout.h"
#include "agxumd_gen1.h"

static double now_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static uint64_t fnv(const uint8_t *p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;

    for (size_t i = 0; i < n; i++)
        h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

static uint32_t rs = 0x5eedu;
static void fill_rand(uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        rs = rs * 1103515245u + 12345u;
        p[i] = (uint8_t)(rs >> 16);
    }
}

static const uint32_t sizes[][2] = { {4, 4}, {16, 16}, {64, 64}, {200, 200}, {640, 480}, {129, 129}, {362, 362}, {17, 13} };
#define NSIZES (sizeof sizes / sizeof sizes[0])

static int reps_for(uint32_t w, uint32_t h) { uint64_t px = (uint64_t)w * h; return px >= 100000 ? 20 : px >= 10000 ? 200 : 2000; }

static void bench_tile(void)
{
    static const uint32_t fmts[] = { 61, 28, 10, 2, 71 };

    for (unsigned fi = 0; fi < sizeof fmts / sizeof fmts[0]; fi++)
        for (unsigned si = 0; si < NSIZES; si++) {
            agx_layout_in in;
            agx_layout L;
            const agx_fmt *f = agx_fmt_get(fmts[fi]);
            uint32_t w = sizes[si][0], h = sizes[si][1];

            memset(&in, 0, sizeof in);
            in.dim = AGX_D11_DIM_TEX2D; in.w = w; in.h = h; in.depth = 1; in.mips = 1; in.samples = 1; in.fmt = f; in.tiling = AGX_TILING_GPU;
            if (!f || agx_layout_make(&in, &L) != 0)
                continue;
            {
                const uint32_t bw = L.bw ? L.bw : 1u, bh = L.bh ? L.bh : 1u, pitch = (w + bw - 1) / bw * L.elem_B;
                const size_t lin_n = (size_t)pitch * ((h + bh - 1) / bh);
                uint8_t *lin = malloc(lin_n), *back = calloc(1, lin_n), *mem = calloc(1, L.size);
                const int reps = reps_for(w, h);
                double t0, t1, t2;

                fill_rand(lin, lin_n);
                t0 = now_ms();
                for (int r = 0; r < reps; r++)
                    agx_tile_store(&L, 0, 0, lin, pitch, 0, 0, w, h, mem);
                t1 = now_ms();
                for (int r = 0; r < reps; r++)
                    agx_tile_load(&L, 0, 0, back, pitch, 0, 0, w, h, mem);
                t2 = now_ms();
                printf("HASH tile fmt %u %ux%u store %016llx load %016llx\n", fmts[fi], w, h, (unsigned long long)fnv(mem, L.size), (unsigned long long)fnv(back, lin_n));
                printf("TIME tile fmt %u %ux%u store %.4f ms load %.4f ms\n", fmts[fi], w, h, (t1 - t0) / reps, (t2 - t1) / reps);
                free(lin); free(back); free(mem);
            }
        }
}

static void bench_tw(void)
{
    static const uint32_t fmts[] = { 61, 28, 10, 2, 71, 87 };

    for (unsigned fi = 0; fi < sizeof fmts / sizeof fmts[0]; fi++)
        for (unsigned si = 0; si < NSIZES; si++)
            for (uint32_t levels = 1; levels <= 3; levels += 2) {
                const agx_gen1_texfmt *tf = agx_gen1_tex_format(fmts[fi]);
                uint32_t w = sizes[si][0], h = sizes[si][1];

                if (!tf)
                    continue;
                {
                    const uint64_t lin_n = agx_gen1_tex_tw_offset(tf, w, h, levels), tw_n = agx_gen1_tex_tw_alloc(tf, w, h, levels) - lin_n;
                    uint8_t *lin = malloc(lin_n), *tw = calloc(1, tw_n);
                    const int reps = reps_for(w, h);
                    int rc = 0;
                    double t0, t1;

                    fill_rand(lin, lin_n);
                    t0 = now_ms();
                    for (int r = 0; r < reps; r++)
                        for (uint32_t lv = 0; lv < levels; lv++)
                            rc |= agx_gen1_tex_tw_level(tf, w, h, levels, lv, lin, tw);
                    t1 = now_ms();
                    printf("HASH tw fmt %u %ux%u levels %u rc %d %016llx\n", fmts[fi], w, h, levels, rc, (unsigned long long)fnv(tw, tw_n));
                    printf("TIME tw fmt %u %ux%u levels %u %.4f ms\n", fmts[fi], w, h, levels, (t1 - t0) / reps);
                    free(lin); free(tw);
                }
            }
}

/* the CPU clear of a memory-only texture (agx_d11_mem_fill) and of a linear UAV texture (run_uav_clear): rows of a 640x480 level, the rectangle the whole level and one inner rectangle */
static void bench_fill(void)
{
    static const uint32_t ebs[] = { 1, 2, 4, 8, 12, 16 };

    for (unsigned ei = 0; ei < sizeof ebs / sizeof ebs[0]; ei++)
        for (unsigned si = 0; si < NSIZES; si++)
            for (int sub = 0; sub < 2; sub++) {
                const uint32_t eb = ebs[ei], w = sizes[si][0], h = sizes[si][1], rowb = (w * eb + 63) / 64 * 64;
                const uint32_t l = sub ? w / 4 : 0, t = sub ? h / 4 : 0, r = sub ? w - w / 5 : w, b = sub ? h - h / 5 : h;
                uint8_t pat[16], *mem = calloc(1, (size_t)rowb * h);
                const int reps = reps_for(w, h);
                double t0, t1;

                fill_rand(pat, sizeof pat);
                fill_rand(mem, (size_t)rowb * h);
                t0 = now_ms();
                for (int k = 0; k < reps; k++) {
#ifdef AGX_BENCH_NEWFILL
                    if (l < r && t < b) {
                        uint8_t *first = mem + (uint64_t)t * rowb + (uint64_t)l * eb;

                        agx_fill_pattern(first, (uint64_t)(r - l) * eb, pat, eb);
                        for (uint32_t y = t + 1; y < b; y++)
                            memcpy(mem + (uint64_t)y * rowb + (uint64_t)l * eb, first, (size_t)(r - l) * eb);
                    }
#else
                    for (uint32_t y = t; y < b; y++)
                        for (uint32_t x = l; x < r; x++)
                            memcpy(mem + (uint64_t)y * rowb + (uint64_t)x * eb, pat, eb);
#endif
                }
                t1 = now_ms();
                printf("HASH fill eb %u %ux%u sub %d %016llx\n", eb, w, h, sub, (unsigned long long)fnv(mem, (size_t)rowb * h));
                printf("TIME fill eb %u %ux%u sub %d %.4f ms\n", eb, w, h, sub, (t1 - t0) / reps);
                free(mem);
            }
    /* run_uav_clear's fill_pattern: a span that is not a whole number of elements keeps its tail bytes */
    for (uint32_t eb = 1; eb <= 16; eb++)
        for (uint32_t n = 0; n < 70; n++) {
            uint8_t pat[16], mem[80];

            fill_rand(pat, sizeof pat);
            memset(mem, 0xa5, sizeof mem);
#ifdef AGX_BENCH_NEWFILL
            agx_fill_pattern(mem, n, pat, eb);
#else
            for (uint64_t i = 0; i + eb <= n; i += eb)
                memcpy(mem + i, pat, eb);
#endif
            printf("HASH span eb %u n %u %016llx\n", eb, n, (unsigned long long)fnv(mem, sizeof mem));
        }
}

int main(void)
{
    bench_tile();
    bench_tw();
    bench_fill();
    return 0;
}
