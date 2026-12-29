/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The GPU's service and wait loops (S4 of the driver-night refactor), moved byte for byte from the EL2 monitor (openboot/src/agx_fwboot.c: poll_rtkit,
 * drain_both, pump, dm_done, nop_done, gpu_regs_ok) so the monitor and the Windows driver run the same code. */
#include "agx_gpu.h"
#include "agx_secnext.h"
#include "agx_bank1.h"

agx_status agx_gpu_poll_rtkit(struct agx_gpu *g, uint32_t *ev)
{
    uint32_t e1 = 0;
    agx_status st = agx_rtkit_poll(&g->dev, ev);

    if (g->bu.fw1 != NULL && g->fw1.stage) {
        agx_status st1 = agx_rtkit_poll(&g->fw1.dev, &e1);

        *ev += e1;
        if (st == AGX_OK)
            st = st1;
    }
    return st;
}

unsigned agx_gpu_drain_both(struct agx_gpu *g)
{
    if (g->fwr1.bound)
        (void)agx_fwring_drain(&g->fwr1, g->dev.os);
    return agx_fwring_drain(&g->fwr, g->dev.os);
}

_Bool agx_gpu_dm_done(struct agx_gpu *g)
{
    return agx_ksm_queue_setup_done(&g->chans, &g->ksm);
}

_Bool agx_gpu_nop_done(struct agx_gpu *g)
{
    return agx_ksm_nop_done(&g->ksm, g->nop_v);
}

_Bool agx_gpu_regs_ok(struct agx_gpu *g)
{
    const uint8_t *pb;

    if (!g->fw.params.pwr_idle_off)
        return 1;
    if (g->fw.res[AGX_FWRES_T1].va == NULL)
        return 0;
    pb = (const uint8_t *)g->fw.res[AGX_FWRES_T1].va + g->fw.t1_off[AGX_FWINIT_T1_HW];
    agx_dcache_clean(g->dev.os, pb, 0x40);
    return agx_dvfs_get32(pb, AGX_DVFS_PB_CUR) != 0;
}

/* Task Manager telemetry: the firmware's current GPU perf state (power block PB+0x38, 0 = off). Read only, a few bytes of DRAM, no GPU register. Returns 1 and the state, 0 when the power block is not mapped
 * (device not started / stub start). The state is the firmware's own word: [H] that GFX1 keeps it current when it does not run the power control (pwr_idle_off clear): then it is the value last written. */
_Bool agx_gpu_perf_state(struct agx_gpu *g, uint32_t *state)
{
    const uint8_t *pb;

    if (g->fw.res[AGX_FWRES_T1].va == NULL)
        return 0;
    pb = (const uint8_t *)g->fw.res[AGX_FWRES_T1].va + g->fw.t1_off[AGX_FWINIT_T1_HW];
    agx_dcache_clean(g->dev.os, pb, 0x40);
    *state = agx_dvfs_get32(pb, AGX_DVFS_PB_CUR);
    return 1;
}

/* PERF.md section 10: the perf read-out. Only the cache lines of the words read are dropped (a whole-block clean per job would be 75 KiB) */
static const uint32_t perf_pb_lines[] = {0x000u, 0x040u, 0x080u, AGX_DVFS_PB_UTIL_FILT & ~63u, AGX_DVFS_PB_UTIL_OUT & ~63u, AGX_DVFS_PB_FLOOR & ~63u, AGX_DVFS_PB_UTIL_IN & ~63u};

_Bool agx_gpu_perf_sample(struct agx_gpu *g, struct agx_perf_sample *s, int hw)
{
    const uint8_t *pb, *cfg;
    unsigned i;

    if (g->fw.res[AGX_FWRES_T1].va == NULL)
        return 0;
    pb = (const uint8_t *)g->fw.res[AGX_FWRES_T1].va + g->fw.t1_off[AGX_FWINIT_T1_HW];
    cfg = (const uint8_t *)g->fw.res[AGX_FWRES_CFG].va;
    for (i = 0; i < sizeof perf_pb_lines / sizeof perf_pb_lines[0]; i++)
        agx_dcache_clean(g->dev.os, pb + perf_pb_lines[i], 64);
    if (cfg != NULL)
        agx_dcache_clean(g->dev.os, cfg + (AGX_DVFS_CFG_CAP & ~63u), 64);
    agx_perfmon_read(pb, cfg, s);
    if (hw && s->cur != 0 && g->dev.gfx_base != 0) { /* only while GFX1 holds the GPU on: a read of a powered-down block can stall the core (dvfs-auto-report 2) */
        s->hw_state = agx_rd32(g->dev.os, g->dev.gfx_base + AGX_PERFMON_G_PSTATE) & 0x1fu;
        s->hw_afr = agx_rd32(g->dev.os, g->dev.gfx_base + AGX_PERFMON_G_AFR) & 0x1fu;
    }
    return 1;
}

_Bool agx_gpu_perf_trace(struct agx_gpu *g, struct agx_ptr_sample *s)
{
    const uint8_t *pb, *cfg;
    unsigned i;

    if (g->fw.res[AGX_FWRES_T1].va == NULL || g->fw.res[AGX_FWRES_CFG].va == NULL)
        return 0;
    pb = (const uint8_t *)g->fw.res[AGX_FWRES_T1].va + g->fw.t1_off[AGX_FWINIT_T1_HW];
    cfg = (const uint8_t *)g->fw.res[AGX_FWRES_CFG].va;
    for (i = 0; i < AGX_PTR_PB_N; i++) { /* one line each (the words are spread over the block); a line read twice costs nothing */
        agx_dcache_clean(g->dev.os, pb + (agx_ptr_pb_off[i] & ~63u), 64);
        s->pb[i] = agx_dvfs_get32(pb, agx_ptr_pb_off[i]);
    }
    agx_dcache_clean(g->dev.os, pb + (AGX_DVFS_PB_RES & ~63u), 128);
    for (i = 0; i < AGX_PTR_RES_N; i++)
        s->res[i] = agx_dvfs_get32(pb, AGX_DVFS_PB_RES + 4u * i);
    for (i = 0; i < AGX_PTR_X_N; i++) {
        agx_dcache_clean(g->dev.os, pb + (agx_ptr_x_off[i] & ~63u), 64);
        s->x[i] = agx_dvfs_get32(pb, agx_ptr_x_off[i]);
    }
    agx_dcache_clean(g->dev.os, cfg + 0x080u, 64);
    for (i = 0; i < AGX_PTR_CFG_N; i++)
        s->cfg[i] = agx_dvfs_get32(cfg, agx_ptr_cfg_off[i]);
    for (i = 0; i < AGX_PTR_HW_N; i++)
        s->hw[i] = AGX_PERFMON_NA;
    if (agx_dvfs_get32(pb, AGX_DVFS_PB_CUR) != 0 && g->dev.gfx_base != 0) /* the same guard as agx_gpu_perf_sample */
        for (i = 0; i < AGX_PTR_HW_N; i++)
            s->hw[i] = agx_rd32(g->dev.os, g->dev.gfx_base + agx_ptr_hw_off[i]);
    return 1;
}

_Bool agx_gpu_perf_util_cfg(struct agx_gpu *g, uint32_t util_tgt, uint32_t demand_state, uint32_t before[3])
{
    uint8_t *cfg = (uint8_t *)g->fw.res[AGX_FWRES_CFG].va, *r1, *pb;
    const uint32_t top = g->fw.params.pwr.max_state ? g->fw.params.pwr.max_state : 13u;

    if (cfg == NULL || g->fw.res[AGX_FWRES_T2].va == NULL || g->fw.res[AGX_FWRES_T1].va == NULL)
        return 0;
    r1 = (uint8_t *)g->fw.res[AGX_FWRES_T2].va + g->fw.t2_off[14];
    pb = (uint8_t *)g->fw.res[AGX_FWRES_T1].va + g->fw.t1_off[AGX_FWINIT_T1_HW];
    agx_dcache_clean(g->dev.os, cfg + 0x080u, 64);
    agx_dcache_clean(g->dev.os, pb + 0xbc0u, 64);
    before[0] = agx_dvfs_get32(cfg, 0xa8u);
    before[1] = agx_dvfs_get32(cfg, 0xb0u);
    before[2] = agx_dvfs_get32(pb, 0xbd8u);
    if (demand_state > top)
        demand_state = top;
    if (util_tgt > 100)
        util_tgt = 100;
    agx_dvfs_put32(cfg, 0xa8u, util_tgt);
    agx_dvfs_put32(cfg, 0xb0u, demand_state * 100u);
    agx_dcache_clean(g->dev.os, cfg + 0x080u, 64);
    agx_dcache_clean(g->dev.os, r1 + 0x680u, 64); /* drop our copy of the line first: GFX1 writes +0x681 (F1:0xe540) */
    r1[0x680] = 1;
    agx_dcache_clean(g->dev.os, r1 + 0x680u, 64);
    return 1;
}

/* ---- GPUFLOOR (agx_gpufloor.h): run-time requester-9 floor, FA override, floor probe, live idle-off ---- */

static uint32_t gf_top(const struct agx_gpu *g)
{
    return g->fw.params.pwr.max_state ? g->fw.params.pwr.max_state : 13u;
}

uint32_t agx_gpu_perf_floor_rt(struct agx_gpu *g, uint32_t f, uint32_t before[2])
{
    uint8_t *cfg = (uint8_t *)g->fw.res[AGX_FWRES_CFG].va;
    uint32_t w;

    if (cfg == NULL)
        return 0xffffffffu;
    agx_dcache_clean(g->dev.os, cfg + (AGX_DVFS_CFG_DL_EFFORT & ~63u), 64);
    before[0] = agx_dvfs_get32(cfg, AGX_DVFS_CFG_DL_EFFORT);
    before[1] = agx_dvfs_get32(cfg, AGX_DVFS_CFG_DL_XFER);
    w = agx_gf_floor_word(f, gf_top(g));
    agx_dvfs_put32(cfg, AGX_DVFS_CFG_DL_XFER, w);
    agx_dcache_clean(g->dev.os, cfg + (AGX_DVFS_CFG_DL_XFER & ~63u), 64); /* no reload byte: GFX1 reads it on every requester-9 tick */
    return w;
}

static void gf_sync(void *ctx, uint32_t off, uint32_t len)
{
    struct agx_gpu *g = (struct agx_gpu *)ctx;
    uint8_t *r1 = (uint8_t *)g->fw.res[AGX_FWRES_T2].va + g->fw.t2_off[14];

    agx_dcache_clean(g->dev.os, r1 + off, len);
}

unsigned agx_gpu_fa_override(struct agx_gpu *g)
{
    struct agx_gf_fa fa = {g->fa_idle_tol, g->fa_timer_us, g->fa_fixed};
    struct agx_gf_mem m;

    if (g->fw.res[AGX_FWRES_T2].va == NULL)
        return 0;
    if (!agx_gf_fa_active(&fa) && !g->fa_applied)
        return 2;
    m.r1 = (uint8_t *)g->fw.res[AGX_FWRES_T2].va + g->fw.t2_off[14];
    m.sync = gf_sync;
    m.ctx = g;
    agx_gf_fa_apply(&m, &fa, gf_top(g));
    g->fa_applied = agx_gf_fa_active(&fa); /* back at the defaults: the next all-0 call has nothing to restore */
    return 1;
}

static uint32_t gf_pb(struct agx_gpu *g, const uint8_t *pb, uint32_t off)
{
    agx_dcache_clean(g->dev.os, pb + (off & ~63u), 64);
    agx_dcache_clean(g->dev.os, pb + ((off + 3u) & ~63u), 64); /* an unaligned word may cross a line */
    return agx_dvfs_get32(pb, off);
}

_Bool agx_gpu_floor_probe(struct agx_gpu *g, struct agx_gf_probe *p)
{
    const uint8_t *cfg = (const uint8_t *)g->fw.res[AGX_FWRES_CFG].va, *pb, *r1;

    if (cfg == NULL || g->fw.res[AGX_FWRES_T1].va == NULL || g->fw.res[AGX_FWRES_T2].va == NULL)
        return 0;
    pb = (const uint8_t *)g->fw.res[AGX_FWRES_T1].va + g->fw.t1_off[AGX_FWINIT_T1_HW];
    r1 = (const uint8_t *)g->fw.res[AGX_FWRES_T2].va + g->fw.t2_off[14];
    p->pb38 = gf_pb(g, pb, AGX_DVFS_PB_CUR);
    p->pb22cc = gf_pb(g, pb, AGX_DVFS_PB_FLOOR);
    p->pb22d0 = gf_pb(g, pb, AGX_DVFS_PB_FLOOR_FIX);
    p->pb22c4 = gf_pb(g, pb, AGX_DVFS_PB_DL_EFFORT);
    p->pb22b8 = gf_pb(g, pb, AGX_DVFS_PB_DL_MHZ);
    p->pb_bd4 = gf_pb(g, pb, AGX_DVFS_PB_PERF_REQ);
    p->pb_bd8 = gf_pb(g, pb, 0xbd8u);
    p->pb_c91 = gf_pb(g, pb, 0xc91u);
    p->pb_fa_en = gf_pb(g, pb, AGX_DVFS_PB_FA_EN) & 0xffu;
    p->pb_fa_dem = gf_pb(g, pb, AGX_DVFS_PB_FA_DEMAND);
    p->pb_fa_xfer = gf_pb(g, pb, 0xc81u);
    agx_dcache_clean(g->dev.os, cfg + (AGX_DVFS_CFG_DL_EFFORT & ~63u), 64);
    agx_dcache_clean(g->dev.os, cfg, 64);
    agx_dcache_clean(g->dev.os, cfg + (AGX_DVFS_CFG_CAP & ~63u), 64);
    p->cfg_e8 = agx_dvfs_get32(cfg, AGX_DVFS_CFG_DL_EFFORT);
    p->cfg_ec = agx_dvfs_get32(cfg, AGX_DVFS_CFG_DL_XFER);
    p->cfg_30 = agx_dvfs_get32(cfg, AGX_DVFS_CFG_PWRMGT);
    p->cfg_9c = agx_dvfs_get32(cfg, AGX_DVFS_CFG_CAP);
    agx_dcache_clean(g->dev.os, r1 + AGX_GF_R_LINE, 64);
    p->r680 = r1[0x680];
    p->r6a0 = agx_dvfs_get32(r1, AGX_GF_R_FA_RELOAD);
    return 1;
}

_Bool agx_gpu_idle_live_sync(struct agx_gpu *g, uint32_t *live30, _Bool *mismatch)
{
    const uint8_t *cfg = (const uint8_t *)g->fw.res[AGX_FWRES_CFG].va;
    _Bool word = g->fw.params.pwr_idle_off;

    *mismatch = 0;
    if (!g->idle_live || cfg == NULL)
        return 0;
    agx_dcache_clean(g->dev.os, cfg, 64);
    *live30 = agx_dvfs_get32(cfg, AGX_DVFS_CFG_PWRMGT);
    g->fw.params.pwr_idle_off = agx_gf_idle_from_live(1, word, 1, *live30);
    *mismatch = g->fw.params.pwr_idle_off != word;
    return 1;
}

uint32_t agx_gpu_perf_cap(struct agx_gpu *g, uint32_t state)
{
    uint8_t *cfg = (uint8_t *)g->fw.res[AGX_FWRES_CFG].va;
    uint32_t top = g->fw.params.pwr.max_state ? g->fw.params.pwr.max_state : 13u, p;

    if (cfg == NULL)
        return 0;
    p = agx_dvfs_set_cap(cfg, state, g->fw.params.pwr.base_pstate, top);
    agx_dcache_clean(g->dev.os, cfg + (AGX_DVFS_CFG_CAP & ~63u), 64); /* clean + invalidate: the word reaches DRAM, GFX1 reads it uncached-from-us */
    return p;
}

agx_status agx_gpu_perf_hw_set(struct agx_gpu *g, uint32_t off, uint32_t p, uint32_t *got)
{
    uint32_t top = g->fw.params.pwr.max_state ? g->fw.params.pwr.max_state : 13u, st = 0, v = 0, i;

    if (got != NULL)
        *got = AGX_PERFMON_NA;
    if (p == 0 || p > top || g->dev.gfx_base == 0 || (off != AGX_PERFMON_G_PSTATE && off != AGX_PERFMON_G_AFR))
        return AGX_EINVAL;
    if (!agx_gpu_perf_state(g, &st) || st == 0)
        return AGX_EPOLICY;
    agx_wr32(g->dev.os, g->dev.gfx_base + off, p | 0x10u);
    for (i = 0; i < 600; i++) { /* 6 ms in 10 us steps, F1:0x28670's bound */
        v = agx_rd32(g->dev.os, g->dev.gfx_base + off);
        if ((v & 0x1fu) == p)
            break;
        agx_udelay(g->dev.os, 10);
    }
    if (got != NULL)
        *got = v & 0x1fu;
    return (v & 0x1fu) == p ? AGX_OK : AGX_ETIMEDOUT;
}

uint32_t agx_gpu_perf_settle(struct agx_gpu *g, uint32_t cap, uint32_t max_ms, uint32_t *st)
{
    uint32_t ms = 0, s = 0;

    for (;;) {
        if (!agx_gpu_perf_state(g, &s) || s == 0 || s <= cap || ms >= max_ms)
            break;
        agx_udelay(g->dev.os, 1000);
        ms++;
    }
    if (st != NULL)
        *st = s;
    return ms;
}

uint32_t agx_gpu_perf_fwutil(struct agx_gpu *g, uint32_t before[8])
{
    uint8_t *cfg = (uint8_t *)g->fw.res[AGX_FWRES_CFG].va, *pb;
    unsigned i;

    if (cfg == NULL || g->fw.res[AGX_FWRES_T1].va == NULL)
        return 0xffffffffu;
    pb = (uint8_t *)g->fw.res[AGX_FWRES_T1].va + g->fw.t1_off[AGX_FWINIT_T1_HW];
    agx_dcache_clean(g->dev.os, cfg + AGX_DVFS_CFG_FWUTIL, AGX_DVFS_FWUTIL_LEN); /* 0x9e8..0xa07 spans two 64-byte lines; the clean takes the range */
    for (i = 0; i < 8; i++)
        before[i] = agx_dvfs_get32(cfg, AGX_DVFS_CFG_FWUTIL + 4u * i);
    agx_dvfs_fill_fwutil(cfg);
    agx_dcache_clean(g->dev.os, cfg + AGX_DVFS_CFG_FWUTIL, AGX_DVFS_FWUTIL_LEN);
    agx_dcache_clean(g->dev.os, pb + (AGX_DVFS_PB_PZ_COUNT & ~63u), 64);
    return agx_dvfs_get32(pb, AGX_DVFS_PB_PZ_COUNT);
}

/* CompletionMode 1: the wait loop of agx_gpu_wait with the CPU stall (1 ms of udelay per round) replaced by a sleep on the OS wake event. The DPC signals it after every outbox word the ISR
 * popped, so a firmware completion (a stamp write, then the event-ring entry and the mailbox word that raises AIC 2800) wakes the waiter within the interrupt latency. A completion that raises
 * no interrupt is still found: the sleep is at most compl_slice_us. The round does the same reads as the poll round (outbox pull + drain of the rings, the done test), and a signal only
 * shortens the sleep, so the stamp words stay the one truth of completion (a mask in a type-1 event is a hint, agx3 reference 3.4). Time is counted in ticks, not in rounds: a woken round
 * must not eat a millisecond of the caller's budget. Returns the elapsed whole milliseconds (the poll loop returns its round count, which is the same number there). */
static uint32_t gpu_wait_event(struct agx_gpu *g, uint32_t ms, agx_gpu_done_fn done, void (*step)(void *ctx, uint32_t i), void *ctx, uint32_t *events,
                               uint32_t *drained)
{
    agx_os *os = g->dev.os;
    const uint64_t hz = agx_tick_hz(os), t0 = agx_now_ticks(os);
    const uint64_t budget = (uint64_t)ms * hz / 1000u;
    uint64_t el = 0;
    _Bool woke = 0, slept = 0;

    g->cstat.waits++;
    for (;;) {
        uint32_t ev = 0;

        if (agx_faulted(os) || g->dev.sapt_fatal)
            break;
        if (step != NULL)
            step(ctx, (uint32_t)(el * 1000u / hz));
        (void)agx_gpu_poll_rtkit(g, &ev);
        if (events != NULL)
            *events += ev;
        if (g->rings) {
            unsigned d = agx_gpu_drain_both(g);

            if (drained != NULL)
                *drained += d;
        }
        if (done != NULL && done(g)) {
            if (slept)
                *(woke ? &g->cstat.done_after_wake : &g->cstat.done_after_timeout) += 1;
            break;
        }
        el = agx_now_ticks(os) - t0;
        if (el >= budget)
            break;
        {
            uint64_t left_us = (budget - el) * 1000000u / hz;
            uint32_t us = g->compl_slice_us != 0 ? g->compl_slice_us : 1000u;

            if (left_us < us)
                us = (uint32_t)left_us + 1u;
            woke = agx_wake_wait(os, us) != 0;
            slept = 1;
            if (woke)
                g->cstat.woken++;
            else
                g->cstat.timeouts++;
        }
        el = agx_now_ticks(os) - t0;
    }
    return (uint32_t)(el * 1000u / hz);
}

_Bool agx_gpu_nap_on(const struct agx_gpu *g)
{
    return g->compl_mode != 0 && g->nap_miss < 3 && agx_can_wake_wait(g->dev.os) && agx_tick_hz(g->dev.os) != 0;
}

void agx_gpu_nap_begin(struct agx_gpu *g, struct agx_nap *n)
{
    n->slept = n->woke = 0;
    if (agx_gpu_nap_on(g))
        g->cstat.waits++;
}

void agx_gpu_nap(struct agx_gpu *g, struct agx_nap *n, uint32_t max_us, uint32_t poll_us)
{
    uint32_t us;

    if (!agx_gpu_nap_on(g)) {
        agx_udelay(g->dev.os, poll_us);
        return;
    }
    us = g->compl_slice_us != 0 ? g->compl_slice_us : 1000u;
    if (max_us < us)
        us = max_us;
    n->woke = agx_wake_wait(g->dev.os, us) != 0;
    n->slept = 1;
    if (n->woke)
        g->cstat.woken++;
    else
        g->cstat.timeouts++;
}

void agx_gpu_nap_end(struct agx_gpu *g, const struct agx_nap *n, _Bool done)
{
    if (!done || !n->slept)
        return;
    if (n->woke) {
        g->cstat.done_after_wake++;
        g->nap_miss = 0;
    } else {
        g->cstat.done_after_timeout++;
        g->nap_miss++;
    }
}

_Bool agx_gpu_nap_left(const struct agx_gpu *g, uint32_t t, uint64_t t0, uint32_t steps, uint32_t step_us)
{
    if (!agx_gpu_nap_on(g))
        return t < steps;
    return (agx_now_ticks(g->dev.os) - t0) * 1000000u / agx_tick_hz(g->dev.os) < (uint64_t)steps * step_us;
}

uint32_t agx_gpu_wait(struct agx_gpu *g, uint32_t ms, agx_gpu_done_fn done, void (*step)(void *ctx, uint32_t i), void *ctx, uint32_t *events,
                      uint32_t *drained)
{
    uint32_t i;

    if (g->compl_mode != 0 && agx_can_wake_wait(g->dev.os) && agx_tick_hz(g->dev.os) != 0)
        return gpu_wait_event(g, ms, done, step, ctx, events, drained);
    for (i = 0; i < ms && !agx_faulted(g->dev.os) && !g->dev.sapt_fatal && !(done != NULL && done(g)); i++) {
        uint32_t ev = 0;

        if (step != NULL)
            step(ctx, i);

        (void)agx_gpu_poll_rtkit(g, &ev);
        if (events != NULL)
            *events += ev;
        if (g->rings) {
            unsigned d = agx_gpu_drain_both(g);

            if (drained != NULL)
                *drained += d;
        }
        agx_udelay(g->dev.os, 1000);
    }
    return i;
}

/* ---- the boot word (moved from the monitor's agx_fwboot_cmd, agx_fwboot_hw.c, so that the driver and the monitor share one decode) ---- */

void agx_gpu_in_from_word(struct agx_gpu_in *in, uint64_t arg, const struct agx_gpu_adt_power *adt)
{
    static const struct agx_gpu_adt_power none = {0};
    unsigned i;

    if (adt == NULL)
        adt = &none;
    in->fw1_absent = (arg & 1) != 0; /* `agxfw boot 1|3`: the role-0 power-up step does not wait for GFX1 */
    in->ksm_r6 = (arg & 2) != 0;     /* `agxfw boot 2|3`: the KSM queues' GPU view in the kext's range 6, class GPU_RW */
    in->fw1_boot = (arg & 4) != 0;   /* `agxfw boot 4..7`: boot the role-1 firmware on gfx1-asc too (macOS init words, bit 0 ignored) */
    in->fw1_pwrctl = (arg & 8) != 0; /* `agxfw boot 12`: with gfx1, the 0x2850 block's +0xfc0 = 1 (GFX1 writes the perf state itself) */
    in->ksm_cs_user = (arg & 32) != 0; /* `agxfw boot 46`: the compute-stream buffer at the macOS user VA 0x10000080000 */
    in->ksm_gen_valloc = (arg & 128) != 0; /* `agxfw boot 206` (= 78|128): the same layout with the five buffers' VAs from the driver's allocator window (what agxsys does), implies 64 */
    in->ksm_gen_layout = (arg & 64) != 0; /* `agxfw boot 78` (= 14|64): store-kernel resources at our own VAs (AGX_KSM_GEN_*), generated table/descriptors, nop 0x10400 sends the store, 0x30400 iota (out[tid] = tid, 64 threads), 0x40400 copy (out = in) */
    in->perf_n = 0;
    for (i = 0; i < 16; i++)
        in->perf_mhz[i] = in->perf_mhz1[i] = 0;
    if ((arg & 256) && adt->perf_valid && adt->perf_n != 0 && adt->perf_n <= 16) { /* gate 9: the per-state MHz tables from the live ADT (perf-states = {Hz, mV} pairs, bin 0 then bin 1; count perf-state-count) */
        in->perf_n = adt->perf_n;
        for (i = 0; i < adt->perf_n; i++) {
            in->perf_mhz[i] = adt->perf_mhz[i];
            in->perf_mhz1[i] = adt->perf_mhz1[i];
        }
    }
    in->pwr_fill = in->pwr_fill2 = 0;
    in->pwr_max_state = in->pwr_base_pstate = in->pwr_aic_clks = in->pwr_sample_ms = 0;
    in->dvfs_caps = in->dvfs_nolimit = in->dvfs_fixcaps = in->dvfs_lim1_off = in->dvfs_perf_pct = in->dvfs_util = 0;
    in->dvfs_floor = 0;
    if (arg & 512) { /* gate 9b: the kext's power block fill (agx_pwrblk.h) from the live ADT; any missing property leaves the fill off */
        if (adt->num_states_valid && adt->base_pstate_valid && adt->aic_clks_valid) {
            in->pwr_fill = 1;
            in->pwr_max_state = adt->num_states;
            in->pwr_base_pstate = adt->base_pstate;
            in->pwr_aic_clks = adt->aic_clks;
        }
        if (in->pwr_fill && (arg & 1024)) { /* gate 9c: the extended controller words (agx_pwrblk2.h); refused inside the fill unless chip 0x18, 8 ms, 0x30d40 */
            if (adt->sample_ms_valid) {
                in->pwr_fill2 = 1;
                in->pwr_sample_ms = adt->sample_ms;
            }
        }
        in->dvfs_caps = in->pwr_fill && (arg & 2048) != 0; /* dvfs step bit: config perf cap / limiter words (agx_dvfs.h) */
        in->dvfs_nolimit = in->pwr_fill && (arg & 0x100000) != 0; /* dvfs step bit: PB model caps 2/3/8 = max * 100 (agx_dvfs.h, H) */
        in->dvfs_fixcaps = in->pwr_fill && (arg & 0x800000) != 0; /* dvfs step bit: the four models' fixed-cap words = max * 100 (agx_dvfs.h) */
        in->dvfs_lim1_off = in->dvfs_caps && (arg & 0x400000) != 0; /* dvfs step bit: config +0x7f4 = 0 (no AFR table: F1:0x1a9c8 abort, agx_dvfs.h) */
        in->dvfs_floor = in->pwr_fill ? (uint32_t)((arg >> 24) & 15) : 0; /* `agxfw boot ...+(f << 24)`: PB request-9 floor = f * 100 at init */
        in->dvfs_perf_pct = in->pwr_fill && in->perf_n != 0 && (arg & 0x10000000) != 0; /* power-tails: 0x2850 +0x1a24 perf-percent table (agx_dvfs.h) */
        in->dvfs_util = in->pwr_fill && (arg & 0x20000000) != 0; /* power-tails: 0x2850 +0x27e8 = 1, the role-0 utilisation server (agx_dvfs.h) */
    }
    in->pwr_idle_off = 0;
    in->idle_off_ms = in->fender_off_ms = in->early_wake_ms = 0;
    if (arg & 0x200000) { /* GPU idle power-off per job (gpu-power-report.md): config +0x30 = 1 and the three delays, ADT value or the kext default */
        const uint32_t dflt[3] = {AGX_DVFS_IDLE_OFF_MS_DEF, AGX_DVFS_FENDER_OFF_MS_DEF, AGX_DVFS_EARLY_WAKE_MS_DEF};
        uint32_t v[3];

        for (i = 0; i < 3; i++)
            v[i] = adt->idle_valid[i] && adt->idle_ms[i] <= 1000 ? adt->idle_ms[i] : dflt[i];
        in->pwr_idle_off = 1;
        in->idle_off_ms = v[0];
        in->fender_off_ms = v[1];
        in->early_wake_ms = v[2];
    }
    in->blk0_300 = (arg & 0x80000000ull) ? 4 : 0; /* the analysis notes (not published) round 2: role-1 state block +0x300 = 4, GFX1's init then writes 0x14898 back to its reset fields (0x50) */
    in->hw_on_state = (arg & 0x40000000) ? 1 : 0; /* the analysis notes (not published): power block +0xa4 = 1 alone (no controller words): GFX1's first power-on is real, its init sequence F1:0x9c7c sticks */
    in->dvfs_fixed = (arg & 0x80000) != 0; /* dvfs step bit: 0x2850 +0xfc8 = 1, GFX1 stays on the fixed-state branch (agx_dvfs.h) */
    in->hw_afr = (arg & 0xf000) ? (uint32_t)((arg >> 12) & 15) : (arg & 16) != 0 ? 1 : 0; /* `agxfw boot 30|(p<<12)`: GFX1 power block +0xa8 = p (AFR state requested) */ /* `agxfw boot 30`: GFX1 power block +0xa8 = 1 (AFR state 1 requested) */
    /* groups-hang-report.md: bits 16..18: 65614 (78|0x10000) core count words, 131150 (78|0x20000) core mask, 196686 both, 262222 = 78|CRE (0x40000) */
    in->core_cfg = ((arg & 0x10000) ? AGX_FWINIT_CORECFG_COUNT : 0) | ((arg & 0x20000) ? AGX_FWINIT_CORECFG_MASK : 0) | ((arg & 0x40000) ? AGX_FWINIT_CORECFG_CRE : 0);
}

/* ---- S5: device start (moved from agx_fwboot_boot) ---- */

int agx_gpu_setup(struct agx_gpu *g, agx_os *os, const struct agx_gpu_in *in, uint64_t winram_top)
{
    struct agx_bringup *b = &g->bu;

    /* the device's OS and windows (the monitor's prepare() sets the same values before it calls this; a driver has no prepare) */
    g->dev.os = os;
    g->dev.gfx_base = in->gfx_base;
    g->dev.gfx_len = in->gfx_len;
    g->dev.asc_base = in->asc_base;
    /* the pool is the only RAM the firmware may be handed: the core's S1-B bound checks every table page and buffer against its end */
    g->dev.winram_top = winram_top;
    g->dev.uat = &g->uat;
    g->dev.rtkit = &g->rtkit;
    g->dev.fw = &g->fw;
    g->dev.chans = &g->chans;
    g->dev.asc_outbox_late = 1; /* poll mode: the outbox line stays gated until the hand-off */
    if (agx_mm_start(&g->mm, os, &g->uat) != AGX_OK)
        return -1;
    g->dev.mm = &g->mm;
    g->handoff.pa = in->handoff_pa;
    g->handoff.size = in->handoff_size;
    g->fw.params.shl2_pa = in->shl2_pa;
    g->fw.params.shl2_size = in->shl2_size;
    g->fw.params.shl2_write_ok = in->shl2_write_ok;
    g->fw.params.init_magic = in->init_magic;
    g->fw.params.fw1_absent = in->fw1_boot ? 0 : in->fw1_absent; /* booting GFX1 means the macOS init words */
    g->fw.params.fw1_pwrctl = in->fw1_boot && in->fw1_pwrctl;
    g->fw.params.hw_afr = in->fw1_boot ? in->hw_afr : 0;
    g->fw.params.hw_on_state = in->fw1_boot ? in->hw_on_state : 0;
    g->fw.params.blk0_300 = in->blk0_300;
    g->fw.params.core_cfg = in->core_cfg; /* groups-hang-report.md: ioreg num_mgpus 2, num_cores 20, core_mask_list (1023, 1023) */
    if (in->core_cfg && agx_fwinit_core_cfg(2, 10, &g->fw.params.ncores, g->fw.params.core_mask) != AGX_OK)
        return -1;
    g->fw.params.perf_n = in->perf_n;
    g->fw.params.pwr_fill = in->pwr_fill;
    g->fw.params.pwr.max_state = in->pwr_max_state;
    g->fw.params.pwr.base_pstate = in->pwr_base_pstate;
    g->fw.params.pwr.sample_aic_clks = in->pwr_aic_clks;
    g->fw.params.pwr_fill2 = in->pwr_fill2;
    g->fw.params.pwr_sample_ms = in->pwr_sample_ms;
    g->fw.params.dvfs_caps = in->dvfs_caps;
    g->fw.params.dvfs_fixed = in->dvfs_fixed;
    g->fw.params.dvfs_nolimit = in->dvfs_nolimit;
    g->fw.params.dvfs_lim1_off = in->dvfs_lim1_off;
    g->fw.params.dvfs_fixcaps = in->dvfs_fixcaps;
    g->fw.params.dvfs_floor = in->dvfs_floor;
    g->fw.params.pwr_idle_off = in->fw1_boot && in->fw1_pwrctl && in->pwr_idle_off;
    g->fw.params.idle_off_ms = in->idle_off_ms;
    g->fw.params.fender_off_ms = in->fender_off_ms;
    g->fw.params.early_wake_ms = in->early_wake_ms;
    g->fw.params.dvfs_perf_pct = in->dvfs_perf_pct;
    g->fw.params.dvfs_util = in->dvfs_util;
    for (unsigned i = 0; i < 16; i++) {
        g->fw.params.perf_mhz[i] = in->perf_mhz[i];
        g->fw.params.perf_mhz1[i] = in->perf_mhz1[i];
    }
    g->ksm.gpu_r6 = in->ksm_r6;
    g->ksm.cs_user = in->ksm_cs_user;
    g->ksm.gen_layout = in->ksm_gen_layout || in->ksm_gen_valloc;
    g->ksm.gen_valloc = in->ksm_gen_valloc;
    b->dev = &g->dev;
    b->uat = &g->uat;
    b->rtkit = &g->rtkit;
    b->fw = &g->fw;
    b->chans = &g->chans;
    b->handoff = &g->handoff;
    b->map_phys = os->map_phys;
    b->unmap_phys = os->unmap_phys;
    b->armed = 1;
    b->rtkit_buf_flags = in->rtkit_buf_flags;
    b->regwin_fwva = in->regwin_fwva;
    b->pio_regions = in->pio_regions;
    if (in->init_magic == AGX_INIT_MAGIC_3514_60)
        b->ksm = &g->ksm; /* the KSM block fields are known for this image only */
    if (in->fw1_boot)
        b->fw1 = &g->fw1; /* role 1 on gfx1-asc too (GFX1-BRINGUP-DESIGN.md) */
    return 0;
}

agx_status agx_gpu_bringup(struct agx_gpu *g)
{
    agx_status st = agx_bringup_run(&g->bu);

    g->ready = st == AGX_OK && !agx_faulted(g->dev.os);
    return st;
}

void agx_gpu_after_ready(struct agx_gpu *g, unsigned wake_mode)
{
    agx_wake_reset_init(&g->wr, wake_mode);
    g->rings = agx_fwring_bind(&g->fwr, &g->fw) == AGX_OK;
    (void)agx_fwring_bind_role(&g->fwr1, &g->fw, 1); /* unbound without role 1: its drain does nothing */
    g->ksm_on = g->bu.ksm != NULL;
}

/* ---- S6: queue setup, NOP / compute send side (moved from the monitor) ---- */

uint32_t agx_gpu_next_stamp(struct agx_gpu *g)
{
    g->nop_v = 0x5a5a0001u + g->nops++;
    return g->nop_v;
}

_Bool agx_gpu_hw_config_once(struct agx_gpu *g)
{
    return !g->ksm.hw && agx_ksm_hw_config(&g->dev, &g->ksm) == AGX_OK;
}

agx_status agx_gpu_queue_setup(struct agx_gpu *g, uint32_t etype, uint32_t ms, void (*step)(void *ctx, uint32_t i), void *ctx, uint32_t *events,
                               uint32_t *drained, uint32_t *steps)
{
    agx_status st;

    /* AGX_DM_CL is the kext's entry type; another value probes which DataMaster the firmware takes this ring for */
    st = agx_ksm_queue_setup(&g->dev, &g->chans, &g->ksm, etype);
    if (st != AGX_OK)
        return st;
    *steps = agx_gpu_wait(g, ms, agx_gpu_dm_done, step, ctx, events, drained);
    g->dm_done = agx_gpu_dm_done(g);
    return st;
}

agx_status agx_gpu_ctx_attach(struct agx_gpu *g, uint32_t id)
{
    agx_status st = agx_uat_attach(&g->dev, id);

    if (st == AGX_OK)
        g->ctx_att |= 1ull << (id & 0x3f);
    return st;
}

agx_status agx_gpu_nop_send(struct agx_gpu *g, uint32_t kind)
{
    agx_status st;

    g->ksm.cl_scratch = (kind & 0x800) != 0; /* knob: zero user words -> scratch VA */
    g->ksm.cl_tail = (kind & 0x8000) != 0; /* knob: keep the tail + relocated helper */
    g->ksm.cl_store = (kind >> 16) & 7; /* knob: 0x10000 macOS store kernel with the four register moves, 0x20000 without them, 0x30000 iota (out[tid] = tid, 64 threads), 0x40000 copy (out = in), 0x50000 addk (out[tid] = tid + 0x1000, M3C-21), 0x60000 mulk (out[tid] = tid * 3 + 7, M3C-22); iota/copy/addk/mulk need `agxfw boot 78` */
    g->ksm.cl_ubase = (kind & 0x4000) ? 0x10000000000ull : 0; /* knob: register 0x1a510 = 0x10000000000 */
    g->ksm.cl_uma = (kind & 0x1000) ? 1u : 0; /* knob: UMA pool id 1 in register 0x14028 */
    g->ksm.cl_state0 = (kind & 0x700) == 0x500 ? 0x0eu : 0; /* 0x500|ctx = launch with the bare end instruction 0x0e as state block (no LoadShader); 0x400 = 32-byte minimal block */
    g->ksm.cl_zero = (kind & 0x2000) != 0; /* knob: all thread counts 0 */
    if ((kind & 0x700) == 0x400 || (kind & 0x700) == 0x500) { /* 0x400|ctx: CDM Launch of a one-thread shader that is just `stop` (0x0088), Mesa G13 encoding */
        /* G17 minimal kernel: `0e 00 00 00` = end of shader, `06 00` filler to the 64-byte line (the kernel's S is 64-aligned) */
        uint8_t code[64];

        for (unsigned i = 0; i < sizeof code; i++)
            code[i] = i < 4 ? (i == 0 ? 0x0e : 0x00) : (i & 1) ? 0x00 : 0x06;
        st = agx_ksm_cl_launch_send(&g->dev, &g->ksm, g->nop_v, kind & 0xff, code, sizeof code);
    } else if ((kind & 0x300) == 0x200 || (kind & 0x300) == 0x300) /* 0x200|ctx: with register lists, still skipped; 0x300|ctx: lists, hardware runs them */
        st = agx_ksm_cl_lists_send(&g->dev, &g->ksm, g->nop_v, kind & 0xff, (kind & 0x300) == 0x300);
    else if (kind & 0x100)
        st = agx_ksm_cl_skip_send(&g->dev, &g->ksm, g->nop_v, kind & 0xff);
    else
        st = agx_ksm_nop_send(&g->dev, &g->ksm, g->nop_v);
    return st;
}

/* ---- S7: GPU recovery (moved from the monitor's agx_fwboot_recover and its rec_* helpers; log lines and AGX_DIAG watches are the hooks' event callback) ---- */

volatile uint8_t *agx_gpu_rec_blk(struct agx_gpu *g)
{
    return (volatile uint8_t *)g->fw.res[AGX_FWRES_T2].va + g->fw.t2_off[AGX_FWINIT_T2_E730];
}

/* the e730 handshake words are shared with an uncached coprocessor view: write back / drop the AP's copy of the line before every read and after every write */
void agx_gpu_rec_sync(struct agx_gpu *g, uint32_t off)
{
    agx_dcache_clean(g->dev.os, (const void *)(agx_gpu_rec_blk(g) + (off & ~63u)), 64);
}

uint64_t agx_gpu_rec_cnt(struct agx_gpu *g)
{
    volatile uint32_t *p = (volatile uint32_t *)(agx_gpu_rec_blk(g) + AGX_GPU_REC_CNT);

    agx_gpu_rec_sync(g, AGX_GPU_REC_CNT);
    return (uint64_t)p[1] << 32 | p[0];
}

uint32_t agx_gpu_rec_u32(struct agx_gpu *g, uint32_t off)
{
    agx_gpu_rec_sync(g, off);
    return *(volatile uint32_t *)(agx_gpu_rec_blk(g) + off);
}

agx_status agx_gpu_devctl_send(struct agx_gpu *g, const agx_devctl_entry *de, uint32_t wait_us, uint32_t *waited)
{
    struct agx_chan_ring *ring;
    uint8_t *cfg;
    uint32_t slot, target, w = 0, cookie = 0;
    _Bool bump;
    agx_status st;

    if (waited != NULL)
        *waited = 0;
    if (g == NULL || de == NULL || de->opcode >= 0x40 || agx_chan_devctl_role(de->opcode) != 0)
        return AGX_EINVAL;
    ring = &g->chans.ring[AGX_CHAN_RING_DEVCTL(0)];
    if (ring->hdr == NULL || ring->entries == NULL || !g->chans.submission_enabled)
        return AGX_EINVAL;
    cfg = (uint8_t *)g->fw.res[AGX_FWRES_CFG].va;
    bump = agx_devctl_pwr_asserted(de->opcode) && !g->devctl_no_pwr_cookie && cfg != NULL;
    slot = ring->hdr->write & 0xff;
    st = agx_chan_push_devctl(&g->chans, de); /* entry copied, dmb, write index advanced in memory: the firmware reads it at the doorbell */
    if (st != AGX_OK)
        return st;
    if (bump) {
        cookie = agx_devctl_pwr_cookie_bump(cfg);
        agx_dcache_clean(g->dev.os, cfg + (AGX_FWCFG_PWR_COOKIE & ~63u), 64);
        g->pwr_cookie_bumps++;
    }
    target = ring->hdr->write & 0xff;
    agx_dcache_clean(g->dev.os, ring->entries + (size_t)slot * ring->entry_size, ring->entry_size);
    agx_dcache_clean(g->dev.os, (const void *)&ring->hdr->write, sizeof(ring->hdr->write));
    st = agx_chan_kick(&g->dev, AGX_CHAN_RING_DEVCTL(0));
    if (st != AGX_OK)
        return st;
    if (bump && g->pwr_cookie_bumps <= 8)
        agx_log(g->dev.os, "agx: devctl 0x%x: power-assert cookie (cfg +0x1c99) now %u, firmware e730+0xe718 %u (INFERRED counter)\n", (unsigned)de->opcode, (unsigned)cookie,
                g->fw.res[AGX_FWRES_T2].va != NULL ? (unsigned)agx_gpu_rec_u32(g, AGX_E730_PWR_E718) : 0u);
    if (wait_us == 0)
        return AGX_OK;
    while ((*(volatile uint32_t *)&ring->hdr->read & 0xff) != target && w < wait_us) {
        agx_udelay(g->dev.os, 10);
        w += 10;
        agx_dcache_clean(g->dev.os, (const void *)&ring->hdr->read, sizeof(ring->hdr->read));
    }
    if (waited != NULL)
        *waited = w;
    return (*(volatile uint32_t *)&ring->hdr->read & 0xff) == target ? AGX_OK : AGX_ETIMEDOUT;
}

static _Bool rec_stopped(struct agx_gpu *g)
{
    return agx_gpu_rec_cnt(g) > g->rec_n && agx_gpu_rec_u32(g, AGX_GPU_REC_ST) == 1;
}

static _Bool rec_reset_done(struct agx_gpu *g)
{
    return agx_gpu_rec_u32(g, AGX_GPU_REC_ST) == 3;
}

static _Bool rec_released(struct agx_gpu *g)
{
    return agx_gpu_rec_u32(g, AGX_GPU_REC_ST) == 0;
}

static void rec_ev(const struct agx_gpu_hooks *h, enum agx_gpu_rec_ev ev, uint32_t a)
{
    if (h != NULL && h->event != NULL)
        h->event(h->ctx, ev, a);
}

/* the monitor's pump: the wait hook, then agx_gpu_wait with the host's step hook */
static uint32_t rec_pump(struct agx_gpu *g, const struct agx_gpu_hooks *h, uint32_t ms, agx_gpu_done_fn done)
{
    uint32_t ev = 0;

    if (h != NULL && h->wait_begin != NULL)
        h->wait_begin(h->ctx);
    return agx_gpu_wait(g, ms, done, h != NULL ? h->step : NULL, h != NULL ? h->ctx : NULL, &ev, h != NULL ? h->drained : NULL);
}

/* SECRF F1: crash-log offers of both firmware roles so far (agx_rtkit.crash_offers) */
static uint32_t rec_crash_offers(const struct agx_gpu *g)
{
    return (g->dev.rtkit != NULL ? g->dev.rtkit->crash_offers : 0u) + (g->fw1.dev.rtkit != NULL ? g->fw1.dev.rtkit->crash_offers : 0u);
}

/* the rtkit trace the recovery turns on (1 = role 0, 2 = role 1) goes off again on every way out of it */
static void rec_trace_off(struct agx_gpu *g)
{
    g->dev.rtkit->trace = 0;
    if (g->fw1.dev.rtkit != NULL) /* the monitor's original had no test; the pointer is NULL without a booted role 1 */
        g->fw1.dev.rtkit->trace = 0;
}


/* FWREC2.md Q1: before the ack, the PB state of every render instance (the active one and the pool's live / parked slots) gets S1+0x00 = S1+0x14, the state the firmware's
 * recovery phase 2 needs to resume the TA queues it paused for a skipped 3D kick (agx_rnd_pb_release). Logs each write. */
static void rec_pb_release(struct agx_gpu *g)
{
    uint32_t ta = 0, d3 = 0;

    g->rec_pb_released = 0;
    if (agx_rnd_pb_release(&g->dev, &g->rnd, &ta, &d3)) {
        g->rec_pb_released++;
        agx_log(g->dev.os, "agx: recovery: PB state of the active render instance released before the ack (S1+0x00 %u -> S1+0x14 %u)\n", d3, ta);
    }
    if (g->rec_pool != NULL)
        for (unsigned i = 0; i < AGX_GPU_RCTX_SLOTS; i++)
            if ((g->rec_pool->state[i] == AGX_RSLOT_LIVE || g->rec_pool->state[i] == AGX_RSLOT_PARKED) && g->rec_pool->rc[i].rnd.b[AGX_RB_PMS].va != g->rnd.b[AGX_RB_PMS].va &&
                agx_rnd_pb_release(&g->dev, &g->rec_pool->rc[i].rnd, &ta, &d3)) {
                g->rec_pb_released++;
                agx_log(g->dev.os, "agx: recovery: PB state of render slot %u released before the ack (S1+0x00 %u -> S1+0x14 %u)\n", i, d3, ta);
            }
}

/* SECRF D1: one RECPOOL line per render instance, read only, before the ack. S1+0x00 / +0x14 are the PB counters (rec_pb_release); the two stand-ins (_AGFIUMAPagePoolState, PMS +0x1800 TA and
 * +0x1a00 3D) are read at +0x08 (the id every instance presents, UMA_SLOT 0), +0x64 (the firmware's pending flag, set by F:0x1e06c / F:0xfc98), +0x6c / +0x74 / +0x7c. H1 of SECRF-DESIGN predicts
 * +0x64 == 1 on a bystander's stand-in in the failing case. */
static void rec_pool_line(struct agx_gpu *g, const struct agx_rnd *r, int slot, unsigned ctx, unsigned state)
{
    const volatile uint8_t *pms;
    uint32_t w[2][5] = {{0}}, s1a = 0, s1b = 0;

    if (!r->allocated || r->b[AGX_RB_PMS].va == NULL)
        return;
    pms = r->b[AGX_RB_PMS].va;
    agx_dcache_inval(g->dev.os, (const void *)(pms + AGX_RND_PM_S1), 0x20);
    agx_dcache_inval(g->dev.os, (const void *)(pms + AGX_RND_PM_UMAST), 0x88);
    agx_dcache_inval(g->dev.os, (const void *)(pms + AGX_RND_PM_UMAST3), 0x88);
    s1a = *(const volatile uint32_t *)(pms + AGX_RND_PM_S1);
    s1b = *(const volatile uint32_t *)(pms + AGX_RND_PM_S1 + 0x14);
    for (unsigned k = 0; k < 2; k++) {
        const volatile uint8_t *u = pms + (k ? AGX_RND_PM_UMAST3 : AGX_RND_PM_UMAST);

        w[k][0] = *(const volatile uint32_t *)(u + 0x08);
        w[k][1] = *(const volatile uint32_t *)(u + 0x64);
        w[k][2] = *(const volatile uint32_t *)(u + 0x6c);
        w[k][3] = *(const volatile uint32_t *)(u + 0x74);
        w[k][4] = *(const volatile uint32_t *)(u + 0x7c);
    }
    agx_log(g->dev.os, "agx: recovery: RECPOOL: slot %d ctx %u state %u queues %u hw %u/%u S1+0x00 %u S1+0x14 %u; TA stand-in id %u pend %u +6c 0x%x +74 0x%x +7c 0x%x; 3D stand-in id %u pend %u +6c 0x%x +74 0x%x +7c 0x%x\n",
            slot, ctx, state, (unsigned)r->queues, (unsigned)r->hw[0], (unsigned)r->hw[1], (unsigned)s1a, (unsigned)s1b, (unsigned)w[0][0], (unsigned)w[0][1], (unsigned)w[0][2], (unsigned)w[0][3],
            (unsigned)w[0][4], (unsigned)w[1][0], (unsigned)w[1][1], (unsigned)w[1][2], (unsigned)w[1][3], (unsigned)w[1][4]);
}

static void rec_pool_log(struct agx_gpu *g)
{
    const struct agx_gpu_rctx_pool *p = g->pool_log != NULL ? g->pool_log : g->rec_pool;

    if (g->recpool_off)
        return;
    rec_pool_line(g, &g->rnd, -1, g->ctx_sel, 0);
    if (p != NULL)
        for (unsigned i = 0; i < AGX_GPU_RCTX_SLOTS; i++)
            if ((p->state[i] == AGX_RSLOT_LIVE || p->state[i] == AGX_RSLOT_PARKED || p->state[i] == AGX_RSLOT_DYING) && p->rc[i].rnd.b[AGX_RB_PMS].va != g->rnd.b[AGX_RB_PMS].va)
                rec_pool_line(g, &p->rc[i].rnd, (int)i, p->rc[i].ctx, p->state[i]);
}

/* F6V3.md Q1: the MMU fault record of a firmware-initiated stop, read while the firmware spins for our ack (state 1). The firmware's type-4 path (F:0x6780) read the same bank before it
 * stopped; its reset after the ack clears the record, so a hang report taken later (agx-int-113 p113a: the ack ran inside the render wait) found 0. Written: d800 only (the bank selector,
 * which the firmware writes itself before each of its reads), put back afterwards. Only at state 1: for kind 3 (MMU fault) of a stop the firmware made on its own (host flag 0), and
 * (P9HANG.md round 7) for every stop the host requested (host_req: agx_gpu_recover sent the stop, our timeout recovery of a hang without stamps; or host flag 1; the firmware spins
 * at state 1 the same way, every bank is scanned). */
static void rec_fault_snap(struct agx_gpu *g, _Bool host_req)
{
    struct agx_faultsnap *f = &g->fsnap;
    const uint32_t kind = agx_gpu_rec_u32(g, AGX_E730_RCV_KIND), rec_state = agx_gpu_rec_u32(g, AGX_GPU_REC_ST), host = agx_gpu_rec_u32(g, AGX_GPU_REC_HOST);
    const uint64_t src = (uint64_t)agx_gpu_rec_u32(g, AGX_E730_RCV_SELECT) | (uint64_t)agx_gpu_rec_u32(g, AGX_E730_RCV_SELECT + 4) << 32;
    const struct agx_fwinit *fw = &g->fw;
    struct agx_mmu_fault m;
    const _Bool hs = host_req || host != 0;

    f->valid = 0;
    if (!agx_gpu_regs_ok(g) || !((kind == 3 && rec_state == 1 && host == 0) || (rec_state == 1 && hs)))
        return;
    {
        agx_os *os = g->dev.os;
        const uint64_t base = g->dev.gfx_base, d800_was = agx_rd64(os, base + AGX_GFX_OFF_MMU_FAULT_SEL);

        f->src = src;
        f->sel = agx_fwr_fault_select(src);
        (void)agx_mmu_fault_read(&g->dev, src, &f->st, &f->aw);
        f->nbank = 0;
        for (uint64_t bank = 0; bank < 16; bank++) /* the other banks: d800 = bank | sub << 18 */
            for (uint64_t sub = 0; sub < 4; sub++) {
                const uint64_t sel = bank | sub << 18;
                uint64_t st, aw;

                if (sel == f->sel || f->nbank >= AGX_FAULTSNAP_BANKS)
                    continue;
                agx_wr64(os, base + AGX_GFX_OFF_MMU_FAULT_SEL, sel);
                st = agx_rd64(os, base + AGX_GFX_OFF_MMU_FAULT_STAT);
                aw = agx_rd64(os, base + AGX_GFX_OFF_MMU_FAULT_ADDR);
                if ((st & 1u) == 0)
                    continue;
                f->bsel[f->nbank] = sel;
                f->bst[f->nbank] = st;
                f->baw[f->nbank] = aw;
                f->nbank++;
            }
        agx_wr64(os, base + AGX_GFX_OFF_MMU_FAULT_SEL, d800_was);
    }
    f->blk_ok = 0;
    if (fw->res[AGX_FWRES_T1].va != NULL && (size_t)fw->t1_off[AGX_FWINIT_T1_REC] + AGX_FWINIT_REC_BYTES <= fw->res[AGX_FWRES_T1].bytes) {
        const uint8_t *b = (const uint8_t *)fw->res[AGX_FWRES_T1].va + fw->t1_off[AGX_FWINIT_T1_REC];

        agx_dcache_inval(g->dev.os, b, AGX_FWINIT_REC_BYTES); /* the firmware wrote it */
        for (unsigned i = 0; i < AGX_FAULTSNAP_BLK_WORDS; i++)
            f->blk[i] = ((const volatile uint32_t *)b)[i];
        f->blk_ok = 1;
    }
    f->rec_cnt = (uint32_t)agx_gpu_rec_cnt(g);
    f->job_n = g->jsnap.valid ? g->jsnap.job_n : 0;
    f->ctx = g->jsnap.valid ? g->jsnap.ctx : 0;
    f->valid = 1;
    f->taken++;
    if (agx_mmu_fault_decode(f->st, f->aw, &m))
        agx_log(g->dev.os, "agx: recovery: MMU fault at the %s stop (before the ack): d800 0x%llx status 0x%llx %s %s va 0x%llx requestor %u ctx %u level %u (last kicked job_n %u ctx %u), %u other bank(s)\n",
                hs ? "host" : "firmware", (unsigned long long)f->sel, (unsigned long long)f->st, m.reason_str, m.is_read ? "read" : "write", (unsigned long long)m.addr, (unsigned)m.requestor, (unsigned)m.f22_17,
                (unsigned)m.level, (unsigned)f->job_n, (unsigned)f->ctx, (unsigned)f->nbank);
    else if (f->nbank != 0)
        agx_log(g->dev.os, "agx: recovery: %s stop (kind %u): no MMU fault in bank d800 0x%llx (status 0x%llx), %u other bank(s) latched: first d800 0x%llx status 0x%llx addr_word 0x%llx\n",
                hs ? "host" : "kind-3", (unsigned)kind, (unsigned long long)f->sel, (unsigned long long)f->st, (unsigned)f->nbank, (unsigned long long)f->bsel[0], (unsigned long long)f->bst[0],
                (unsigned long long)f->baw[0]);
    else
        agx_log(g->dev.os, "agx: recovery: %s stop, but no MMU fault latched in bank d800 0x%llx at the %s stop (status 0x%llx, %u other bank(s) latched)\n", hs ? "host" : "kind-3",
                (unsigned long long)f->sel, hs ? "host" : "firmware", (unsigned long long)f->st, (unsigned)f->nbank);
}

/* RFaultAttr (SECS6-DESIGN 4.4): the same read the self-stop recovery takes, now, at the render wait's FAULTREC3 C exit (firmware stopped itself, REC_ST 1, before any ack) */
void agx_gpu_fault_snap_now(struct agx_gpu *g)
{
    rec_fault_snap(g, 0);
}

/* UMA descriptor slot 0 as the firmware / hardware left it in memory (8 qwords); zeros when the table is not mapped */
static void uma_slot0(struct agx_gpu *g, uint64_t q[8])
{
    const volatile uint64_t *t = g->ksm.b[AGX_KSM_B_UMA].va;

    for (unsigned i = 0; i < 8; i++)
        q[i] = 0;
    if (t == NULL)
        return;
    agx_dcache_inval(g->dev.os, (const void *)t, AGX_UMA_DESC_BYTES);
    for (unsigned i = 0; i < 8; i++)
        q[i] = t[i];
}

void agx_gpu_uma_trace(struct agx_gpu *g, const char *when)
{
    uint64_t q[8];

    static unsigned n; /* 64 lines (32 jobs), then every 16th: the first jobs of a boot are the ones that matter; agx_log_hot's 4 would show two jobs */

    uma_slot0(g, q);
    if (++n > 64 && n % 16 != 0)
        return;
    agx_log(g->dev.os, "agx: umatrace: %s job: UMA slot 0 %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx\n", when, (unsigned long long)q[0], (unsigned long long)q[1],
            (unsigned long long)q[2], (unsigned long long)q[3], (unsigned long long)q[4], (unsigned long long)q[5], (unsigned long long)q[6], (unsigned long long)q[7]);
}

/* ---- SECS6 (SECS6-DESIGN.md): P-SNAP instrumentation (PSnap), the UMA pool guard (UmaGuard) and the snapshot read (agxlog -S). The pure logic is core/agx_umag.h. ---- */

struct s6_view {
    struct agx_umag_geom q;
    const volatile uint64_t *tab, *ring, *blk;
    uint64_t gold[AGX_UMAG_GOLD_QW];
};

/* the pool structures as the kernel maps them; 0 when they are not allocated (or the page list is not the ring form this logic is about) */
static _Bool s6_view_get(struct agx_gpu *g, struct s6_view *v)
{
    const struct agx_ksm *k = &g->ksm;
    struct agx_uma_state us;
    uint64_t table[AGX_UMAG_GOLD_QW];

    if (!AGX_UMA_RING || k->b[AGX_KSM_B_UMA].va == NULL || k->b[AGX_KSM_B_UMAL].va == NULL || k->b[AGX_KSM_B_UMAB].gpu == 0 || k->b[AGX_KSM_B_UMA].bytes < AGX_UMA_TABLE_BYTES ||
        k->b[AGX_KSM_B_UMAL].bytes < AGX_KSM_UMAL_LIST_BYTES + AGX_UAT_PAGE)
        return 0;
    v->q.umab = k->b[AGX_KSM_B_UMAB].gpu;
    v->q.pages = AGX_KSM_UMA_PAGES;
    v->q.ring = AGX_KSM_UMA_RING_ENTRIES;
    v->q.blocks = AGX_KSM_UMA_BLOCKS;
    v->q.block_bytes = AGX_KSM_UMA_BLOCK_BYTES;
    v->q.blk_qw = (uint32_t)(AGX_UAT_PAGE / 8u);
    v->tab = (const volatile uint64_t *)k->b[AGX_KSM_B_UMA].va;
    v->ring = (const volatile uint64_t *)k->b[AGX_KSM_B_UMAL].va;
    v->blk = (const volatile uint64_t *)((const uint8_t *)k->b[AGX_KSM_B_UMAL].va + AGX_KSM_UMAL_LIST_BYTES);
    /* the golden words: exactly what agx_ksm_alloc loaded (agx_uma_state_filled + _ring + agx_uma_desc_load), derived, so no copy is stored that a first job could have taken from a bad state */
    if (agx_uma_state_filled(&us, k->b[AGX_KSM_B_UMAL].gpu, k->b[AGX_KSM_B_UMAL].gpu + AGX_KSM_UMAL_LIST_BYTES, AGX_KSM_UMA_BLOCK_BYTES, AGX_KSM_UMA_BLOCKS) != AGX_OK ||
        agx_uma_state_ring(&us, AGX_KSM_UMA_RING_ENTRIES) != AGX_OK)
        return 0;
    for (uint32_t slot = 0; slot < AGX_UMAG_SLOTS; slot++)
        if (agx_uma_desc_load(table, slot, &us) != AGX_OK) /* the table argument is the first qwords: slot * 8 */
            return 0;
    for (uint32_t i = 0; i < AGX_UMAG_GOLD_QW; i++)
        v->gold[i] = table[i];
    return 1;
}

/* make the CPU see what the firmware / hardware wrote */
static void s6_inval(struct agx_gpu *g)
{
    const struct agx_ksm *k = &g->ksm;

    agx_dcache_inval(g->dev.os, k->b[AGX_KSM_B_UMA].va, AGX_UMA_TABLE_BYTES);
    agx_dcache_inval(g->dev.os, k->b[AGX_KSM_B_UMAL].va, AGX_KSM_UMAL_LIST_BYTES + AGX_UAT_PAGE);
}

static uint32_t s6_us(struct agx_gpu *g, uint64_t t0)
{
    const uint64_t hz = agx_tick_hz(g->dev.os);

    return hz == 0 ? 0u : (uint32_t)((agx_now_ticks(g->dev.os) - t0) * 1000000u / hz);
}

uint32_t agx_gpu_s6_guard(struct agx_gpu *g, uint32_t ctx, uint32_t mode)
{
    struct agx_s6 *s = &g->s6;
    struct s6_view v;
    struct agx_umag_res r = {0};
    const uint32_t prev = s->umag_last;
    const uint64_t t0 = agx_now_ticks(g->dev.os);
    uint32_t rule, us;
    const char *what = "logged";

    if (mode == 0 || !s6_view_get(g, &v))
        return 0;
    s6_inval(g);
    s->umag_checks++;
    rule = agx_umag_check(&v.q, v.tab, v.ring, v.blk, v.gold, s->bm, &r);
    if (rule != 0) {
        s->umag_bad++;
        s->umag_last_rule = rule;
        s->umag_last_at = r.at;
        if (mode >= 2) {
            (void)agx_umag_repair(&v.q, (volatile uint64_t *)v.tab, (volatile uint64_t *)v.ring, (volatile uint64_t *)v.blk, v.gold);
            agx_dcache_clean(g->dev.os, g->ksm.b[AGX_KSM_B_UMA].va, AGX_UMA_TABLE_BYTES);
            agx_dcache_clean(g->dev.os, g->ksm.b[AGX_KSM_B_UMAL].va, AGX_KSM_UMAL_LIST_BYTES + AGX_UAT_PAGE);
            if (agx_umag_check(&v.q, v.tab, v.ring, v.blk, v.gold, s->bm, NULL) == 0) {
                s->umag_repairs++;
                what = "repaired";
            } else {
                what = "repair FAILED";
            }
        }
        if (mode >= 2 || s->umag_lines < AGX_UMAG_MODE1_LOG_MAX) { /* SECNEXT: mode 1 is the default: a state that stays bad prints 8 lines per boot, then only counts */
            s->umag_lines++;
            agx_log(g->dev.os, "agx: umaguard: ctx %u -> %u: rule %u at %d value 0x%llx: %s%s\n", (unsigned)prev, (unsigned)ctx, (unsigned)rule, (int)r.at, (unsigned long long)r.val, what,
                    mode < 2 && s->umag_lines == AGX_UMAG_MODE1_LOG_MAX ? " (last line: further mode-1 violations are only counted)" : "");
        }
    }
    us = s6_us(g, t0);
    s->umag_us_last = us;
    if (us > s->umag_us_max)
        s->umag_us_max = us;
    return rule;
}

/* kind 0 before, 1 after, 2 idle */
static void s6_line(struct agx_gpu *g, unsigned kind, char path, uint32_t ctx, uint32_t job)
{
    static const char *const when[3] = {"before", "after", "idle"};
    struct agx_s6 *s = &g->s6;
    struct agx_s6_line_state *l = &s->last[kind], cur = {0};
    struct s6_view v;
    struct agx_umag_res r = {0};
    const struct agx_ksm *k = &g->ksm;
    uint32_t rule;
    _Bool changed;

    if (!s6_view_get(g, &v))
        return;
    s6_inval(g);
    for (unsigned i = 0; i < 8; i++) {
        cur.u0[i] = v.tab[i];
        cur.u1[i] = v.tab[8 + i];
    }
    cur.dig[0] = agx_umag_crc(0, v.ring, AGX_KSM_UMAL_LIST_BYTES / 8u);
    cur.dig[1] = agx_umag_crc(0, v.blk, v.q.blk_qw);
    cur.dig[2] = agx_umag_crc(0, v.tab + AGX_UMAG_GOLD_QW, AGX_UMAG_TABLE_QW - AGX_UMAG_GOLD_QW);
    if (k->b[AGX_KSM_B_PBD].va != NULL) {
        agx_dcache_inval(g->dev.os, k->b[AGX_KSM_B_PBD].va, k->b[AGX_KSM_B_PBD].bytes);
        cur.dig[3] = agx_umag_crc(0, (const volatile uint64_t *)k->b[AGX_KSM_B_PBD].va, k->b[AGX_KSM_B_PBD].bytes / 8u);
    }
    if (k->b[AGX_KSM_B_CTX].va != NULL) {
        const size_t n = k->b[AGX_KSM_B_CTX].bytes < 0x400 ? k->b[AGX_KSM_B_CTX].bytes : 0x400;

        agx_dcache_inval(g->dev.os, k->b[AGX_KSM_B_CTX].va, n);
        cur.dig[4] = agx_umag_crc(0, (const volatile uint64_t *)k->b[AGX_KSM_B_CTX].va, n / 8u);
    }
    if (k->b[AGX_KSM_B_HWM].va != NULL) {
        const size_t n = k->b[AGX_KSM_B_HWM].bytes < 0x400 ? k->b[AGX_KSM_B_HWM].bytes : 0x400;

        agx_dcache_inval(g->dev.os, k->b[AGX_KSM_B_HWM].va, n);
        cur.dig[5] = agx_umag_crc(0, (const volatile uint64_t *)k->b[AGX_KSM_B_HWM].va, n / 8u);
    }
    rule = agx_umag_check(&v.q, v.tab, v.ring, v.blk, v.gold, s->bm, &r); /* read only: nothing is repaired here */
    changed = !l->valid;
    for (unsigned i = 0; i < 8; i++)
        if (cur.u0[i] != l->u0[i] || cur.u1[i] != l->u1[i])
            changed = 1;
    for (unsigned i = 0; i < 6; i++)
        if (i != 3 && cur.dig[i] != l->dig[i]) /* the PBD is rewritten at every prepare: it is printed, but does not count as a change */
            changed = 1;
    cur.valid = 1;
    *l = cur;
    if (changed)
        s->psnap_changes++;
    if (rule != 0)
        s->psnap_gbad++;
    if (kind == 2 ? (!changed && rule == 0) : (s->psnap_n >= 128u && !changed && rule == 0))
        return;
    s->psnap_n++;
    s->psnap_lines++;
    agx_log(g->dev.os, "agx: psnap: n %u when %s path %c ctx %u job %u faults %u | u0 %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx | g %u bad %u at %d v %016llx\n", (unsigned)s->psnap_n,
            when[kind], path, (unsigned)ctx, (unsigned)job, (unsigned)g->fwr.faults, (unsigned long long)cur.u0[0], (unsigned long long)cur.u0[1], (unsigned long long)cur.u0[2],
            (unsigned long long)cur.u0[3], (unsigned long long)cur.u0[4], (unsigned long long)cur.u0[5], (unsigned long long)cur.u0[6], (unsigned long long)cur.u0[7], (unsigned)(rule == 0), (unsigned)rule,
            (int)r.at, (unsigned long long)r.val);
    agx_log(g->dev.os, "agx: psnap: n %u | u1 %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx | h0 %x t0 %x h1 %x t1 %x | ring %08x blk %08x tab %08x pbd %08x cx %08x hwm %08x\n",
            (unsigned)s->psnap_n, (unsigned long long)cur.u1[0], (unsigned long long)cur.u1[1], (unsigned long long)cur.u1[2], (unsigned long long)cur.u1[3], (unsigned long long)cur.u1[4],
            (unsigned long long)cur.u1[5], (unsigned long long)cur.u1[6], (unsigned long long)cur.u1[7], (unsigned)agx_umag_head(cur.u0[1]), (unsigned)agx_umag_tail(cur.u0[1]),
            (unsigned)agx_umag_head(cur.u1[1]), (unsigned)agx_umag_tail(cur.u1[1]), (unsigned)cur.dig[0], (unsigned)cur.dig[1], (unsigned)cur.dig[2], (unsigned)cur.dig[3], (unsigned)cur.dig[4],
            (unsigned)cur.dig[5]);
}

void agx_gpu_s6_before(struct agx_gpu *g, char path, uint32_t ctx, uint32_t job)
{
    struct agx_s6 *s = &g->s6;

    if (s->uma_guard != 0 && ctx != s->umag_last) {
        (void)agx_gpu_s6_guard(g, ctx, s->uma_guard);
        s->umag_last = ctx;
    }
    if (s->psnap != 0)
        s6_line(g, 0, path, ctx, job);
}

void agx_gpu_s6_after(struct agx_gpu *g, char path, uint32_t ctx, uint32_t job)
{
    if (g->s6.psnap != 0)
        s6_line(g, 1, path, ctx, job);
}

void agx_gpu_s6_idle(struct agx_gpu *g)
{
    if (g->s6.psnap != 0)
        s6_line(g, 2, 'i', 0, 0);
}

void agx_gpu_s6_recovered(struct agx_gpu *g)
{
    g->s6.umag_last = UINT32_MAX;
}

uint32_t agx_gpu_s6_snap_read(struct agx_gpu *g, uint32_t jobs_total, uint32_t off, uint8_t *dst, uint32_t cap, uint32_t *total)
{
    const struct agx_ksm *k = &g->ksm;
    static const unsigned ids[] = {AGX_KSM_B_UMA, AGX_KSM_B_UMAL, AGX_KSM_B_PBD, AGX_KSM_B_CTX, AGX_KSM_B_HWM};
    struct agx_psnap_src src[AGX_PSNAP_MAX_BUF];
    struct agx_psnap_buf d[AGX_PSNAP_MAX_BUF];
    struct agx_psnap_hdr h = {0};
    uint32_t n = 0;

    *total = 0;
    for (unsigned i = 0; i < sizeof ids / sizeof ids[0]; i++) {
        const struct agx_ksm_buf *b = &k->b[ids[i]];

        if (b->va == NULL)
            continue;
        src[n].id = ids[i];
        src[n].va = b->va;
        src[n].gpu = b->gpu;
        src[n].fwva = b->fwva;
        src[n].bytes = b->bytes;
        src[n].taken = (uint32_t)((ids[i] == AGX_KSM_B_CTX || ids[i] == AGX_KSM_B_HWM) && b->bytes > 0x10000 ? 0x10000 : b->bytes);
        agx_dcache_inval(g->dev.os, b->va, src[n].taken);
        n++;
    }
    if (n == 0)
        return 0;
    h.ticks = agx_now_ticks(g->dev.os);
    h.tick_hz = agx_tick_hz(g->dev.os);
    h.snap_seq = ++g->s6.snap_seq;
    h.jobs_total = jobs_total;
    h.fw_faults = g->fwr.faults;
    h.last_ctx = g->s6.umag_last;
    h.pages = AGX_KSM_UMA_PAGES;
    h.ring_entries = AGX_KSM_UMA_RING_ENTRIES;
    h.blocks = AGX_KSM_UMA_BLOCKS;
    h.umab_gpu = k->b[AGX_KSM_B_UMAB].gpu;
    h.id_uma = AGX_KSM_B_UMA;
    h.id_umal = AGX_KSM_B_UMAL;
    h.id_pbd = AGX_KSM_B_PBD;
    h.id_ctx = AGX_KSM_B_CTX;
    h.id_hwm = AGX_KSM_B_HWM;
    if (agx_gpu_regs_ok(g)) { /* plain reads: the table base and size GFX1 wrote at power-up */
        h.reg_14000 = agx_rd64(g->dev.os, g->dev.gfx_base + 0x14000);
        h.reg_14010 = agx_rd32(g->dev.os, g->dev.gfx_base + 0x14010);
    }
    *total = agx_psnap_layout(&h, d, src, n);
    return agx_psnap_fill(&h, d, src, off, dst, cap);
}

/* one line: the 3D record of render instance r (context-store marker +0x222f, +0x20f0 / +0x20f4 / +0x20f8) and the bit 0 of its last 3D kick entry's +0x10; slot -1 = g->rnd */
static void rec_uma_rec_line(struct agx_gpu *g, const struct agx_rnd *r, int slot)
{
    uint32_t w222f = 0, w20f0 = 0, w20f4 = 0, w20f8 = 0, kick10 = 0;

    if (r->allocated && r->b[AGX_RB_3D].va != NULL) {
        const volatile uint8_t *rec = r->b[AGX_RB_3D].va;

        agx_dcache_inval(g->dev.os, (const void *)(rec + 0x20f0), 0x140);
        for (unsigned i = 0; i < 4; i++)
            w222f |= (uint32_t)rec[0x222f + i] << (8 * i); /* unaligned */
        w20f0 = *(const volatile uint32_t *)(rec + 0x20f0);
        w20f4 = *(const volatile uint32_t *)(rec + 0x20f4);
        w20f8 = *(const volatile uint32_t *)(rec + 0x20f8);
    }
    if (r->allocated && r->have_prev3d && r->b[AGX_RB_KQ_3D].va != NULL) {
        const volatile uint8_t *e = (const volatile uint8_t *)r->b[AGX_RB_KQ_3D].va + (r->last_3d_ts & 0xff) * AGX_KSM_ENTRY_BYTES;

        agx_dcache_inval(g->dev.os, (const void *)e, 0x20);
        kick10 = *(const volatile uint32_t *)(e + 0x10);
    }
    agx_log(g->dev.os, "agx: recovery: UMABIND report: instance %d: 3D rec +0x222f 0x%x +0x20f0 0x%x +0x20f4 0x%x +0x20f8 0x%x, kick entry +0x10 0x%x (bit 0 = %u), last 3D ts %llu, UmaBind %u\n", slot, (unsigned)w222f,
            (unsigned)w20f0, (unsigned)w20f4, (unsigned)w20f8, (unsigned)kick10, (unsigned)(kick10 & 1u), (unsigned long long)r->last_3d_ts, (unsigned)g->uma_bind);
}

/* the research notes Q4 step 1: what a host stop of a hung 3D job can say about it, read before the ack. (1) the 3D record's context-store marker +0x222f (the firmware sets it to 1 on a kind-2 completion of a
 * 3D kick), +0x20f0 / +0x20f4 / +0x20f8, bit 0 of the last 3D kick entry's +0x10: of g->rnd and of every live render slot that kicked a 3D job (a user context's job runs on its slot's instance, which is
 * swapped into g->rnd only while it is staged); (2) the six USC pipe-state registers of Apple's own hang dump (F:0x29544), per pipe: select 0xa010 then 0xa088 / 0xa068 / 0xa0a8, select 0xa000 then
 * 0xa090 / 0xa070 / 0xa0b0 (the pipe mask is the firmware's, not known here: pipes 0..3 are read); (3) UMA descriptor slot 0 and the read-backs 0xa5a8, 0xd490, 0xd428, 0x14048. Written: the two select
 * registers, put back afterwards. */
static void rec_uma_snap(struct agx_gpu *g)
{
    agx_os *os = g->dev.os;
    const uint64_t base = g->dev.gfx_base;
    uint64_t q[8], usc[4][6], sel10, sel00;

    if (!agx_gpu_regs_ok(g))
        return;
    rec_uma_rec_line(g, &g->rnd, -1);
    if (g->rec_pool != NULL)
        for (unsigned i = 0; i < AGX_GPU_RCTX_SLOTS; i++)
            if (g->rec_pool->state[i] == AGX_RSLOT_LIVE && g->rec_pool->rc[i].rnd.have_prev3d)
                rec_uma_rec_line(g, &g->rec_pool->rc[i].rnd, (int)i);
    sel10 = agx_rd64(os, base + 0xa010);
    sel00 = agx_rd64(os, base + 0xa000);
    for (unsigned p = 0; p < 4; p++) {
        agx_wr32(os, base + 0xa010, p);
        usc[p][0] = agx_rd64(os, base + 0xa088);
        usc[p][1] = agx_rd64(os, base + 0xa068);
        usc[p][2] = agx_rd64(os, base + 0xa0a8);
        agx_wr32(os, base + 0xa000, p);
        usc[p][3] = agx_rd64(os, base + 0xa090);
        usc[p][4] = agx_rd64(os, base + 0xa070);
        usc[p][5] = agx_rd64(os, base + 0xa0b0);
    }
    agx_wr32(os, base + 0xa010, (uint32_t)sel10);
    agx_wr32(os, base + 0xa000, (uint32_t)sel00);
    uma_slot0(g, q);
    for (unsigned p = 0; p < 4; p++)
        agx_log(os, "agx: recovery: UMABIND report: USC pipe %u: VDM_SERV 0x%llx PDM_SERV 0x%llx CDM_SERV 0x%llx VDM_DBG 0x%llx PDM_DBG 0x%llx CDM_DBG 0x%llx\n", p, (unsigned long long)usc[p][0],
                (unsigned long long)usc[p][1], (unsigned long long)usc[p][2], (unsigned long long)usc[p][3], (unsigned long long)usc[p][4], (unsigned long long)usc[p][5]);
    agx_log(os, "agx: recovery: UMABIND report: UMA slot 0 %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx\n", (unsigned long long)q[0], (unsigned long long)q[1], (unsigned long long)q[2],
            (unsigned long long)q[3], (unsigned long long)q[4], (unsigned long long)q[5], (unsigned long long)q[6], (unsigned long long)q[7]);
    agx_log(os, "agx: recovery: UMABIND report: reg 0xa5a8 0x%llx 0xd490 0x%llx 0xd428 0x%llx 0x14048 0x%x\n", (unsigned long long)agx_rd64(os, base + 0xa5a8), (unsigned long long)agx_rd64(os, base + 0xd490),
            (unsigned long long)agx_rd64(os, base + 0xd428), (unsigned)agx_rd32(os, base + 0x14048));
}

/* ---- KMDLATCH (RE-ANSWER-DILIGENTLATCH.md 2b): a firmware that parked itself at REC_ST 1 and nobody acked ---- */
static _Bool selfstop_one(struct agx_gpu *g)
{
    return agx_gpu_rec_u32(g, AGX_GPU_REC_ST) == 1;
}

_Bool agx_gpu_selfstop_pending(struct agx_gpu *g)
{
    return g != NULL && !g->selfstop_off && g->ready && g->ksm_on && !g->fw_crashed && !g->partial_latched && g->fw.res[AGX_FWRES_T2].va != NULL && selfstop_one(g);
}

_Bool agx_gpu_selfstop_wait(struct agx_gpu *g, uint32_t ms)
{
    if (g == NULL || g->fw.res[AGX_FWRES_T2].va == NULL)
        return 0;
    if (!selfstop_one(g)) {
        uint32_t ev = 0, dr = 0;

        (void)agx_gpu_wait(g, ms, selfstop_one, NULL, NULL, &ev, &dr);
    }
    return selfstop_one(g);
}

_Bool agx_gpu_selfstop_latch(struct agx_gpu *g, const char *where)
{
    if (!agx_gpu_selfstop_pending(g))
        return 0;
    g->partial_latched = 1; /* the same fault latch every fault path sets: the worker runs agx_gpu_hang_recover between requests (the self path: no stop word, ack 2, wait 3, write 0) */
    g->latch_hung = 0;
    g->latch_pm = 0;
    g->latch_fault = 1;
    g->selfstop_k2++;
    agx_log(g->dev.os, "agx: KMDLATCH: %s: the firmware is parked at REC_ST 1 without a host ack: latched for the fault worker (nobody is killed), this submission is refused\n", where);
    return 1;
}

int agx_gpu_recover(struct agx_gpu *g, uint32_t level, uint32_t ms, const struct agx_gpu_hooks *h)
{
    uint32_t t, co0 = 0;
    agx_status st;

    if (g == NULL || !g->ready || !g->ksm_on)
        return -1;
    agx_gpu_s6_recovered(g); /* SECS6: a recovery resets the engine: the next job is checked by UmaGuard whatever its context */
    rec_ev(h, AGX_GPU_REC_EV_BEFORE, 0);
    const _Bool self = agx_gpu_rec_u32(g, AGX_GPU_REC_ST) == 1; /* gate 7b: the firmware stopped itself (hang detector after a user-context page fault): no stop word, go straight to the ack */

    if (agx_gpu_rec_u32(g, AGX_GPU_REC_ST) != 0 && !self) {
        rec_ev(h, AGX_GPU_REC_EV_REFUSED, 0);
        return 1;
    }
    g->rec_n = agx_gpu_rec_cnt(g) - (self ? 1 : 0);
    if (self)
        rec_ev(h, AGX_GPU_REC_EV_SELF, 0);
    if (level >= 3) /* experiment: give the two candidate NULL pointers (hw+0x5a0, F1 global 0x102ca8) a scratch target inside the power block: the host does it */
        rec_ev(h, AGX_GPU_REC_EV_LEVEL3, level);
    g->dev.rtkit->trace = 1;
    if (g->fw1.dev.rtkit != NULL)
        g->fw1.dev.rtkit->trace = 2;
    st = self ? AGX_OK : agx_rtkit_send_kick(&g->dev, 0, 0x86ULL << 48 | (g->rec_n & 0xfffffffffffULL));
    if (st != AGX_OK) {
        rec_trace_off(g); /* U4: the two early returns left the rtkit trace on (found in an earlier review): the mailbox trace of the recovery must not outlive it */
        rec_ev(h, AGX_GPU_REC_EV_STOP_NOT_SENT, (uint32_t)st);
        return 1;
    }
    t = self ? 0 : rec_pump(g, h, ms, rec_stopped);
    if (!rec_stopped(g)) {
        rec_trace_off(g);
        rec_ev(h, AGX_GPU_REC_EV_STOP_TIMEOUT, t);
        return 1;
    }
    rec_ev(h, AGX_GPU_REC_EV_STOPPED, t);
    /* FWREC.md: restartWorkQueue kext writes the last submitted HW timestamp of all 128 queues (fw vt+0x200) and a barrier between the stop and the
     * ack; a host-requested recovery walks each queue's pending kicks up to that TS (F:0xfc98). The doorbells keep the table current (agx_ksm_lsub_note): clean it
     * once more so the firmware reads every entry from memory after its own cache maintenance */
    agx_ksm_lsub_sync(&g->dev);
    rec_uma_snap(g);
    rec_fault_snap(g, !self); /* F6V3.md Q1 / P9HANG.md round 7: before the ack, while the record is still latched (it decides itself: state 1, kind 3 self stop or a host stop) */
    rec_pool_log(g); /* SECRF D1 */
    if (g->rec_pb_release)
        rec_pb_release(g);
    co0 = rec_crash_offers(g);
    *(volatile uint32_t *)(agx_gpu_rec_blk(g) + AGX_GPU_REC_ST) = 2;
    agx_gpu_rec_sync(g, AGX_GPU_REC_ST);
    t = 0;
    {
        uint32_t el = 0;

        rec_ev(h, AGX_GPU_REC_EV_WATCH_OPEN, 0);
        while (el < ms && !rec_reset_done(g) && !agx_faulted(g->dev.os) && rec_crash_offers(g) == co0) { /* SECRF F1: a crash-log offer = the firmware died, no reset will come */
            uint32_t step = el < 100 ? 1 : 100;

            if (step > ms - el)
                step = ms - el;
            el += rec_pump(g, h, step, rec_reset_done);
            rec_ev(h, AGX_GPU_REC_EV_WATCH_STEP, el);
        }
        t = el;
        rec_ev(h, AGX_GPU_REC_EV_WATCH_END, el);
    }
    rec_trace_off(g);
    if (!rec_reset_done(g) && rec_crash_offers(g) != co0) {
        g->fw_crashed = 1;
        agx_log(g->dev.os, "agx: recovery: the firmware crashed after the ack (crash-log offer): no reset will come, after %u ms\n", (unsigned)t);
        rec_ev(h, AGX_GPU_REC_EV_RESET_TIMEOUT, 1);
        return 2;
    }
    if (!rec_reset_done(g)) {
        rec_ev(h, AGX_GPU_REC_EV_RESET_TIMEOUT, 0);
        return 1;
    }
    rec_ev(h, AGX_GPU_REC_EV_RESET_DONE, t);
    for (unsigned i = 0; i < AGX_FSCAN_SEL; i++) /* FAULTREC2: the reset cleared the MMU records, none is "already seen" any more */
        g->fscan_st[i] = g->fscan_aw[i] = 0;
    g->ksm.hw = 0; /* the firmware reset the GPU side: the host re-writes the KSM hardware configuration before the next job */
    if (level >= 2 && agx_ksm_hw_config(&g->dev, &g->ksm) == AGX_OK)
        rec_ev(h, AGX_GPU_REC_EV_RECONFIGURED, 0);
    *(volatile uint32_t *)(agx_gpu_rec_blk(g) + AGX_GPU_REC_ST) = 0;
    agx_gpu_rec_sync(g, AGX_GPU_REC_ST);
    t = rec_pump(g, h, 50, rec_released);
    rec_ev(h, AGX_GPU_REC_EV_AFTER, t);
    rec_ev(h, AGX_GPU_REC_EV_COMPLETE, level);
    if (level >= 2)
        agx_rnd_recovered(&g->rnd); /* CHAIN stage 1: the completed level-2 recovery ended every kick of the instance that is g->rnd now (its walk completed the kick-ring entries): the slots are free again */
    if (level >= 2 && g->rnd.allocated && !g->rec_keep_queues) { /* the firmware reset dropped its render-side state (channel registration of record 0xf with the PB-state binding, doorbell words): the next render runs the full setup again (`agxfw render 3`) */
        g->rnd.hw[0] = g->rnd.hw[1] = 0;
        g->rnd.queues = 0;
        rec_ev(h, AGX_GPU_REC_EV_RENDER_INVALID, 0);
    }
    return 0;
}

/* FAULTREC3: the stamp wait of a compute job in a USER context. FAULTREC / FAULTREC2 patched the render wait; the P-UNMAP probe is a compute job (P200 / P201: "compute submit: the job faulted in
 * context 2 and was lost"), whose wait ended only on its stamp or the 3 s budget, past dxgkrnl's 2 s timeout (2 TDRs). A page fault of a user context makes the firmware post a type-4 event and stop
 * itself (REC_ST 1, kind 3): the job cannot stamp any more. That is the state agx_gpu_recover's self path (gate 7b) takes, so ending the wait there changes only the timing. A type-4 without the
 * self stop keeps the full wait. Context 0 (ctx_sel 0, the kernel table) is untouched. The wait also samples, read only, when the type-4, the self stop and the MMU record first showed (the CWAIT line). */
static uint32_t cw_us(const struct agx_gpu *g, uint64_t t)
{
    const uint64_t hz = agx_tick_hz(g->dev.os);

    if (hz == 0 || t < g->cw.k0)
        return 0;
    t = (t - g->cw.k0) * 1000000u / hz;
    return t >= AGX_CWAIT_NEVER ? AGX_CWAIT_NEVER - 1u : (uint32_t)t;
}

static _Bool compute_wait_done(struct agx_gpu *g)
{
    struct agx_cwait *w = &g->cw;
    uint64_t now;
    _Bool fresh;

    if (agx_gpu_nop_done(g)) {
        w->end = AGX_CWAIT_STAMP;
        return 1;
    }
    if (!w->armed || g->ctx_sel == 0)
        return 0;
    now = agx_now_ticks(g->dev.os);
    fresh = g->fwr.faults != g->cw_f0 || g->fwr1.faults != g->cw_f1;
    if (fresh && w->t4_us == AGX_CWAIT_NEVER) {
        const uint64_t t4 = g->fwr.faults != g->cw_f0 ? g->fwr.t4_ticks : g->fwr1.t4_ticks;

        w->t4_us = cw_us(g, t4 != 0 ? t4 : now);
    }
    if (agx_gpu_rec_u32(g, AGX_GPU_REC_ST) == 1) {
        if (w->st1_us == AGX_CWAIT_NEVER)
            w->st1_us = cw_us(g, now);
        if (fresh && !g->fr3_off) {
            w->end = AGX_CWAIT_FAULT_STOP;
            return 1;
        }
    }
    if (agx_gpu_regs_ok(g) && (agx_tick_hz(g->dev.os) == 0 || now - w->samp >= agx_tick_hz(g->dev.os) / 100u)) { /* every 10 ms: the record as the plain read sees it (no select write) */
        const uint64_t st = agx_rd64(g->dev.os, g->dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_STAT);

        w->samp = now;
        if ((st & 1u) && w->rec1_us == AGX_CWAIT_NEVER && (st != w->st0 || agx_rd64(g->dev.os, g->dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_ADDR) != w->aw0)) {
            w->rec1_us = cw_us(g, now);
            w->rec_st = st;
        }
    }
    return 0;
}

static void cw_arm(struct agx_gpu *g, uint32_t f0, uint32_t f1)
{
    struct agx_cwait *w = &g->cw;

    *w = (struct agx_cwait){0};
    g->cw_f0 = f0;
    g->cw_f1 = f1;
    w->t4_us = w->st1_us = w->rec1_us = AGX_CWAIT_NEVER;
    w->job = (uint32_t)g->nops;
    if (g->ctx_sel == 0)
        return;
    w->armed = 1;
    w->k0 = agx_now_ticks(g->dev.os);
    w->samp = w->k0;
    if (agx_gpu_regs_ok(g)) {
        w->st0 = agx_rd64(g->dev.os, g->dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_STAT);
        w->aw0 = agx_rd64(g->dev.os, g->dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_ADDR);
    }
}

/* L1: one line per user-context compute wait that did not stamp. -1 = did not happen in the wait */
static void cw_report(struct agx_gpu *g, uint32_t f0, uint32_t f1, _Bool done)
{
    struct agx_cwait *w = &g->cw;
    static const char *const nm[] = {"stamp", "fault-stop", "budget"};

    if (!w->armed)
        return;
    w->end_us = cw_us(g, agx_now_ticks(g->dev.os));
    if (done)
        w->end = AGX_CWAIT_STAMP;
    else if (w->end != AGX_CWAIT_FAULT_STOP)
        w->end = AGX_CWAIT_BUDGET;
    w->armed = 0; /* the wait is over: the fields stay for the log and the tests, the predicate stops sampling */
    if (w->end == AGX_CWAIT_STAMP)
        return;
    if (w->end == AGX_CWAIT_FAULT_STOP)
        g->cwait_fault_ends++;
    g->cwait_last_t4_us = w->t4_us;
    g->cwait_last_end_us = w->end_us;
    agx_log(g->dev.os, "agx: CWAIT: ctx %u job %u end=%s kick->end %u us; type4 at %d us; REC_ST at end %u, first REC_ST=1 at %d us; rcv kind %u select_src 0x%llx; faults %u->%u fw1 %u->%u; "
                       "rec_first_seen %d us status 0x%llx (-1 = did not happen in the wait)\n",
            (unsigned)g->ctx_sel, w->job, nm[w->end], w->end_us, (int)w->t4_us, (unsigned)agx_gpu_rec_u32(g, AGX_GPU_REC_ST), (int)w->st1_us, (unsigned)agx_gpu_rec_u32(g, AGX_E730_RCV_KIND),
            (unsigned long long)((uint64_t)agx_gpu_rec_u32(g, AGX_E730_RCV_SELECT) | (uint64_t)agx_gpu_rec_u32(g, AGX_E730_RCV_SELECT + 4) << 32), f0, g->fwr.faults, f1, g->fwr1.faults, (int)w->rec1_us,
            (unsigned long long)w->rec_st);
}

/* ---- S6b: one compute job with the recovery and the single resend (moved from the monitor's kern_run) ---- */

/* ucs != NULL: the job is the submitter's own compute launch in user context ucs_ctx (agx_ksm_cl_user_compute_send) instead of kernel table entry kidx; the wait, the recovery and the single resend are the same */
static enum agx_gpu_job_outcome compute_run(struct agx_gpu *g, uint32_t kidx, const struct agx_cmd_compute *ucs, uint32_t ucs_ctx, uint32_t ms, const struct agx_gpu_compute_hooks *h, _Bool *retried,
                                            struct agx_gpu_compute_res *res)
{
    _Bool local_retried = 0;
    uint32_t attempt = 0;

    if (retried == NULL)
        retried = &local_retried;
    res->faulted = 0;
    for (;; attempt++) {
        const uint32_t f0 = g->fwr.faults, f1 = g->fwr1.faults;
        const struct agx_gpu_hooks *w = h != NULL ? h->wait : NULL;
        uint32_t t, ev = 0;
        _Bool done;

        if (h != NULL && h->before_send != NULL && h->before_send(h->ctx, attempt))
            return AGX_GPU_JOB_ABANDONED;
        (void)agx_gpu_next_stamp(g);
        agx_gpu_s6_before(g, ucs ? 'c' : 'k', ucs ? ucs_ctx : 0u, (uint32_t)g->nops); /* SECS6: UmaGuard + PSnap, no-ops with the knobs at 0 */
        cw_arm(g, f0, f1);
        res->send_st = ucs ? agx_ksm_cl_user_compute_send(&g->dev, &g->ksm, g->nop_v, ucs_ctx, ucs) : agx_ksm_ktab_send(&g->dev, &g->ksm, g->nop_v, kidx);
        g->ksm.go_hook = NULL;
        if (res->send_st != AGX_OK)
            return AGX_GPU_JOB_NOT_SENT;
        if (h != NULL && h->after_send != NULL)
            h->after_send(h->ctx);
        if (w != NULL && w->wait_begin != NULL)
            w->wait_begin(w->ctx);
        t = agx_gpu_wait(g, ms, compute_wait_done, w != NULL ? w->step : NULL, w != NULL ? w->ctx : NULL, &ev, w != NULL ? w->drained : NULL);
        res->steps = t;
        if (h != NULL && h->after_wait != NULL)
            h->after_wait(h->ctx, t);
        if (g->rings) {
            unsigned d = agx_gpu_drain_both(g);

            if (w != NULL && w->drained != NULL)
                *w->drained += d;
        }
        agx_fwring_take_stamps(&g->fwr, res->stamps);
        done = agx_gpu_nop_done(g);
        agx_gpu_s6_after(g, ucs ? 'c' : 'k', ucs ? ucs_ctx : 0u, (uint32_t)g->nops);
        cw_report(g, f0, f1, done);
        if (h != NULL && h->after_drain != NULL)
            h->after_drain(h->ctx, done, t, res->stamps);
        if (!done) {
            if (h != NULL && h->on_timeout != NULL)
                h->on_timeout(h->ctx);
            if (g->fwr.faults == f0 && g->fwr1.faults == f1 && agx_gpu_recover(g, AGX_GPU_RECOVER_LEVEL, AGX_GPU_RECOVER_MS, h != NULL ? h->recover : NULL) == 0) {
                const _Bool resend = !*retried;

                if (h != NULL && h->on_recovered != NULL)
                    h->on_recovered(h->ctx, resend);
                if (resend) { /* the periodic hang (every ~13 jobs, gate 2b) hits any kernel: a real hang repeats, so send the job once more */
                    *retried = 1;
                    continue;
                }
                *retried = 0;
                return AGX_GPU_JOB_HUNG_REAL;
            }
            if ((g->fwr.faults != f0 || g->fwr1.faults != f1) && g->ctx_sel != 0 &&
                agx_gpu_recover(g, AGX_GPU_RECOVER_LEVEL, AGX_GPU_RECOVER_MS, h != NULL ? h->recover : NULL) == 0) { /* gate 7b: a page fault of a USER context kills the job, not the GPU */
                if (h != NULL && h->on_lost != NULL)
                    h->on_lost(h->ctx);
                return AGX_GPU_JOB_LOST;
            }
            return AGX_GPU_JOB_HUNG;
        }
        *retried = 0;
        res->faulted = g->fwr.faults != f0 || g->fwr1.faults != f1;
        return AGX_GPU_JOB_DONE;
    }
}

enum agx_gpu_job_outcome agx_gpu_compute_run(struct agx_gpu *g, uint32_t kidx, uint32_t ms, const struct agx_gpu_compute_hooks *h, _Bool *retried,
                                             struct agx_gpu_compute_res *res)
{
    return compute_run(g, kidx, NULL, 0, ms, h, retried, res);
}

enum agx_gpu_job_outcome agx_gpu_compute_run_user(struct agx_gpu *g, uint32_t ctx, const struct agx_cmd_compute *rec, uint32_t ms, const struct agx_gpu_compute_hooks *h, _Bool *retried,
                                                  struct agx_gpu_compute_res *res)
{
    return compute_run(g, 0, rec, ctx, ms, h, retried, res);
}

/* ---- S8: user contexts (moved from agx_fwboot_ctxcfg) ---- */

_Bool agx_gpu_ctx_usable(const struct agx_gpu *g, uint32_t id)
{
    return id >= 1 && id <= AGX_GPU_UCTX_N && g->ksm.gen_layout && g->ksm.gpu_r6;
}

_Bool agx_gpu_ctx_ready(const struct agx_gpu *g, uint32_t id)
{
    return id >= 1 && id <= AGX_GPU_UCTX_N && g->uctx[id - 1].ready;
}

agx_status agx_gpu_ctx_create(struct agx_gpu *g, uint32_t id, uint32_t mirror, _Bool no_out)
{
    g->ksm.user_off = g->ksm_user_off & AGX_KSM_USER_OFF_VALID; /* SECS0 */
    return agx_ksm_uctx_create(&g->dev, &g->ksm, g->dev.uat, &g->uctx[id - 1], mirror, no_out);
}

agx_status agx_gpu_ctx_install(struct agx_gpu *g, uint32_t id, uint32_t inv, uint32_t flags, uint64_t rec[2])
{
    agx_status st = agx_uat_ctx_install(&g->dev, &g->uctx[id - 1].uat, id, inv, flags, g->dev.os->tlbi_asid);

    agx_uat_ctx_record(&g->uctx[id - 1].uat, id, rec);
    if (st != AGX_OK)
        g->uctx[id - 1].ready = 0;
    else
        g->ctx_att |= 1ull << id;
    return st;
}

agx_status agx_gpu_ctx_park(struct agx_gpu *g, uint32_t id)
{
    struct agx_ksm_uctx *u;
    agx_status st;

    if (id == 0 || id > AGX_GPU_UCTX_N)
        return AGX_EINVAL;
    u = &g->uctx[id - 1];
    if (!u->ready || u->parked)
        return AGX_EINVAL;
    if (g->dev.os->tlbi_asid == NULL) {
        agx_log(g->dev.os, "agx: context %u cannot be parked: AGX UNRESOLVED(tlbi_asid under Windows): no CPU TLB invalidate by ASID, a record that is reused needs it; nothing changed\n", (unsigned)id);
        return AGX_EUNRESOLVED;
    }
    st = agx_uat_ctx_remove(&g->dev, &u->uat, id, AGX_UAT_INV_CPU, 0, g->dev.os->tlbi_asid);
    if (st != AGX_OK)
        return st;
    g->ctx_att &= ~(1ull << id);
    u->ready = 0;
    u->parked = 1;
    if (u->out_va != NULL) { /* the private compute OUT buffer (mapped in the user context): the last owner's words */
        uint64_t *q = (uint64_t *)u->out_va;

        for (size_t i = 0; i < g->ksm.b[AGX_KSM_B_OUT].bytes / 8; i++)
            q[i] = 0;
        agx_dcache_clean(g->dev.os, u->out_va, g->ksm.b[AGX_KSM_B_OUT].bytes);
    }
    return AGX_OK;
}

agx_status agx_gpu_ctx_unpark(struct agx_gpu *g, uint32_t id, uint64_t rec[2])
{
    struct agx_ksm_uctx *u;
    agx_status st;

    if (id == 0 || id > AGX_GPU_UCTX_N)
        return AGX_EINVAL;
    u = &g->uctx[id - 1];
    if (!u->parked)
        return AGX_EINVAL;
    st = agx_gpu_ctx_install(g, id, AGX_UAT_INV_CPU | AGX_UAT_INV_REPLACE, 0, rec);
    if (st == AGX_OK) {
        u->parked = 0;
        u->ready = 1;
    }
    return st;
}

agx_status agx_gpu_ctx_cycle(struct agx_gpu *g, uint32_t id)
{
    struct agx_ksm_uctx *u;
    agx_status st;

    if (id == 0 || id > AGX_GPU_UCTX_N)
        return AGX_EINVAL;
    u = &g->uctx[id - 1];
    if (!u->ready || u->parked || g->dev.os->tlbi_asid == NULL)
        return AGX_EINVAL;
    st = agx_uat_ctx_remove(&g->dev, &u->uat, id, AGX_UAT_INV_CPU, 0, g->dev.os->tlbi_asid);
    if (st == AGX_OK)
        st = agx_uat_ctx_install(&g->dev, &u->uat, id, AGX_UAT_INV_CPU, 0, g->dev.os->tlbi_asid);
    if (st != AGX_OK) { /* the record may be gone: the context is not handed a job again (the glue reports the request, the next CreateContext takes another slot) */
        g->ctx_att &= ~(1ull << id);
        u->ready = 0;
    }
    return st;
}

void agx_gpu_ctx_select(struct agx_gpu *g, uint32_t id)
{
    g->ctx_sel = id;
}

/* ---- SECNEXT: the read-only bank-1 leaf dump (`agxlog -B`, knob Bank1Dump), SECNEXT-DESIGN 4.1 (a). The caller holds the job mutex (nothing runs); only memory is read. ---- */

static void bank1_line(struct agx_gpu *g, const char *name, uint64_t fwva)
{
    const uint64_t pte = fwva != 0 ? agx_uat_leaf_pte(g->dev.uat, fwva) : 0;
    uint64_t pa = 0;
    enum agx_uat_class cls;
    _Bool b1;

    if (pte != 0)
        (void)agx_uat_pte_decode(pte, &pa, &cls, &b1);
    agx_log(g->dev.os, "agxkmd: bank1: %s fwva 0x%llx form2 0x%llx pte 0x%016llx idx %d class %s pa 0x%llx\n", name, (unsigned long long)fwva, (unsigned long long)agx_bank1_form2(fwva),
            (unsigned long long)pte, pte != 0 ? (int)agx_bank1_pte_idx(pte) : -1, pte != 0 ? agx_bank1_class_name(pte) : "unmapped", (unsigned long long)(pte & AGX_UAT_PA_MASK));
}

void agx_gpu_bank1_dump(struct agx_gpu *g, const struct agx_gpu_rctx_pool *pool)
{
    static const struct { const char *name; enum agx_fwinit_res r; } fwb[] = {
        {"CFG", AGX_FWRES_CFG}, {"RECORD", AGX_FWRES_RECORD}, {"BLOCK", AGX_FWRES_BLOCK}, {"T2", AGX_FWRES_T2}, {"T1", AGX_FWRES_T1}, {"E4", AGX_FWRES_E4},
    };
    struct agx_bank1_hist h;
    char nm[24];

    if (g == NULL || g->dev.uat == NULL)
        return;
    agx_log(g->dev.os, "agxkmd: bank1: begin (read only)\n");
    for (unsigned i = 0; i < sizeof fwb / sizeof fwb[0]; i++)
        bank1_line(g, fwb[i].name, g->fw.res[fwb[i].r].fwva);
    for (unsigned ep = 0; ep < AGX_RTKIT_NSHMEM; ep++)
        if (g->rtkit.shmem[ep].bytes != 0 && g->rtkit.shmem[ep].gpu_va != 0) {
            nm[0] = 'R'; nm[1] = 'T'; nm[2] = 'K'; nm[3] = (char)('0' + ep / 10); nm[4] = (char)('0' + ep % 10); nm[5] = 0;
            bank1_line(g, nm, g->rtkit.shmem[ep].gpu_va);
        }
    for (unsigned k = 0; pool != NULL && k < AGX_GPU_RCTX_SLOTS; k++) {
        const struct agx_gpu_rctx *rc = &pool->rc[k];

        if (pool->state[k] != AGX_RSLOT_LIVE || !rc->ready)
            continue;
        nm[0] = 'S'; nm[1] = (char)('0' + k % 10); nm[2] = '.'; nm[3] = 'T'; nm[4] = 'A'; nm[5] = 0;
        bank1_line(g, nm, rc->rnd.lay.fw[AGX_RB_TA]);
        nm[3] = 'P'; nm[4] = 'M'; nm[5] = 'S'; nm[6] = 0;
        bank1_line(g, nm, rc->rnd.lay.fw[AGX_RB_PMS]);
    }
    agx_bank1_hist_walk(g->dev.uat, &h);
    agx_log(g->dev.os, "agxkmd: bank1: leaves %u idx0 %u idx4 %u idx6 %u other %u (first other: va 0x%llx pte 0x%016llx)\n", (unsigned)h.leaves, (unsigned)h.idx0, (unsigned)h.idx4, (unsigned)h.idx6,
            (unsigned)h.other, (unsigned long long)h.other_va, (unsigned long long)h.other_pte);
    agx_log(g->dev.os, "agxkmd: bank1: end\n");
}
