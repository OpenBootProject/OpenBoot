/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* S10: the DVFS guard and the later-wake demand reset, moved from the EL2 monitor (agx_fwboot.c dvfs_guard, wake_reset_after, wr_state, wr_wait_parked, dvfs_pb,
 * dvfs_cfg, gfx1_crash). The decisions are the bodies of the old functions; the LOG calls became fields of the result (see agx_gpu_job.h). No OS include. */
#include "agx_gpu_job.h"

uint8_t *agx_gpu_dvfs_pb(struct agx_gpu *g)
{
    uint8_t *pb = (uint8_t *)g->fw.res[AGX_FWRES_T1].va + g->fw.t1_off[AGX_FWINIT_T1_HW];

    agx_dcache_clean(g->dev.os, pb, 0x12728);
    return pb;
}

uint8_t *agx_gpu_dvfs_cfg(struct agx_gpu *g)
{
    uint8_t *c = g->fw.res[AGX_FWRES_CFG].va;

    agx_dcache_clean(g->dev.os, c, 0x1000);
    return c;
}

int agx_gpu_gfx1_crash(struct agx_gpu *g, struct agx_dvfs_crash *o)
{
    const struct agx_rtkit_offer *off = &g->fw1.rtkit.crashlog_offer;
    const uint8_t *p;
    int r;

    if (g->bu.fw1 == NULL || !g->fw1.stage || !off->seen)
        return -2;
    p = agx_map_phys(g->dev.os, off->addr, AGX_CRASH_BYTES);
    if (p == NULL)
        return -2;
    r = agx_dvfs_crash_decode(p, AGX_CRASH_BYTES, o);
    agx_unmap_phys(g->dev.os, (void *)p, AGX_CRASH_BYTES);
    return r;
}

/* ---- the DVFS guard ---- */

int agx_gpu_dvfs_guard(struct agx_gpu *g, uint32_t force, struct agx_gpu_verdict *out)
{
    const uint8_t *pb, *c;
    uint64_t q, t0, t1 = 0, k0;
    uint32_t cur, sub;
    int v, tick = -1, parked;

    *out = (struct agx_gpu_verdict){0};
    out->v = AGX_DVFS_OK;
    out->reason = agx_dvfs_check3_name(AGX_DVFS_OK);
    out->note = AGX_GUARD_UNJUDGED;
    out->tick = -1;
    if (g->fw.res[AGX_FWRES_T1].va == NULL || g->fw.res[AGX_FWRES_CFG].va == NULL)
        return AGX_DVFS_OK;
    pb = agx_gpu_dvfs_pb(g);
    c = agx_gpu_dvfs_cfg(g);
    q = agx_dvfs_get64(pb, AGX_DVFS_PB_QUANTUM);
    out->q = q;
    if (q != 0) { /* a crashed GFX1 cannot power the job (lq5-e2: TIMEOUT, stamp 0); the force word does not override this */
        struct agx_dvfs_crash o;

        if (agx_gpu_gfx1_crash(g, &o) == 1) {
            out->v = AGX_DVFS_GFX1_CRASHED;
            out->reason = agx_dvfs_check3_name(AGX_DVFS_GFX1_CRASHED);
            out->note = AGX_GUARD_CRASHED;
            out->crash_pc = o.pc;
            return AGX_DVFS_GFX1_CRASHED;
        }
    }
    cur = agx_dvfs_get32(pb, AGX_DVFS_PB_CUR);
    sub = agx_dvfs_get32(pb, AGX_DVFS_PB_DUTY);
    parked = agx_dvfs_parked_off(q, agx_dvfs_get32(c, AGX_DVFS_CFG_PWRMGT), cur, sub);
    out->cur = cur;
    out->sub = sub;
    out->parked = parked != 0;
    if (parked) {
        /* idle power-off: the tick is disarmed by the firmware (F1:0xec18:266), so its clock is not judged; DRAM only, no GPU register */
    } else if (q != 0) { /* the tick must be running: two reads of its clock 2 ms (about 7 quanta) apart */
        const uint64_t hz = agx_tick_hz(g->dev.os);

        t0 = agx_dvfs_get64(pb, AGX_DVFS_PB_T_LAST);
        k0 = agx_now_ticks(g->dev.os);
        if (g->compl_mode != 0 && hz != 0 && g->guard_t_seen != 0 && t0 != g->guard_t_seen && k0 - g->guard_k_seen < hz * AGX_GUARD_REUSE_MS / 1000u) {
            /* CompletionMode 1 (COMPLETION-IRQ.md section 5): the clock word moved since the last check that saw it run, and that check is younger than AGX_GUARD_REUSE_MS: the tick ran in between,
             * so the spin that would prove the same thing is skipped (the crash decode above ran regardless). The previous word is kept as t0 so the verdict line shows what was compared. */
            g->cstat.guard_skips++;
            tick = 1;
            out->ticked = 1;
            out->t0 = g->guard_t_seen;
            out->t1 = t0;
            g->guard_t_seen = t0;
            g->guard_k_seen = k0;
        } else {
            /* early exit: the tick comes every quantum (about 260 us), so the first changed clock word proves it runs; the full 2 ms is waited only for a tick that does not show */
            t1 = t0;
            for (unsigned w = 0; w < 100u && t1 == t0; w++) {
                agx_udelay(g->dev.os, 20);
                pb = agx_gpu_dvfs_pb(g);
                t1 = agx_dvfs_get64(pb, AGX_DVFS_PB_T_LAST);
            }
            tick = agx_dvfs_tick_moved(t0, t1, q, agx_now_ticks(g->dev.os) - k0);
            out->ticked = 1;
            out->t0 = t0;
            out->t1 = t1;
            g->cstat.guard_spins++;
            g->guard_t_seen = tick == 1 ? t1 : 0; /* a tick that did not show clears the proof */
            g->guard_k_seen = agx_now_ticks(g->dev.os);
        }
    }
    out->tick = tick;
    out->lim1 = agx_dvfs_get32(c, AGX_DVFS_CFG_LIM1); /* read after the 2 ms delay, as the monitor's guard did before it moved here (F7 of review 2) */
    out->pwrmgt = agx_dvfs_get32(c, AGX_DVFS_CFG_PWRMGT);
    out->min_cap = agx_dvfs_min_cap(pb, c);
    out->mode = agx_dvfs_get32(pb, AGX_DVFS_PB_MODE);
    out->target = agx_dvfs_get32(pb, AGX_DVFS_PB_TARGET);
    v = agx_dvfs_kick_check5(q, out->min_cap, out->mode, out->target, tick, force,
                             out->lim1, out->pwrmgt, cur, sub);
    out->v = v;
    out->reason = agx_dvfs_check3_name(v);
    if (v != AGX_DVFS_OK)
        out->note = AGX_GUARD_REFUSED;
    else if (parked && out->lim1 == 0)
        out->note = AGX_GUARD_SAFE_PARKED;
    else if (q != 0 && out->lim1 == 0)
        out->note = AGX_GUARD_SAFE_QUANTUM;
    else if (q != 0 || out->pwrmgt != 0)
        out->note = AGX_GUARD_FORCED;
    else
        out->note = AGX_GUARD_OK;
    return v;
}

int agx_gpu_dvfs_guard_retry(struct agx_gpu *g, uint32_t force, struct agx_gpu_verdict *out, struct agx_gpu_verdict *first, unsigned *tries)
{
    unsigned n = 0;
    int v;

    for (;;) {
        v = agx_gpu_dvfs_guard(g, force, out);
        n++;
        if (n == 1 && first != NULL)
            *first = *out;
        if (v == AGX_DVFS_OK || v == AGX_DVFS_GFX1_CRASHED || n >= AGX_GUARD_RETRIES)
            break;
        agx_udelay(g->dev.os, AGX_GUARD_RETRY_US);
    }
    if (tries != NULL)
        *tries = n;
    return v;
}

void agx_gpu_guard_log(struct agx_gpu *g, const char *what, const struct agx_gpu_verdict *v)
{
    agx_log(g->dev.os, "agx: %s: DVFS guard inputs: q 0x%llx cur %u sub %u pwrmgt %u lim1 %u parked %d tick %d (read %d) t0 0x%llx t1 0x%llx mode %u target %u mincap %u: %s (class %d)\n", what,
            (unsigned long long)v->q, (unsigned)v->cur, (unsigned)v->sub, (unsigned)v->pwrmgt, (unsigned)v->lim1, (int)v->parked, v->tick, (int)v->ticked, (unsigned long long)v->t0,
            (unsigned long long)v->t1, (unsigned)v->mode, (unsigned)v->target, (unsigned)v->min_cap, v->reason, v->v);
}

_Bool agx_gpu_kick_allowed(struct agx_gpu *g)
{
    struct agx_gpu_verdict v;

    return agx_gpu_dvfs_guard(g, 0, &v) == AGX_DVFS_OK;
}

/* ---- the later-wake demand reset (agx_dvfs.h; wake-cost-report.md section 5) ----
 * Called when a busy chain is complete: wait for the firmware to park the GPU (PB+0x38 = 0, PB+0x10 = 4, DRAM words only), and when PB+0xbd4 is above the base PB+0xb94
 * reset it, so that the next wake runs the full boost ladder: mode 1 sends the short job (a wake, the job, the park again), mode 2 writes the word. Never runs without
 * idle-off or for a GPU that does not park within AGX_WAKE_RESET_PARK_MS (the next call tries again). */
static _Bool wr_state(struct agx_gpu *g, uint32_t *demand, uint32_t *base)
{
    const uint8_t *pb = agx_gpu_dvfs_pb(g), *c = agx_gpu_dvfs_cfg(g);
    const uint64_t q = agx_dvfs_get32(pb, AGX_DVFS_PB_QUANTUM) | (uint64_t)agx_dvfs_get32(pb, AGX_DVFS_PB_QUANTUM + 4) << 32;

    *demand = agx_dvfs_get32(pb, AGX_DVFS_PB_PERF_REQ);
    *base = agx_dvfs_get32(pb, AGX_DVFS_PB_PERF_BASE);
    return agx_dvfs_parked_off(q, agx_dvfs_get32(c, AGX_DVFS_CFG_PWRMGT), agx_dvfs_get32(pb, AGX_DVFS_PB_CUR), agx_dvfs_get32(pb, AGX_DVFS_PB_DUTY));
}

/* the monitor's pump: the wait hook, then agx_gpu_wait with the host's step hook and drain counter */
static uint32_t wr_pump(struct agx_gpu *g, const struct agx_gpu_hooks *w, uint32_t ms, agx_gpu_done_fn done)
{
    uint32_t ev = 0;

    if (w != NULL && w->wait_begin != NULL)
        w->wait_begin(w->ctx);
    return agx_gpu_wait(g, ms, done, w != NULL ? w->step : NULL, w != NULL ? w->ctx : NULL, &ev, w != NULL ? w->drained : NULL);
}

static _Bool wr_never(struct agx_gpu *g)
{
    (void)g;
    return 0;
}

static _Bool wr_wait_parked(struct agx_gpu *g, const struct agx_gpu_hooks *w, uint32_t *waited)
{
    uint32_t d, b;

    while (!wr_state(g, &d, &b)) {
        if (*waited >= AGX_WAKE_RESET_PARK_MS || agx_faulted(g->dev.os) || g->dev.sapt_fatal)
            return 0;
        *waited += wr_pump(g, w, 1, wr_never);
    }
    return 1;
}

void agx_gpu_wake_reset_after(struct agx_gpu *g, const struct agx_gpu_wr_hooks *h, struct agx_gpu_wr_res *res)
{
    const struct agx_gpu_hooks *w = h != NULL ? h->wait : NULL;
    uint32_t waited = 0, demand = 0, base = 0, t;
    unsigned kidx;
    enum agx_wake_reset_act act;
    agx_status st;

    *res = (struct agx_gpu_wr_res){0};
    res->outcome = AGX_WR_SKIP;
    if (g->wr.mode == AGX_WAKE_RESET_OFF || !g->fw.params.pwr_idle_off || g->fw.res[AGX_FWRES_T1].va == NULL || g->fw.res[AGX_FWRES_CFG].va == NULL)
        return;
    for (;;) {
        /* read the state into the locals first: as call arguments the order of wr_state and of the reads of demand / base is unspecified (compilers that evaluate right to left passed 0 / 0) */
        const _Bool parked = wr_state(g, &demand, &base);

        act = agx_wake_reset_decide(&g->wr, parked, demand, base);
        if (act != AGX_WRESET_WAIT)
            break;
        if (waited >= AGX_WAKE_RESET_PARK_MS || agx_faulted(g->dev.os) || g->dev.sapt_fatal) {
            res->outcome = AGX_WR_NOT_PARKED;
            res->waited = waited;
            res->demand = demand;
            res->base = base;
            return;
        }
        waited += wr_pump(g, w, 1, wr_never);
    }
    res->waited = waited;
    res->demand = demand;
    res->base = base;
    if (act == AGX_WRESET_NONE) {
        res->outcome = AGX_WR_NOTHING;
        return;
    }
    if (act == AGX_WRESET_WORD) {
        volatile uint32_t *p = (volatile uint32_t *)(agx_gpu_dvfs_pb(g) + AGX_DVFS_PB_PERF_REQ);

        *p = base;
        agx_dcache_clean(g->dev.os, (const void *)p, 4);
        agx_wake_reset_issued(&g->wr);
        res->outcome = AGX_WR_WORD;
        res->readback = agx_dvfs_get32(agx_gpu_dvfs_pb(g), AGX_DVFS_PB_PERF_REQ);
        return;
    }
    kidx = agx_ktab_any(AGX_WAKE_RESET_KERN) != NULL ? AGX_WAKE_RESET_KERN : AGX_WAKE_RESET_KERN_FALLBACK;
    res->kidx = kidx;
    if (agx_ktab_any(kidx) == NULL) {
        res->outcome = AGX_WR_NO_KERN;
        return;
    }
    g->ksm.cl_code = g->ksm.cl_usc = 0; /* the plain job: none of kern's experiment variants */
    g->ksm.cl_grp = 0;
    g->ksm.cl_uma = 0;
    g->ksm.cl_rpv = 0;
    g->ksm.cl_fast = 0;
    g->ksm.cl_jobid = 0;
    g->ksm.cl_nbank = 0;
    (void)agx_gpu_next_stamp(g);
    agx_wake_reset_issued(&g->wr);
    st = agx_ksm_ktab_send(&g->dev, &g->ksm, g->nop_v, kidx);
    if (st != AGX_OK) {
        res->outcome = AGX_WR_JOB_NOT_SENT;
        res->st = st;
        return;
    }
    t = wr_pump(g, w, 3000, agx_gpu_nop_done);
    if (g->rings) {
        uint32_t d = agx_gpu_drain_both(g);

        if (w != NULL && w->drained != NULL)
            *w->drained += d;
    }
    res->t = t;
    res->done = agx_gpu_nop_done(g);
    res->outcome = res->done ? AGX_WR_JOB_DONE : AGX_WR_JOB_NOT_DONE;
    if (h != NULL && h->job_waited != NULL)
        h->job_waited(h->ctx, res);
    if (!res->done)
        return;
    waited = 0;
    res->parked_again = wr_wait_parked(g, w, &waited);
    res->waited2 = waited;
    res->demand_now = agx_dvfs_get32(agx_gpu_dvfs_pb(g), AGX_DVFS_PB_PERF_REQ);
}
