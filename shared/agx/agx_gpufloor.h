// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GPUFLOOR (RE-ANSWER-NATIVEPERF-Q3.md K1 / K4 / K6 / K7 / K8): the pure logic of the run-time GPU floor, the FA (wake ladder) override block and the
 * live idle-off decision. Header only, integer math, no OS call: the glue in core/agx_gpu.c does the memory and the cache maintenance, the host tests
 * (openboot-windows-drivers/tests/agxkmd_host/test_gpufloor.c) check the logic. Every knob defaults to 0 = nothing is written, so the default output is byte-identical (R8).
 *
 * K1  PerfFloorRt f (0..top): cfg+0xec = f * 100 = the fixed requester-9 demand ("deadline transfer"); GFX1 copies it to PB+0x22d0 on every requester-9 tick
 *     (F1:0x2d5c0, F1:0x2e550), no reload byte. Caps (cfg+0x9c, PerfTempC) still bound it. Unproven until T1: requester 9 may not be live with our init.
 * K6  one writer for the role-1 region line +0x680..+0x6bf: drop our copy, write the payload words, clean, THEN the reload word, clean. Never left dirty.
 * K7  FaIdleTol / FaTimerUs / FaFixed: the kext's FA override block at region +0x6a0..+0x6d0 (updateFABoostControllerOverride K:0x..bb8a88, GFX1
 *     F1:0x2d5d0-0x2d668). A shorter stage timer lets stage 0 expire between our per-job re-arms (the ladder re-arm fix), a higher idle tolerance lets it climb
 *     while the GPU is moderately busy.
 * K8  IdleOffLive: pwr_idle_off from the live cfg+0x30, not from the boot word (an ATTACH to a live firmware inherits its idle-off). */
#ifndef AGX_GPUFLOOR_H
#define AGX_GPUFLOOR_H

#include <stdint.h>
#include "agx_dvfs.h"

/* K1 */
static inline uint32_t agx_gf_floor_word(uint32_t f, uint32_t top)
{
    if (top == 0 || top > 15)
        top = 13;
    if (f == 0)
        return 0;
    return (f > top ? top : f) * 100u;
}

/* K8: the idle-off state the driver must believe. live_valid = the config block is mapped; enabled = IdleOffLive. */
static inline _Bool agx_gf_idle_from_live(_Bool enabled, _Bool word_idle_off, _Bool live_valid, uint32_t live_cfg30)
{
    if (!enabled || !live_valid)
        return word_idle_off;
    return live_cfg30 != 0;
}

/* K8: may the G window be read? idle_off = the state above; pb_valid = the power block is mapped; pb38 = PB+0x38 (0 = GPU off). Never a read with the GPU off. */
static inline _Bool agx_gf_regs_ok(_Bool idle_off, _Bool pb_valid, uint32_t pb38)
{
    if (!idle_off)
        return 1;
    return pb_valid && pb38 != 0;
}

/* K7: region (table 2 entry 14) offsets and the kext defaults (Q3 section 3.2). 0 of a knob = the default. */
#define AGX_GF_R_LINE        0x680u /* the 64-byte line GFX1 also writes (+0x680 perf reload, +0x6a0 FA reload) */
#define AGX_GF_R_SPAN        0x80u  /* GPUFLOOR-REVIEW: the FA block +0x6a0..+0x6d3 crosses into the next line (+0x6c0: step 1, timer 2, step 2, timer 3, step 3), so every sync covers both lines */
#define AGX_GF_R_FA_RELOAD   0x6a0u
#define AGX_GF_R_FA_ENABLE   0x6a4u
#define AGX_GF_R_FA_FIXED    0x6acu
#define AGX_GF_R_FA_IDLETOL  0x6b0u
#define AGX_GF_R_FA_TIMER(i) (0x6b4u + 8u * (i))
#define AGX_GF_R_FA_STEP(i)  (0x6b8u + 8u * (i))
#define AGX_GF_FA_TIMER_DEF  {8000u, 4000u, 2000u, 1000u}
#define AGX_GF_FA_STEP_DEF   {300u, 300u, 300u, 400u}
#define AGX_GF_FA_TOL_MAX    90u
#define AGX_GF_FA_TIMER_MIN  1000u  /* GPUFLOOR-REVIEW: the captured kext stage timers are 8000 / 4000 / 2000 / 1000 us; a knob value is clamped into that range (no sub-ms FA timer storm) */
#define AGX_GF_FA_TIMER_MAX  8000u

struct agx_gf_fa {
    uint32_t idle_tol;  /* 0 = the firmware default (10 %), 1..90 */
    uint32_t timer_us;  /* 0 = the defaults 8000 / 4000 / 2000 / 1000; else all four stage timers, clamped to 1000..8000 */
    uint32_t fixed;     /* 0 = computed; 1..top = fixed FA demand * 100 */
};

static inline _Bool agx_gf_fa_active(const struct agx_gf_fa *fa)
{
    return fa->idle_tol != 0 || fa->timer_us != 0 || fa->fixed != 0;
}

/* the payload words (everything but the reload word); r1 = the region base */
static inline void agx_gf_fa_fill(uint8_t *r1, const struct agx_gf_fa *fa, uint32_t top)
{
    static const uint32_t tdef[4] = AGX_GF_FA_TIMER_DEF, sdef[4] = AGX_GF_FA_STEP_DEF;
    uint32_t tol = fa->idle_tol > AGX_GF_FA_TOL_MAX ? AGX_GF_FA_TOL_MAX : fa->idle_tol;
    uint32_t tm = fa->timer_us == 0 ? 0 : fa->timer_us < AGX_GF_FA_TIMER_MIN ? AGX_GF_FA_TIMER_MIN : fa->timer_us > AGX_GF_FA_TIMER_MAX ? AGX_GF_FA_TIMER_MAX : fa->timer_us;
    unsigned i;

    agx_dvfs_put32(r1, AGX_GF_R_FA_ENABLE, 1);
    agx_dvfs_put32(r1, AGX_GF_R_FA_FIXED, agx_gf_floor_word(fa->fixed, top));
    agx_dvfs_put32(r1, AGX_GF_R_FA_IDLETOL, tol);
    for (i = 0; i < 4; i++) {
        agx_dvfs_put32(r1, AGX_GF_R_FA_TIMER(i), tm != 0 ? tm : tdef[i]);
        agx_dvfs_put32(r1, AGX_GF_R_FA_STEP(i), sdef[i]);
    }
}

/* K6: the one writer. sync(ctx, off, len) = clean + invalidate of the region bytes [off, off + len) (the glue's agx_dcache_clean). The order is the contract:
 * drop our copy, payload, clean, reload word, clean. The reload word is written once, last. */
struct agx_gf_mem {
    uint8_t *r1;
    void (*sync)(void *ctx, uint32_t off, uint32_t len);
    void *ctx;
};

static inline void agx_gf_fa_apply(const struct agx_gf_mem *m, const struct agx_gf_fa *fa, uint32_t top)
{
    m->sync(m->ctx, AGX_GF_R_LINE, AGX_GF_R_SPAN);
    agx_gf_fa_fill(m->r1, fa, top);
    m->sync(m->ctx, AGX_GF_R_LINE, AGX_GF_R_SPAN);
    agx_dvfs_put32(m->r1, AGX_GF_R_FA_RELOAD, 1);
    m->sync(m->ctx, AGX_GF_R_LINE, AGX_GF_R_SPAN);
}

/* K4: the words one probe line prints (all DRAM; the offsets are in agx_dvfs.h / agx_gpufloor.h) */
struct agx_gf_probe {
    uint32_t pb38, pb22cc, pb22d0, pb22c4, pb22b8, pb_bd4, pb_bd8, pb_c91, pb_fa_en, pb_fa_dem, pb_fa_xfer;
    uint32_t cfg_e8, cfg_ec, cfg_30, cfg_9c;
    uint32_t r680, r6a0;
};

#endif
