// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* cpuperf_policy.c: launch and runtime policy, any-vCPU dead-man (design D§5.4.4, D§5.5, D§13 A2-A5;
 * ). See cpuperf_policy.h.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with
 * EL2-backed registers), later a native Windows driver. */
#include "cpuperf_policy.h"

/* Safety bound of the launch spin in addition to the 400 us of the caller's clock: a clock that
 * does not advance must not hang the boot core. A software bound, not a hardware value. */
#define LAUNCH_SPIN_MAX_CHECKS 1000000u

static const u8 launch_order[CPUPERF_POL_MAX_CLUSTERS] = {1, 0, 2, 3}; /* D§5.4.4: cluster 1 first */

const char *cpuperf_why_str(enum cpuperf_why w)
{
    switch (w) {
    case CPF_OK:
        return "ok";
    case CPF_NO_WRITE_BUILD:
        return "no-write-build";
    case CPF_CONVENTION:
        return "convention";
    case CPF_NOT_ARMED:
        return "not-armed";
    case CPF_NO_SVC:
        return "no-service-core";
    case CPF_MCC_CTRL:
        return "mcc_ctrl";
    case CPF_STEP0:
        return "launch-0";
    }
    return "?";
}

static void inc(u32 *c)
{
    if (*c != 0xffffffffu)
        (*c)++;
}

static struct psc_cluster psc_of(const struct cpuperf_cluster_desc *d)
{
    struct psc_cluster c = {d->psc_pa, d->nstates};
    return c;
}

/* ---- state shared by the judging vCPU (cpuperf_deadman) and the runtime host (cpuperf_runtime_step), final-review S-8 ----
 * raised and raise_issued: stored only by launch_one on the boot core, before the release hand-over; loaded on both
 * cores. deadman: stored only by the judging vCPU, loaded by the runtime host. Every access is an __atomic one (see the header). */

/* raised || raise_issued: the cluster is in the dead-man mask. */
static bool in_deadman_mask(const struct cpuperf_cl_state *s)
{
    return __atomic_load_n(&s->raised, __ATOMIC_RELAXED) || __atomic_load_n(&s->raise_issued, __ATOMIC_RELAXED);
}

static bool deadman_latched(const struct cpuperf_policy *p)
{
    return __atomic_load_n(&p->deadman, __ATOMIC_ACQUIRE);
}

static void fault(struct cpuperf_cl_state *s)
{
    s->fault = 1;
    s->pending = 0;
    s->pend_polls = 0;
    inc(&s->faults);
}

void cpuperf_policy_init(struct cpuperf_policy *p, const struct cpuperf_cluster_desc *cl, u8 ncl,
                         const struct psc_io *io)
{
    u8 *b = (u8 *)p;
    for (u32 i = 0; i < sizeof(*p); i++)
        b[i] = 0;
    p->cl = cl;
    p->ncl = (cl && ncl <= CPUPERF_POL_MAX_CLUSTERS) ? ncl : 0;
    p->io = io;
    for (u32 i = 0; i < CPUPERF_POL_MAX_CLUSTERS; i++) {
        struct cpuperf_cl_state *s = &p->st[i];
        s->boot_idx = s->cur_idx = s->target = s->at_idx = s->pend_idx = CPUPERF_IDX_UNKNOWN;
        p->ca[i].cap = p->ca[i].req = p->ca[i].want = p->ca[i].cur = p->ca[i].resync_idx = p->ca[i].issued = p->ca[i].from = CPUPERF_IDX_UNKNOWN;
    }
}

enum cpuperf_why cpuperf_launch_plan(const struct cpuperf_policy *p, enum guard_mode gm, u8 targets[4])
{
    enum cpuperf_why why = CPF_OK;
    if (p->launch_step != 1 && p->launch_step != 2)
        why = CPF_STEP0;
    else if (!p->write_build)
        why = CPF_NO_WRITE_BUILD;
    else if (!p->convention_ok)
        why = CPF_CONVENTION;
    else if (gm != GUARD_NORMAL)
        why = CPF_NOT_ARMED;
    else if (!p->svc_present)
        why = CPF_NO_SVC;
    else if (p->launch_step == 2 && !p->p_raise_allowed)
        why = CPF_MCC_CTRL; /* A2 */

    for (u32 i = 0; i < CPUPERF_POL_MAX_CLUSTERS; i++) {
        u8 t = p->st[i].boot_idx;
        if (why == CPF_OK && i < p->ncl && p->cl[i].nstates > 0 && (!p->cl[i].is_p || p->launch_step == 2)) {
            t = CPUPERF_CEIL_IDX;
            if (t > p->cl[i].nstates - 1)
                t = p->cl[i].nstates - 1;
        }
        targets[i] = t;
    }
    return why;
}

/* [4:0] - 2 of a word that is idle and inside [2, nstates + 1]; UNKNOWN otherwise. */
static u8 idx_of(const struct cpuperf_cluster_desc *d, u64 v)
{
    if (v & (PSC_BUSY | PSC_APSC_PND))
        return CPUPERF_IDX_UNKNOWN;
    u64 low = v & PSC_IDX;
    if (d->nstates == 0 || d->nstates > PSC_MAX_STATES || low < 2 || low > (u64)d->nstates + 1)
        return CPUPERF_IDX_UNKNOWN;
    return (u8)(low - 2);
}

/* One launch write: begin, then check until DONE or CPUPERF_LAUNCH_SPIN_US of the caller's clock. */
static void launch_one(struct cpuperf_policy *p, u32 i, u64 (*now_us)(void *), void *clk)
{
    struct cpuperf_cl_state *s = &p->st[i];
    struct psc_cluster c = psc_of(&p->cl[i]);
    u8 t = s->target;
    enum psc_rc rc = psc_begin(p->io, &c, t, NULL);
    if (rc == PSC_NOOP) {
        s->at_idx = s->cur_idx = t;
        return;
    }
    if (rc != PSC_WRITTEN) {
        if (rc == PSC_BUSY_NOW)
            inc(&s->busy);
        fault(s);
        return;
    }
    inc(&s->writes);
    if (t > s->boot_idx) /* an upward write is out; the dead-man covers it even if never confirmed */
        __atomic_store_n(&s->raise_issued, (u8)1, __ATOMIC_RELAXED);
    u64 t0 = now_us ? now_us(clk) : 0;
    for (u32 n = 0; n < LAUNCH_SPIN_MAX_CHECKS; n++) {
        rc = psc_check(p->io, &c, t);
        if (rc == PSC_DONE) {
            s->at_idx = s->cur_idx = t;
            if (t > s->boot_idx)
                __atomic_store_n(&s->raised, (u8)1, __ATOMIC_RELAXED);
            return;
        }
        if (rc != PSC_PENDING)
            break; /* MISMATCH (or REFUSED, not reachable for an allowlisted word) */
        if (!now_us || now_us(clk) - t0 >= CPUPERF_LAUNCH_SPIN_US) {
            inc(&s->busy);
            break;
        }
    }
    fault(s);
}

enum cpuperf_why cpuperf_launch_apply(struct cpuperf_policy *p, const struct guard_state *g,
                                      u64 (*now_us)(void *), void *clk)
{
    bool io_ok = p->io && p->io->rd64;
    /* Boot indices first, before anything is written. */
    for (u32 i = 0; i < p->ncl; i++) {
        struct cpuperf_cl_state *s = &p->st[i];
        u8 b = CPUPERF_IDX_UNKNOWN;
        if (io_ok && psc_addr_allowed(p->cl[i].psc_pa))
            b = idx_of(&p->cl[i], p->io->rd64(p->io->ctx, p->cl[i].psc_pa));
        s->boot_idx = s->cur_idx = s->target = b;
        s->at_idx = b;
        if (b == CPUPERF_IDX_UNKNOWN)
            fault(s);
    }

    enum guard_mode gm = g ? g->mode : GUARD_DISARMED;
    u8 targets[CPUPERF_POL_MAX_CLUSTERS];
    enum cpuperf_why why = cpuperf_launch_plan(p, gm, targets);
    if (why == CPF_OK) {
        for (u32 k = 0; k < CPUPERF_POL_MAX_CLUSTERS; k++) {
            u32 i = launch_order[k];
            if (i >= p->ncl)
                continue;
            struct cpuperf_cl_state *s = &p->st[i];
            s->target = targets[i];
            if (s->fault)
                continue;
            if (p->cl[i].is_p && p->launch_step == 1)
                continue; /* L1 leaves the P cluster alone */
            launch_one(p, i, now_us, clk);
        }
    }
    /* Once armed, EL2 owns every cluster for lowering, whatever the plan said. */
    if (gm != GUARD_DISARMED)
        p->owned = true;
    return why;
}

static u8 desired_of(const struct cpuperf_policy *p, const struct guard_state *g, u32 i)
{
    const struct cpuperf_cl_state *s = &p->st[i];
    if (!g)
        return 0;
    if (in_deadman_mask(s) && deadman_latched(p))
        return 0; /* the dead-man drop latches for the rest of the boot, whatever the guard says */
    u8 d = __atomic_load_n(&s->raised, __ATOMIC_RELAXED) ? s->target : s->cur_idx;
    if (g->cap[i] < d)
        d = g->cap[i];
    return d;
}

/* The runtime's store to a dead-man cluster with an index above 0: the latch is loaded again after psc_begin read the
 * word and right before the store, and a latched dead-man withholds the store (psc_begin then returns PSC_REFUSED). */
struct rt_veto {
    const struct psc_io *in;
    const struct cpuperf_policy *p;
    bool vetoed;
};

static u64 veto_rd64(void *ctx, u64 pa)
{
    struct rt_veto *v = ctx;
    return v->in->rd64(v->in->ctx, pa);
}

static int veto_wr64(void *ctx, u64 pa, u64 val)
{
    struct rt_veto *v = ctx;
    if (deadman_latched(v->p)) {
        v->vetoed = true;
        return -1;
    }
    return v->in->wr64(v->in->ctx, pa, val);
}


/* ---- native CPU frequency control: the CPPC applier (cpuperf_plan.h) ----
 * The one runtime PSC writer when p->cppc is set. Stores go through psc_begin (allowlist, BUSY, range, convention), raises through the
 * dead-man veto exactly as the old applier; verification reads the DVFS status word (PSC + DVFS_STATUS_OFF) through the same io, never
 * PSC[4:0], which only holds the last store. Plain fields: the runtime host is the only caller after the hand-over (rule R2); the
 * raised / raise_issued flags it stores are __atomic RELAXED like cpuperf_raise_exec's (rule R4). */

static void ev_push(struct cpuperf_policy *p, u8 kind, u32 cl, u8 a, u8 b, u64 status)
{
    u8 n = (u8)((p->ev_w + 1u) % CPUPERF_EV_MAX);

    if (n == p->ev_r) {
        inc(&p->ev_lost);
        return;
    }
    p->ev[p->ev_w] = (struct cpuperf_event){kind, (u8)cl, a, b, (u32)status};
    p->ev_w = n;
}

bool cpuperf_event_pop(struct cpuperf_policy *p, struct cpuperf_event *out)
{
    if (p->ev_r == p->ev_w)
        return false;
    *out = p->ev[p->ev_r];
    p->ev_r = (u8)((p->ev_r + 1u) % CPUPERF_EV_MAX);
    return true;
}

/* The wanted idx of cluster i: the guard first (no guard state: 0), then the guest's request (or the hold index when it asks for
 * nothing), then the guard cap and the not-taken cap. CPUPERF_IDX_UNKNOWN: nothing known to hold. The guard's cap is smooth in every
 * mode now (CTRL walks it, EMERG steps it down fast, the cfg fail-safe is already idx 0), so the applier follows s->cap[] as is. */
static u8 cppc_want(const struct cpuperf_policy *p, const struct guard_state *g, u32 i)
{
    const struct cpuperf_cl_state *s = &p->st[i];
    const struct cpuperf_ca_state *a = &p->ca[i];
    u8 w;

    if (!g)
        return 0;
    if (in_deadman_mask(s) && deadman_latched(p))
        return 0;
    w = p->cppc->target ? p->cppc->target(p->cppc->ctx, i, g->cap[i]) : (u8)CPUPERF_IDX_UNKNOWN;
    if (w == CPUPERF_IDX_UNKNOWN)
        w = __atomic_load_n(&s->raised, __ATOMIC_RELAXED) ? s->target : s->cur_idx;
#ifdef CPUPERF_HANDOVER_IDX
    /* PROBE ONLY (cpu-perf review 2026-11-18, item 4b): while no CPU of the cluster has enabled CPPC yet (the target is "none"), an armed guard holds the cluster at
     * CPUPERF_HANDOVER_IDX instead of the boot index (iBoot leaves c0 at 2652 MHz, c1/c2 at 1344/1308 MHz: UEFI, the boot manager and early kernel init run there).
     * Only ever a raise; the guard cap and the applier's hw-limited cap below still bound it. Unset (the default): unchanged. */
    if (g->cap[i] != GUARD_CAP_NONE && (w == CPUPERF_IDX_UNKNOWN || w < CPUPERF_HANDOVER_IDX) && p->cppc->target &&
        p->cppc->target(p->cppc->ctx, i, g->cap[i]) == CPUPERF_IDX_UNKNOWN)
        w = CPUPERF_HANDOVER_IDX;
#endif
    if (w == CPUPERF_IDX_UNKNOWN)
        return w;
    if (g->cap[i] < w)
        w = g->cap[i];
    if (a->cap != CPUPERF_IDX_UNKNOWN && p->now_ms < a->cap_until_ms && a->cap < w)
        w = a->cap;
    if (w >= p->cl[i].nstates)
        w = (u8)(p->cl[i].nstates - 1u);
    return w;
}

static void cppc_applied(struct cpuperf_policy *p, u32 i, u8 idx)
{
    struct cpuperf_cl_state *s = &p->st[i];

    s->at_idx = idx;
    if (s->boot_idx != CPUPERF_IDX_UNKNOWN && idx > s->boot_idx)
        __atomic_store_n(&s->raised, (u8)1, __ATOMIC_RELAXED);
    if (p->cppc->applied)
        p->cppc->applied(p->cppc->ctx, i, idx, p->now_ms);
}

/* The running vCPUs of cluster cl (the hook), clamped into a u8; 0xff: no hook or the hook does not know. */
static u8 cl_active(const struct cpuperf_policy *p, u32 cl)
{
    u32 n = p->cppc && p->cppc->active ? p->cppc->active(p->cppc->ctx, cl) : CPUPERF_ACTIVE_UNKNOWN;

    return n == CPUPERF_ACTIVE_UNKNOWN ? 0xffu : n > 0xfeu ? 0xfeu : (u8)n;
}

/* The running vCPUs of all clusters; 0xff when any is unknown. */
static u8 tot_active(const struct cpuperf_policy *p)
{
    u32 t = 0;

    for (u32 c = 0; c < p->ncl; c++) {
        u8 n = cl_active(p, c);

        if (n == 0xffu)
            return 0xffu;
        t += n;
    }
    return t > 0xfeu ? 0xfeu : (u8)t;
}

/* The not-taken / hw-limited cap of cluster i at idx. Not taken: a back-off that starts at 2 s and doubles per miss in a row up to 30 s. Hw-limited (cpuperf-r2): no doubling
 * timer; the cap waits for a drop of the running-vCPU count (cppc_step), with CPUPERF_HWLIM_FALLBACK_MS as the bound when the count never drops. */
static void cppc_set_cap(struct cpuperf_policy *p, struct cpuperf_ca_state *a, u32 i, u8 idx, bool hwlim)
{
    a->cap = idx;
    a->cap_hwlim = hwlim;
    if (hwlim) {
        a->backoff_ms = CPUPERF_HWLIM_FALLBACK_MS;
        a->cap_act = cl_active(p, i);
        a->cap_tot = tot_active(p);
        a->cap_until_ms = p->now_ms + CPUPERF_HWLIM_FALLBACK_MS;
        a->cap_set_ms = p->now_ms;
        return;
    }
    a->backoff_ms = a->backoff_ms == 0 ? CPUPERF_CAP_BACKOFF_MIN_MS : a->backoff_ms >= CPUPERF_CAP_BACKOFF_MAX_MS / 2u ? CPUPERF_CAP_BACKOFF_MAX_MS : a->backoff_ms * 2u;
    a->cap_until_ms = p->now_ms + a->backoff_ms;
}

/* A hw-limited cap of cluster i that has lasted CPUPERF_HWLIM_RETRY_MIN_MS and whose running-vCPU count (own cluster or all) has dropped below the snapshot taken with it. */
static bool hwlim_cap_retry_due(const struct cpuperf_policy *p, u32 i, const struct cpuperf_ca_state *a, u8 *now_own_out, u8 *now_tot_out)
{
    u8 now_own, now_tot;

    if (!a->cap_hwlim || p->now_ms < a->cap_set_ms + CPUPERF_HWLIM_RETRY_MIN_MS)
        return false;
    now_own = cl_active(p, i);
    now_tot = tot_active(p);
    *now_own_out = now_own;
    *now_tot_out = now_tot;
    return (now_own != 0xffu && a->cap_act != 0xffu && now_own < a->cap_act) || (now_tot != 0xffu && a->cap_tot != 0xffu && now_tot < a->cap_tot);
}

/* The idx the planner may treat as the cluster's current one: the settled idx, or CUR when the status has shown TGT != CUR, not busy,
 * for settle_ms (the SoC holds the cluster below an accepted target: thermal / power limiting; a lowering below CUR still works). */
static u8 cppc_cur(struct cpuperf_policy *p, u32 i, const struct dvfs_status *d)
{
    struct cpuperf_ca_state *a = &p->ca[i];
    u8 n = p->cl[i].nstates, c = dvfs_status_cur_idx(d, n);

    a->limited = 0;
    if (d->busy || d->tgt == d->cur || c == CPUPERF_IDX_UNKNOWN) {
        a->unsettled = 0;
        return dvfs_status_settled_idx(d, n);
    }
    if (!a->unsettled) {
        a->unsettled = 1;
        a->unsettled_ms = p->now_ms;
    }
    if (p->now_ms - a->unsettled_ms < verify_cfg_default.settle_ms)
        return CPUPERF_IDX_UNKNOWN;
    a->limited = d->tgt > d->cur;
    return c;
}

/* Reads the status of each cluster and finishes the verification of a store in flight. */
static void cppc_verify(struct cpuperf_policy *p, struct dvfs_status ds[])
{
    for (u32 i = 0; i < p->ncl; i++) {
        struct cpuperf_ca_state *a = &p->ca[i];
        u64 w = p->io->rd64(p->io->ctx, p->cl[i].psc_pa + DVFS_STATUS_OFF);
        enum verify_res r;
        u32 el;

        dvfs_status_decode(w, &ds[i]);
        a->status = w;
        if (!a->verify)
            continue;
        a->polls++;
        el = p->now_ms >= a->t_issue_ms ? (u32)(p->now_ms - a->t_issue_ms) : 0;
        r = dvfs_verify(&verify_cfg_default, &ds[i], a->issued, a->polls, el);
        if (r == VER_PENDING)
            continue;
        a->verify = 0;
        if (r == VER_HW_LIMITED) { /* accepted, but the SoC holds CUR below TGT: native limiting, not a refusal and not a dead cluster */
            u8 c = dvfs_status_cur_idx(&ds[i], p->cl[i].nstates);

            a->hw_limited++;
            a->nt_streak = a->dn_streak = 0;
            if (a->was_resync)
                a->resync = 0;
            a->was_resync = 0;
            a->unsettled = 1; /* the settle time has already passed */
            a->unsettled_ms = p->now_ms - verify_cfg_default.settle_ms;
            cppc_set_cap(p, a, i, c, true);
            cppc_applied(p, i, c); /* delivered = CUR: Windows is told what the cluster runs at */
            ev_push(p, CPEV_HW_LIMITED, i, a->issued, c, w);
            continue;
        }
        if (r == VER_TAKEN) {
            a->taken++;
            if (!a->was_resync) {
                a->nt_streak = a->dn_streak = 0; /* a re-sync that "works" proves nothing about the request that failed */
                if (a->kind == PLAN_RAISE)
                    a->backoff_ms = 0;
            }
            if (a->was_resync) {
                a->was_resync = 0;
                a->resync = 0;
                ev_push(p, CPEV_RESYNC_OK, i, a->issued, 0, w);
            }
            cppc_applied(p, i, a->issued);
            continue;
        }
        /* not taken: the last good idx is what the status shows (TGT stayed there), else the idx before the store */
        a->not_taken++;
        a->hold_until_ms = p->now_ms + 1000u;
        if (a->was_resync || a->kind != PLAN_RAISE) {
            /* A lowering or park the hardware dropped, or the re-sync after a dropped raise (the second miss in a row; the held copy then
             * equals the wanted value, so a third store would be a no-op): the cluster does not follow the PSC word. A lowering or a
             * park is retried until CPUPERF_DEAD_FAILS misses in a row, a failed re-sync is final. Failed raises alone never get here. */
            bool rs = a->was_resync;

            a->was_resync = 0;
            if (rs || ++a->dn_streak >= CPUPERF_DEAD_FAILS) {
                a->resync = 0;
                a->dead = 1;
                ev_push(p, CPEV_STUCK, i, a->issued, a->cap, w);
            }
        } else {
            u8 good = dvfs_status_cur_idx(&ds[i], p->cl[i].nstates);

            a->nt_streak++;
            if (good == CPUPERF_IDX_UNKNOWN)
                good = a->from;
            cppc_set_cap(p, a, i, good, false);
            a->resync = 1;
            a->resync_idx = good;
            ev_push(p, CPEV_NOT_TAKEN, i, a->issued, good, w);
        }
    }
}

static void cppc_issue(struct cpuperf_policy *p, const struct plan_cl in[], u32 i, u8 idx, u8 kind)
{
    struct cpuperf_cl_state *s = &p->st[i];
    struct cpuperf_ca_state *a = &p->ca[i];
    struct psc_cluster c = psc_of(&p->cl[i]);
    bool raise = in[i].cur != CPUPERF_IDX_UNKNOWN && idx > in[i].cur;
    struct rt_veto veto = {p->io, p, false};
    struct psc_io vio = {veto_rd64, veto_wr64, &veto};
    enum psc_rc rc;

    if (raise && s->boot_idx != CPUPERF_IDX_UNKNOWN && idx > s->boot_idx)
        __atomic_store_n(&s->raise_issued, (u8)1, __ATOMIC_RELAXED); /* in the dead-man mask before the store can land */
    rc = psc_begin(raise && p->io->rd64 && p->io->wr64 ? &vio : p->io, &c, idx, NULL);
    switch (rc) {
    case PSC_WRITTEN:
        inc(&s->writes);
        inc(&a->stores);
        if (kind == PLAN_RAISE)
            inc(&a->raises);
        else if (kind == PLAN_PARK)
            inc(&a->parks);
        else if (kind == PLAN_LOWER)
            inc(&a->lowers);
        a->verify = 1;
        a->issued = idx;
        a->from = in[i].cur;
        a->polls = 0;
        a->t_issue_ms = p->now_ms;
        a->was_resync = kind == PLAN_NONE;
        a->kind = kind;
        break;
    case PSC_NOOP: /* PSC[4:0] already holds idx + 2 but the status does not show it: nothing to store; look again later */
        inc(&a->noop);
        a->hold_until_ms = p->now_ms + 50u;
        if (kind == PLAN_NONE && a->resync) {
            /* a re-sync whose value the word already holds (the index field changed after the not-taken raise, HW 2026-11-16): there is
             * nothing left to re-sync. Kept, it would be re-tried as a no-op forever and, since a re-sync goes before the planner, hold
             * every other cluster. The planner takes the cluster from what the status shows. */
            a->resync = 0;
            a->was_resync = 0;
            if (in[i].cur == idx)
                ev_push(p, CPEV_RESYNC_OK, i, idx, 0, a->status);
            break;
        }
        if (!raise && in[i].cur != CPUPERF_IDX_UNKNOWN && idx < in[i].cur) {
            /* a lowering whose value the held copy already has, yet the status shows the cluster above it: an earlier lowering was dropped
             * and the cluster does not follow the PSC word. Spaced out, and after CPUPERF_DEAD_FAILS of them the cluster is dead. */
            a->hold_until_ms = p->now_ms + 1000u;
            if (++a->dn_streak >= CPUPERF_DEAD_FAILS) {
                a->dead = 1;
                a->resync = 0;
                ev_push(p, CPEV_STUCK, i, idx, a->cap, a->status);
            }
        }
        break;
    case PSC_BUSY_NOW:
        inc(&s->busy);
        break;
    case PSC_REFUSED:
        if (veto.vetoed)
            break; /* the dead-man latched under us: the next call wants 0 */
        if (!p->write_build) {
            inc(&s->would_write);
            a->hold_until_ms = p->now_ms + 100u; /* a dry store: do not ask on every poll */
        } else {
            fault(s);
            ev_push(p, CPEV_FAULT, i, idx, 0, a->status);
        }
        break;
    default: /* CONVENTION, RANGE */
        fault(s);
        ev_push(p, CPEV_FAULT, i, idx, 0, a->status);
        break;
    }
}

static void cppc_step(struct cpuperf_policy *p, const struct guard_state *g)
{
    struct dvfs_status ds[CPUPERF_POL_MAX_CLUSTERS];
    struct plan_cl in[CPUPERF_POL_MAX_CLUSTERS];
    struct plan_step st;
    u32 n = p->ncl;

    cppc_verify(p, ds);
    for (u32 i = 0; i < n; i++) {
        struct cpuperf_ca_state *a = &p->ca[i];
        const struct cpuperf_cl_state *s = &p->st[i];
        bool hold = p->now_ms < a->hold_until_ms;
        u8 now_own = 0xffu, now_tot = 0xffu;

        in[i].is_p = p->cl[i].is_p;
        in[i].inflight = a->verify || s->pending;
        in[i].drop_only = s->fault || a->dead;
        if (a->cap != CPUPERF_IDX_UNKNOWN && p->now_ms >= a->cap_until_ms)
            a->cap = CPUPERF_IDX_UNKNOWN; /* the back-off is over: the next request above the old cap is tried again */
        else if (a->cap != CPUPERF_IDX_UNKNOWN && hwlim_cap_retry_due(p, i, a, &now_own, &now_tot)) {
            /* fewer vCPUs are running than when the SoC limited this cluster: ask again now (cpuperf-r2); the line shows the cluster's count and the total, then and now */
            ev_push(p, CPEV_HWLIM_RETRY, i, a->cap_act, now_own, ((u32)a->cap_tot << 8) | now_tot);
            a->cap = CPUPERF_IDX_UNKNOWN;
            inc(&a->act_retries);
        }
        in[i].cur = (a->verify || hold) ? (u8)CPUPERF_IDX_UNKNOWN : cppc_cur(p, i, &ds[i]);
        if (in[i].cur != CPUPERF_IDX_UNKNOWN && in[i].cur != s->at_idx && !a->resync)
            cppc_applied(p, i, in[i].cur); /* the hardware moved on its own (a limit lifted, or came back): delivered = CUR */
        in[i].want = cppc_want(p, g, i);
        if (in[i].want == CPUPERF_IDX_UNKNOWN)
            in[i].want = in[i].cur; /* nothing known to hold: leave it */
        if (in[i].is_p && in[i].cur != CPUPERF_IDX_UNKNOWN && in[i].want >= plan_rules_t6050.p_high && in[i].cur + 1u < plan_rules_t6050.p_high)
            in[i].want = (u8)(plan_rules_t6050.p_high - 1u); /* P first reaches the top idx that needs no park: a P the SoC holds below it
                                                              * (HW 2026-11-16: 17 hw-limited at 13, M clusters parked) parks nobody */
        if (a->limited && in[i].cur != CPUPERF_IDX_UNKNOWN && in[i].want > in[i].cur && in[i].want <= ds[i].tgt - 2u)
            in[i].want = in[i].cur; /* the accepted target already covers the want: the hardware gets there itself, a store would be a no-op */
        a->want = in[i].want;
        a->cur = dvfs_status_cur_idx(&ds[i], p->cl[i].nstates);
        a->req = p->cppc->target ? p->cppc->target(p->cppc->ctx, i, 0xfeu) : (u8)CPUPERF_IDX_UNKNOWN;
    }
    for (u32 i = 0; i < n; i++) { /* a pending re-sync store goes before any plan */
        struct cpuperf_ca_state *a = &p->ca[i];

        if (a->resync && !a->verify && !a->dead && p->now_ms >= a->hold_until_ms && in[i].cur != CPUPERF_IDX_UNKNOWN) {
            cppc_issue(p, in, i, a->resync_idx, PLAN_NONE);
            return;
        }
    }
    st = plan_next(&plan_rules_t6050, in, n);
    if (st.kind != PLAN_NONE)
        cppc_issue(p, in, st.cl, st.idx, st.kind);
}

void cpuperf_runtime_step(struct cpuperf_policy *p, const struct guard_state *g)
{
    if (!p->owned && p->own_on_arm && g && g->mode != GUARD_DISARMED)
        p->owned = true; /* armed after the launch (CPUPERF_TSENS): EL2 lowers from now on, as cpuperf_launch_apply does for a guard armed before it */
    if (!p->owned || p->ncl == 0 || !p->io)
        return;
    if (p->cppc) {
        cppc_step(p, g);
        return;
    }
    if (p->rr >= p->ncl)
        p->rr = 0;
    for (u32 k = 0; k < p->ncl; k++) {
        u32 i = (p->rr + k) % p->ncl;
        struct cpuperf_cl_state *s = &p->st[i];
        struct psc_cluster c = psc_of(&p->cl[i]);

        if (s->pending) {
            enum psc_rc rc = psc_check(p->io, &c, s->pend_idx);
            if (rc == PSC_DONE) {
                s->pending = 0;
                s->pend_polls = 0;
                s->at_idx = s->pend_idx;
            } else if (rc == PSC_PENDING && s->pend_polls < CPUPERF_RT_PEND_MAX) {
                s->pend_polls++;
            } else {
                fault(s);
            }
            p->rr = (u8)(s->pending ? i : (i + 1) % p->ncl);
            return;
        }

        u8 d = desired_of(p, g, i);
        if (d == CPUPERF_IDX_UNKNOWN || (s->fault && d != 0))
            continue; /* a faulted cluster is only ever dropped */

        struct rt_veto veto = {p->io, p, false};
        struct psc_io vio = {veto_rd64, veto_wr64, &veto};
        bool guarded = d != 0 && p->io->rd64 && p->io->wr64 && in_deadman_mask(s);
        enum psc_rc rc = psc_begin(guarded ? &vio : p->io, &c, d, NULL);
        p->rr = (u8)((i + 1) % p->ncl);
        if (veto.vetoed) {
            p->rr = (u8)i; /* nothing written; the next call drops this cluster (desired 0 now) */
            return;
        }
        switch (rc) {
        case PSC_NOOP:
            s->at_idx = d;
            break;
        case PSC_WRITTEN:
            inc(&s->writes);
            if (s->at_idx == d)
                inc(&s->reassert);
            s->pending = 1;
            s->pend_polls = 0;
            s->pend_idx = d;
            p->rr = (u8)i; /* the next call checks this cluster */
            break;
        case PSC_BUSY_NOW:
            inc(&s->busy); /* retried on the next visit */
            break;
        case PSC_REFUSED:
            if (!p->write_build)
                inc(&s->would_write); /* dry store */
            else
                fault(s);
            break;
        default: /* CONVENTION, RANGE */
            fault(s);
            break;
        }
        return;
    }
}

bool cpuperf_deadman(struct cpuperf_policy *p, u64 now_ms, u64 round_ok_ms)
{
    u8 m = cpuperf_deadman_mask(p);
    /* A round at or after now_ms is fresh: the runtime host may complete one between the judging
     * vCPU's clock read and its load, and an unsigned wrap must not fire a drop. */
    if (m == 0 || round_ok_ms >= now_ms || now_ms - round_ok_ms <= CPUPERF_DEADMAN_MS)
        return false;
    /* the latch first, then a full barrier, then the drops: a runtime host that resumes now either sees the latch (and
     * drops too, or withholds its store at the re-check) or its store is the one already past the re-check */
    __atomic_store_n(&p->deadman, true, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (u32 i = 0; i < p->ncl; i++) {
        if (!(m & (1u << i)))
            continue;
        struct psc_cluster c = psc_of(&p->cl[i]);
        (void)psc_begin(p->io, &c, 0, NULL); /* no spin; BUSY is retried on the next tick */
    }
    return true;
}

bool cpuperf_deadman_latched(const struct cpuperf_policy *p)
{
    return deadman_latched(p);
}

u8 cpuperf_raised_mask(const struct cpuperf_policy *p)
{
    u8 m = 0;
    for (u32 i = 0; i < p->ncl; i++)
        if (__atomic_load_n(&p->st[i].raised, __ATOMIC_RELAXED))
            m |= (u8)(1u << i);
    return m;
}

u8 cpuperf_deadman_mask(const struct cpuperf_policy *p)
{
    u8 m = 0;
    for (u32 i = 0; i < p->ncl; i++)
        if (in_deadman_mask(&p->st[i]))
            m |= (u8)(1u << i);
    return m;
}
