/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The first-light sequence for a kernel driver (S13a): see agx_gpu_light.h. Only calls of the shared device functions; no OS include. */
#include "agx_gpu_light.h"
#include "agx_gpu_job.h"

_Bool agx_gpu_light_adt_complete(const struct agx_gpu_adt_power *a)
{
    /* every value the bits of AGX_GPU_START_WORD read: bit 256 + 0x10000000 the perf tables, 512 the three fill words, 1024 the sample period */
    return a->perf_valid && a->perf_n != 0 && a->num_states_valid && a->base_pstate_valid && a->aic_clks_valid && a->sample_ms_valid;
}

/* The M5 Pro's /arm-io/sgx power values (macOS ioreg, gate9-power-prep-report.md section 3; hw dvfs-hw-report.md: perf-states first pair 0x14257880 = 338000000 Hz, len 224 = bin 0 then bin 1):
 * perf-state-count 14 (state 0 = off, 1..13 run states), gpu-num-perf-states 13, gpu-perf-base-pstate 1, gpu-pwr-sample-period-aic-clks 0x30d40, gpu-power-sample-period 8. Both voltage bins run the same MHz.
 * Used when the guest has no ADT (the _DSM carries no row for these): without them the start word 818941774 loses its fill and controller bits (rec30 of h-c3) and a 3D job hangs. */
void agx_gpu_light_adt_m5pro(struct agx_gpu_adt_power *a)
{
    static const uint32_t mhz[14] = {0, 338, 486, 636, 796, 888, 988, 1084, 1182, 1278, 1374, 1470, 1578, 1620};

    *a = (struct agx_gpu_adt_power){0};
    a->perf_valid = 1;
    a->perf_n = 14;
    for (unsigned i = 0; i < 14; i++)
        a->perf_mhz[i] = a->perf_mhz1[i] = mhz[i];
    a->num_states_valid = a->base_pstate_valid = a->aic_clks_valid = a->sample_ms_valid = 1;
    a->num_states = 13;
    a->base_pstate = 1;
    a->aic_clks = 0x30d40;
    a->sample_ms = 8;
}

void agx_gpu_light_inputs(struct agx_gpu_in *in, const struct agx_gpu_light_cfg *c)
{
    static const struct agx_gpu_adt_power none = {0};

    /* the zeroed struct is the monitor's `memset(in, 0, ...)` of inputs(); the budget and snapshot fields are monitor-only */
    *in = (struct agx_gpu_in){0};
    in->gfx_base = c->gfx_base;
    in->gfx_len = c->gfx_len;
    in->asc_base = c->asc_base;
    in->handoff_pa = c->handoff_pa;
    in->handoff_size = c->handoff_size;
    in->shl2_pa = c->shl2_pa;
    in->shl2_size = c->shl2_size;
    in->fwroot_pa = c->fwroot_pa;
    in->regwin_fwva = AGX_MM_REGWIN_BASE;       /* first fit of gart record 10 (INFERRED, boots) */
    in->rtkit_buf_flags = 0x3;                  /* kext flags 0x3 for an RTKit endpoint buffer (HWQ-A18, boots) */
    in->shl2_write_ok = 1;                      /* H1B-MEM2 read the page all zero */
    in->pio_regions = 1;                        /* run gpu-real-m1h: region 0x1f is dereferenced; #20: 0x35 or GFX1 crashes in recovery power-off */
    in->init_magic = AGX_INIT_MAGIC_3514_60;    /* the resident image is RTKit 3514.60.8 */
    /* The word bits through the one decode the EL2 monitor uses. A partly valid ADT set is treated as not valid: a controller with some of its words (caps without the AFR
     * table, a perf-percent table without the MHz tables) is what word 1614 was ruled out for, so the fill then stays off as a whole (AGX UNRESOLVED(adt-power-tables)). */
    agx_gpu_in_from_word(in, AGX_GPU_START_WORD, agx_gpu_light_adt_complete(&c->adt) ? &c->adt : &none);
    if (c->perf_floor != 0 && in->pwr_fill)     /* PERF.md section 10: PerfFloor (agx_dvfs_fill_floor clamps it to base..top) */
        in->dvfs_floor = c->perf_floor & 15u;
    in->ksm_gen_valloc = c->ksm_gen_valloc;     /* bit 128, the glue's choice (agxsys 1: the driver's VA allocator, M3C-WIN2); not part of AGX_GPU_START_WORD */
}

agx_status agx_gpu_light_start(struct agx_gpu *g, agx_os *os, const struct agx_gpu_light_cfg *c)
{
    struct agx_gpu_in in;
    agx_status st;

    if (g->ready || g->uat.fw_live) {
        agx_log(os, "agx: start refused: one attempt per boot (the firmware may be live)\n");
        return AGX_EPOLICY;
    }
    if (c->winram_top == 0 && !c->read_only) {
        agx_log(os, "agx: start refused: the Windows-owned-RAM bound is not available (S1-B)\n");
        return AGX_EINVAL;
    }
    if (!agx_gpu_light_adt_complete(&c->adt))
        agx_log(os, "agx: AGX UNRESOLVED(adt-power-tables): the ADT power values are not valid, the power fill and the controller bits of word %llu stay off (start effectively word 78/206 class, not cleared for render on hardware)\n",
                (unsigned long long)AGX_GPU_START_WORD);
    agx_gpu_light_inputs(&in, c);
    if (agx_gpu_setup(g, os, &in, c->winram_top) != 0) {
        agx_log(os, "agx: start refused: the VA allocator or the core config was refused\n");
        return AGX_EINVAL;
    }
    g->bu.logbuf = agx_logbuf_armed(c->logbuf) ? c->logbuf : NULL; /* as both old glues set it: published by the ladder, NULL when not armed */
    if (c->read_only)
        g->bu.armed = 0; /* the ladder stops after the read-only probe */
    st = agx_gpu_bringup(g);
    if (st != AGX_OK) {
        agx_log(os, "agx: ladder stopped at %s: status %d\n", g->bu.stop ? g->bu.stop : "?", (int)st);
        return st;
    }
    if (!g->ready)
        return AGX_EIO; /* the ladder said OK but an access fault was latched */
    agx_gpu_after_ready(g, AGX_WAKE_RESET_OFF);
    return AGX_OK;
}

agx_status agx_gpu_light_queue_setup(struct agx_gpu *g, uint32_t ms)
{
    uint32_t ev = 0, dr = 0, steps = 0;
    agx_status st;

    if (!g->ready || !g->ksm_on)
        return AGX_EPOLICY;
    st = agx_gpu_queue_setup(g, AGX_DM_CL, ms, NULL, NULL, &ev, &dr, &steps);
    if (st != AGX_OK)
        return st;
    return g->dm_done ? AGX_OK : AGX_ETIMEDOUT;
}

/* The DVFS guard before a kick (S10, agx_gpu_job.c): a refused kick is logged and not sent. The guard takes about 2 ms (two reads of the GFX1 tick clock, agx_udelay) and must
 * therefore run at PASSIVE_LEVEL, as every caller of these functions does. The force word is never used by a driver. */
static _Bool light_kick_ok(struct agx_gpu *g, const char *what)
{
    struct agx_gpu_verdict v;
    unsigned tries = 0;

    /* With the power fill and the controller words on (the M5 Pro values), the GFX1 tick clock needs a moment after the start before the guard sees it move (h-c7: the first compute
     * kick right after the start was refused, the render 1 s later passed). A refused verdict is judged again up to 20 times, 5 ms apart (100 ms in all); a crashed GFX1 never recovers and is final. */
    for (;;) {
        if (agx_gpu_dvfs_guard(g, 0, &v) == AGX_DVFS_OK)
            return 1;
        if (v.v == AGX_DVFS_GFX1_CRASHED || ++tries >= 20)
            break;
        agx_udelay(g->dev.os, 5000);
    }
    agx_log(g->dev.os, "agxsys: %s: kick refused by the DVFS guard after %u judgement(s): %s (class %d), nothing was sent\n", what, tries + 1, v.reason, v.v); /* "agxsys:" so the P-LOG keeps it */
    return 0;
}

agx_status agx_gpu_light_compute(struct agx_gpu *g, uint32_t kidx, uint32_t ms, struct agx_gpu_light_job *res)
{
    struct agx_gpu_compute_res r;
    struct agx_ktab_res v;
    _Bool retried = 0;
    const struct agx_ktab_ent *e = agx_ktab_any(kidx);

    res->outcome = AGX_GPU_JOB_HUNG;
    res->bad = res->stray = res->steps = 0;
    if (!g->ready || !g->ksm_on || !g->dm_done || !g->ksm.gen_layout)
        return AGX_EPOLICY;
    if (e == NULL) {
        agx_log(g->dev.os, "agx: compute: AGX UNRESOLVED(ktab-window): kernel %u is not in the kernel table of this build: the table has no such entry, or the build defines an AGX_KTAB_WIN window that leaves it out (the kernel driver defines none)\n", (unsigned)kidx);
        return AGX_EUNRESOLVED;
    }
    if (!light_kick_ok(g, "compute")) {
        res->outcome = AGX_GPU_JOB_NOT_SENT;
        return AGX_EPOLICY;
    }
    (void)agx_gpu_hw_config_once(g);
    res->outcome = agx_gpu_compute_run(g, kidx, ms, NULL, &retried, &r);
    res->steps = r.steps;
    switch (res->outcome) {
    case AGX_GPU_JOB_DONE:
        break;
    case AGX_GPU_JOB_NOT_SENT:
        return r.send_st;
    default:
        return AGX_ETIMEDOUT;
    }
    if (r.faulted) /* a UAT fault was counted while the job ran */
        return AGX_EIO;
    agx_dcache_inval(g->dev.os, g->ksm.b[AGX_KSM_B_OUT].va, g->ksm.b[AGX_KSM_B_OUT].bytes); /* the GPU wrote it */
    (void)agx_ktab_check(kidx, (const uint8_t *)g->ksm.b[AGX_KSM_B_OUT].va, &v);
    res->bad = v.bad;
    res->stray = v.stray;
    return v.bad == 0 && v.stray == 0 ? AGX_OK : AGX_EIO;
}

#ifndef AGX_RENDER_OFF
/* The common start of every render job of the driver (agx_gpu_light_render and the container path of agx_rndjob.c): ready device with KSM, dm ring and range-6 buffers; the partial-render latch; the DVFS
 * guard (PASSIVE_LEVEL, ~2 ms); the driver's heap policy (a heap allocated before keeps its size, and only gets the growth service when it has a pool); agx_rnd_alloc; the TA / 3D queues. `what` names the
 * caller in the guard's refusal line. outcome (may be NULL) = NOT_SENT when the latch or the guard refused. */
agx_status agx_gpu_light_render_prepare(struct agx_gpu *g, uint32_t ms, const char *what, enum agx_gpu_job_outcome *outcome)
{
    agx_status st;

    if (!g->ready || !g->ksm_on || !g->dm_done || !g->ksm.gpu_r6)
        return AGX_EPOLICY;
    (void)agx_gpu_selfstop_latch(g, "light render"); /* KMDLATCH K2 */
    if (g->partial_latched) {
        if (outcome)
            *outcome = AGX_GPU_JOB_NOT_SENT;
        agx_log(g->dev.os, "agx: render refused: an earlier job left a state that is not understood: AGX UNRESOLVED(partial-state), no render job runs until the next boot\n");
        return AGX_EPOLICY;
    }
    if (!light_kick_ok(g, what)) {
        if (outcome)
            *outcome = AGX_GPU_JOB_NOT_SENT;
        return AGX_EPOLICY;
    }
    { /* the driver's heap policy (agx_gpu_render_policy_driver): the heap is allocated here only when no one did it before; an allocated heap keeps its size and only gets the growth service when it has a pool.
       * The caller's knobs below come after the policy and win. */
        const struct agx_gpu_render_policy pol = agx_gpu_render_policy_driver();

        if (!g->rnd.allocated)
            agx_gpu_render_policy_apply_create(&g->rnd.cfg, &pol);
        else
            (void)agx_gpu_render_policy_apply_run(&g->rnd.cfg, &pol);
    }
    if (!g->rnd.allocated) {
        st = agx_rnd_alloc(&g->dev, &g->mm, &g->ksm, &g->rnd);
        if (st != AGX_OK)
            return st;
    }
    if (!g->rnd.queues) {
        uint32_t ev = 0, dr = 0, steps = 0;

        st = agx_gpu_render_queues(g, ms, &ev, &dr, &steps);
        if (st != AGX_OK)
            return st;
        if (!g->rnd.queues)
            return AGX_ETIMEDOUT;
    }
    return AGX_OK;
}

agx_status agx_gpu_light_render(struct agx_gpu *g, const void *replay, size_t len, const struct agx_gpu_light_knob *knobs, unsigned nknobs, uint32_t job_n, uint32_t ms,
                                struct agx_gpu_light_render *res)
{
    struct agx_gpu_job_res jr;
    agx_status st;

    res->done = 0;
    res->steps = res->faults = res->new_faults = 0;
    res->rec_after = -1;
    res->partial_renders = 0;
    res->partial_rec = AGX_PREC_NONE;
    res->outcome = AGX_GPU_JOB_HUNG;
    if (replay == NULL || len == 0) {
        agx_log(g->dev.os, "agx: render: AGX UNRESOLVED(replay-source): no replay set bytes were given\n");
        return AGX_EUNRESOLVED;
    }
    st = agx_gpu_light_render_prepare(g, ms, "render", &res->outcome);
    if (st != AGX_OK)
        return st;
    for (unsigned i = 0; i < nknobs; i++)
        if (agx_rnd_cfg_set(&g->rnd.cfg, knobs[i].id, knobs[i].v) != AGX_OK)
            return AGX_EINVAL;
    st = agx_gpu_render_stage(g, replay, len, 1);
    if (st != AGX_OK)
        return st;
    agx_gpu_render_job(g, job_n, ms, NULL, &jr);
    if (!jr.sent) {
        res->outcome = AGX_GPU_JOB_NOT_SENT;
        return jr.send_st;
    }
    res->done = jr.done;
    res->steps = jr.steps;
    res->faults = jr.faults;
    res->new_faults = jr.new_faults;
    res->rec_after = jr.rec_after;
    res->outcome = jr.done ? AGX_GPU_JOB_DONE : AGX_GPU_JOB_HUNG;
    if (!jr.done)
        return AGX_ETIMEDOUT;
    if (jr.s1_70 != 0 && jr.rec_after <= 0 && jr.new_faults == 0) { /* the first TA job after this one (any context, any queue) hangs without the level-1 recovery; the job itself succeeded */
        res->partial_renders = jr.s1_70;
        res->partial_rec = agx_gpu_partial_recover(g, jr.s1_70, g->prec_obs);
        if (res->partial_rec != AGX_PREC_DONE) {
            g->partial_latched = 1; /* the state a partial render left is still there: no job may follow */
            agx_log(g->dev.os, "agx: render: the level-1 recovery after %u partial render(s) did not complete: AGX UNRESOLVED(partial-state), later render jobs are refused until the next boot\n", (unsigned)jr.s1_70);
            return AGX_EIO;
        }
    }
    return AGX_OK;
}
#endif

agx_status agx_gpu_light_stop(struct agx_gpu *g)
{
    agx_log(g->dev.os, "agx: stop refused: AGX UNRESOLVED(restart): a restart within one boot does not work on hardware (#1662, #1846, #1854, #1860); the firmware stays live\n");
    return AGX_EPOLICY;
}
