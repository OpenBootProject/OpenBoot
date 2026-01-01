// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* PERFCPU.md: host timing of the D3D11 per-draw DDI path (agx_d11_draw -> agx_d11_predraw -> agx_flist_draw) at N draws between flushes, the way a game issues them
 * (optional per-draw constant buffer update).  Test tooling: built by bench_d11draw.sh, run as `bench_d11draw [draws] [reps] [cb]`.  The HASH line is an FNV of the recorded op stream
 * (kind + first words) and must not change across an optimisation. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <time.h>
#include "d11_t3_fx.h"
#include "agxumd_gg.h"
#ifdef BENCH_SAMPLE
#include "bench_sampler.h"
#endif

static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static int cmpd(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }

TEST(bench_d11_draws)
{
    const char *e;
    int draws = (e = getenv("BENCH_DRAWS")) ? atoi(e) : 10000, reps = (e = getenv("BENCH_REPS")) ? atoi(e) : 20, r;
    double *t = (double *)calloc((size_t)reps, sizeof *t), *tf = (double *)calloc((size_t)reps, sizeof *tf);
    uint64_t h = 0xcbf29ce484222325ull;
    fx x;
    agx_d11_sobj il;
    agx_front_elem el[1];
    uint32_t stride = 16, off = 0;
    agx_d11_res *vb, *rs[1];

    /* agx_test_main pins the hardware-kept UMD switches to 0; the bench runs the production defaults of agxumd_kmt.h AGXUMD_DEF_* (an explicit environment value still wins) */
    setenv("AGXUMD_GENFAST", "15", 1); setenv("AGXUMD_POOLMAP", "3", 1); setenv("AGXUMD_GENARENA", "1", 1); setenv("AGXUMD_CODESAME", "1", 1); setenv("AGXUMD_CLEARHIST", "7", 1);
    setenv("AGXUMD_RENDERSCOPE", "1", 1); setenv("AGXUMD_COMPUTESCOPE", "1", 1); setenv("AGXUMD_RENDERDEFER", "1", 1); setenv("AGXUMD_BUSY", "1", 1);
    if (getenv("BENCH_GGADD"))                 /* BENCH_GGADD=0x...: bits added to the current default mask (by number from agxumd_gg.h names: pass DRAWSCAN=1 for AGX_GG_DRAWSCAN) */
        agx_gg_set(agx_gg_bits() | strtoull(getenv("BENCH_GGADD"), NULL, 0));
    printf("gg mask %llx\n", (unsigned long long)agx_gg_bits());
    fx_open(&x);
#ifdef BENCH_SAMPLE
    bench_sampler_start();
#endif
    (void)fx_bind_basic(&x, 1280, 720);
    memset(el, 0, sizeof el);
    el[0].format = DXGI_R32G32F;
    CHECK_EQ(agx_d11_il_create(x.s, el, 1, &il), 0);
    agx_d11_set_il(x.c, &il);
    vb = mkres(&x, 1, 1, 0, 4096);
    rs[0] = vb;
    agx_d11_set_vbs(x.c, 0, 1, rs, &stride, &off);
    for (r = 0; r < reps; r++) {
        double t0 = now_ms(), t1;
        int i;

        for (i = 0; i < draws; i++)
            agx_d11_draw(x.c, 3, 1, 0, 0);
        t1 = now_ms();
        t[r] = t1 - t0;
        if (r == 0) {
            unsigned n = count_ops(&x.c->list, AGX_OP_DRAW);
            h = (h ^ n) * 0x100000001b3ull;
            h = (h ^ x.c->list.cl.count) * 0x100000001b3ull;
            {   /* the whole recorded op stream, raw (push() zeroes each op, so the padding is deterministic): must be equal with and without a speed-up bit */
                const uint8_t *b = (const uint8_t *)x.c->list.cl.ops;
                const size_t nb = (size_t)x.c->list.cl.count * sizeof x.c->list.cl.ops[0];
                uint64_t h2 = 0xcbf29ce484222325ull;

                for (size_t q = 0; q < nb; q++)
                    h2 = (h2 ^ b[q]) * 0x100000001b3ull;
                h = (h ^ h2) * 0x100000001b3ull;
            }
            printf("recorded draws %u, ops %u\n", n, (unsigned)x.c->list.cl.count);
        }
        agx_d11_flush(x.c, AGX_D11_FR_PRESENT);
        tf[r] = now_ms() - t1;
    }
    qsort(t, (size_t)reps, sizeof *t, cmpd);
    qsort(tf, (size_t)reps, sizeof *tf, cmpd);
    printf("HASH %016llx\nTIME draws %d: record median %.3f ms (%.0f ns/draw), min %.3f; flush median %.3f ms\n", (unsigned long long)h, draws, t[reps / 2], t[reps / 2] * 1e6 / draws, t[0], tf[reps / 2]);
#ifdef BENCH_SAMPLE
    bench_sampler_dump(getenv("BENCH_PCS") ? getenv("BENCH_PCS") : "pcs.txt");
#endif
    fx_close(&x);
}
