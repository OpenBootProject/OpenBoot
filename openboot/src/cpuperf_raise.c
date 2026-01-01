/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* `cpuperf raise`: see cpuperf_raise.h. Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with
 * EL2-backed registers), later a native Windows driver. */
#include "cpuperf_raise.h"
#include <stdio.h>

const char *cpuperf_raise_why_str(enum cpuperf_raise_why w)
{
    switch (w) {
    case CRW_OK:
        return "ok";
    case CRW_BAD_CLUSTER:
        return "bad-cluster";
    case CRW_BAD_IDX:
        return "bad-idx";
    case CRW_NO_WRITE_BUILD:
        return "no-write-build";
    case CRW_PSC_BUSY:
        return "psc-busy";
    case CRW_PSC_CONVENTION:
        return "psc-convention";
    case CRW_PENDING:
        return "pending";
    case CRW_NOT_ARMED:
        return "not-armed";
    case CRW_NOT_NORMAL:
        return "not-normal";
    case CRW_NO_FRESH:
        return "no-fresh-data";
    case CRW_TRIP:
        return "trip-state";
    case CRW_BIAS_NEG:
        return "bias-negative";
    case CRW_P_CLUSTER:
        return "p-cluster";
    case CRW_CONVENTION:
        return "convention";
    case CRW_ADT_TABLE:
        return "adt-table";
    case CRW_STORE:
        return "store-refused";
    case CRW_APSC_SAME:
        return "apsc-unchanged";
    case CRW_NOT_LATCHED:
        return "not-latched";
    case CRW_TOO_HOT:
        return "too-hot";
    case CRW_CPPC:
        return "cppc-applier";
    }
    return "?";
}

u8 cpuperf_psc_idx(const struct cpuperf_cluster_desc *d, u64 psc)
{
    u64 low = psc & PSC_IDX;

    if (!d || d->nstates == 0 || d->nstates > PSC_MAX_STATES || low < 2 || low > (u64)d->nstates + 1)
        return CPUPERF_IDX_UNKNOWN;
    return (u8)(low - 2);
}

u32 cpuperf_idx_mhz(const struct cpuperf_cluster_desc *d, u32 idx)
{
    if (!d || idx >= d->nstates || idx >= CPUPERF_MAX_STATES)
        return 0;
    return d->khz[idx] / 1000u;
}

bool cpuperf_bias_valid(s64 mc, s32 *out)
{
    if (mc < -(s64)CPUPERF_BIAS_MAX_MC || mc > (s64)CPUPERF_BIAS_MAX_MC)
        return false;
    if (out)
        *out = (s32)mc;
    return true;
}

/* The guard rules a raise (and an APSC-off request) must meet, in the documented order. */
enum cpuperf_raise_why cpuperf_raise_gate(const struct cpuperf_cluster_desc *d, const struct cpuperf_raise_state *st)
{
    if (!st->svc_owner || !st->owned || st->mode == GUARD_DISARMED)
        return CRW_NOT_ARMED;
    if (st->mode != GUARD_NORMAL)
        return CRW_NOT_NORMAL;
    if (!st->have_gts || st->gts_fresh_mask != (1u << GTS_NCLUSTER) - 1u || st->bad_mask != 0 || st->t_eff_mc == INT32_MAX)
        return CRW_NO_FRESH;
    if (st->latched || st->gts_state == GTS_DEAD || st->gts_why != GTS_WHY_NONE || st->deadman_latched || st->cluster_fault)
        return CRW_TRIP;
    if (st->bias_mc < 0)
        return CRW_BIAS_NEG;
    if (d->is_p && !st->p_raise_allowed)
        return CRW_P_CLUSTER;
    if (!st->convention_ok)
        return CRW_CONVENTION;
    if (st->adt_table < 0)
        return CRW_ADT_TABLE;
    return CRW_OK;
}

enum cpuperf_raise_why cpuperf_apsc_check(const struct cpuperf_cluster_desc *d, u32 cl, u32 ncl, bool disable, u64 psc,
                                          const struct cpuperf_raise_state *st)
{
    if (!d || !st || cl >= ncl)
        return CRW_BAD_CLUSTER;
    if (!st->write_build)
        return CRW_NO_WRITE_BUILD;
    if (psc & (PSC_BUSY | PSC_APSC_PND))
        return CRW_PSC_BUSY;
    if (cpuperf_psc_idx(d, psc) == CPUPERF_IDX_UNKNOWN)
        return CRW_PSC_CONVENTION;
    if (st->cluster_pending)
        return CRW_PENDING;
    if (((psc & PSC_B23) != 0) == disable)
        return CRW_APSC_SAME;
    if (disable) /* turning the hardware's automatic p-state control OFF is guarded like a raise; turning it back ON (the boot state) never is */
        return cpuperf_raise_gate(d, st);
    return CRW_OK;
}

enum cpuperf_raise_why cpuperf_raise_check(const struct cpuperf_cluster_desc *d, u32 cl, u32 ncl, u32 idx, u64 psc,
                                           const struct cpuperf_raise_state *st, struct cpuperf_raise_plan *plan)
{
    u8 cur;
    u32 ceil;

    if (!d || !st || cl >= ncl)
        return CRW_BAD_CLUSTER;
    if (d->nstates == 0 || d->nstates > PSC_MAX_STATES || idx >= d->nstates)
        return CRW_BAD_IDX;
    if (!st->write_build)
        return CRW_NO_WRITE_BUILD;
    if (st->cppc_active)
        return CRW_CPPC;
    if (psc & (PSC_BUSY | PSC_APSC_PND))
        return CRW_PSC_BUSY;
    cur = cpuperf_psc_idx(d, psc);
    if (cur == CPUPERF_IDX_UNKNOWN)
        return CRW_PSC_CONVENTION;
    if (st->cluster_pending)
        return CRW_PENDING;
    if (idx > cur) { /* a raise: every guard rule applies */
        enum cpuperf_raise_why g = cpuperf_raise_gate(d, st);

        if (g != CRW_OK)
            return g;
    }
    if (plan) {
        ceil = idx > CPUPERF_CEIL_IDX ? idx : CPUPERF_CEIL_IDX;
        if (ceil > (u32)d->nstates - 1u)
            ceil = (u32)d->nstates - 1u;
        plan->cur_idx = cur;
        plan->raising = idx > cur;
        plan->noop = idx == cur;
        plan->new_ceil = (u8)ceil;
    }
    return CRW_OK;
}

void cpuperf_raise_state_of(struct cpuperf_raise_state *st, const struct cpuperf_svc *s, u32 cl, int adt_table)
{
    const struct cpuperf_policy *p = s->pol;

    *st = (struct cpuperf_raise_state){0};
    st->adt_table = adt_table;
    st->svc_owner = __atomic_load_n(&s->owner, __ATOMIC_ACQUIRE) == CPUPERF_OWNER_SVC;
    st->have_gts = s->gts != NULL;
    st->mode = s->gs.mode;
    st->latched = s->gs.latched;
    st->bad_mask = s->gs.bad_mask;
    st->t_eff_mc = s->gs.t_eff_mc;
    st->gts_state = s->gts_info.state;
    st->gts_why = s->gts_info.why;
    st->gts_fresh_mask = s->gts_info.fresh_mask;
    st->bias_mc = s->bias_mc;
    if (p) {
        st->write_build = p->write_build;
        st->owned = p->owned;
        st->convention_ok = p->convention_ok;
        st->p_raise_allowed = p->p_raise_allowed;
        st->cppc_active = p->cppc != NULL;
        st->deadman_latched = cpuperf_deadman_latched(p);
        if (cl < p->ncl && cl < CPUPERF_POL_MAX_CLUSTERS) {
            st->cluster_fault = p->st[cl].fault != 0;
            st->cluster_pending = p->st[cl].pending != 0;
        }
    }
}

static void say(const struct cpuperf_raise_io *io, const char *line)
{
    if (io && io->say)
        io->say(io->ctx, line);
}

int cpuperf_raise_exec(struct cpuperf_svc *s, u32 cl, u32 idx, int adt_table, const struct cpuperf_raise_io *io)
{
    struct cpuperf_policy *p = s->pol;
    struct cpuperf_raise_state st;
    struct cpuperf_raise_plan plan = {0};
    struct psc_cluster c;
    enum cpuperf_raise_why why;
    enum psc_rc rc;
    char line[160];
    u64 old, now_w, t0;

    if (!p || !p->io || !p->io->rd64 || cl >= p->ncl || cl >= CPUPERF_POL_MAX_CLUSTERS) {
        snprintf(line, sizeof line, "cpuperf: raise c%u refused %s (no store)", cl, cpuperf_raise_why_str(CRW_BAD_CLUSTER));
        say(io, line);
        return -1;
    }
    c = (struct psc_cluster){p->cl[cl].psc_pa, p->cl[cl].nstates};
    old = p->io->rd64(p->io->ctx, c.pa);
    cpuperf_raise_state_of(&st, s, cl, adt_table);
    why = cpuperf_raise_check(&p->cl[cl], cl, p->ncl, idx, old, &st, &plan);
    if (why != CRW_OK) {
        snprintf(line, sizeof line, "cpuperf: raise c%u idx %u refused %s (no store) psc=0x%llx mode=%u", cl, idx,
                 cpuperf_raise_why_str(why), (unsigned long long)old, (u32)st.mode);
        say(io, line);
        return -1;
    }
    if (plan.noop) {
        snprintf(line, sizeof line, "cpuperf: raise c%u already at idx %u (%u MHz) psc=0x%llx, nothing stored", cl, idx,
                 cpuperf_idx_mhz(&p->cl[cl], idx), (unsigned long long)old);
        say(io, line);
        return 0;
    }
    snprintf(line, sizeof line, "cpuperf: raise c%u psc 0x%llx -> 0x%llx (idx %u -> %u, %u MHz)", cl, (unsigned long long)old,
             (unsigned long long)psc_compose(old, (u8)idx), (u32)plan.cur_idx, idx, cpuperf_idx_mhz(&p->cl[cl], idx));
    say(io, line); /* before the store: a hang in it leaves this line on the console */

    rc = psc_begin(p->io, &c, (u8)idx, NULL); /* the one store; allowlist, BUSY, range and convention checks again */
    if (rc != PSC_WRITTEN) {
        snprintf(line, sizeof line, "cpuperf: raise c%u %s (psc_begin rc %u, no store)", cl, cpuperf_raise_why_str(CRW_STORE),
                 (u32)rc);
        say(io, line);
        return -1;
    }
    {
        struct cpuperf_cl_state *cs = &p->st[cl];
        u8 boot = cs->boot_idx;

        /* from here the applier holds the cluster at the new index; the ceiling is what lets the NORMAL cap stand and CTRL/EMERG
         * still lower it (CTRL: the smooth walked cap, cpuperf_guard.h; EMERG: fast steps, one idx per 200 ms) */
        cs->cur_idx = (u8)idx;
        cs->target = (u8)idx;
        if (boot != CPUPERF_IDX_UNKNOWN && idx > boot) { /* above the boot index: the dead-man covers it */
            __atomic_store_n(&cs->raise_issued, (u8)1, __ATOMIC_RELAXED);
            __atomic_store_n(&cs->raised, (u8)1, __ATOMIC_RELAXED);
        } else {
            __atomic_store_n(&cs->raised, (u8)0, __ATOMIC_RELAXED);
            __atomic_store_n(&cs->raise_issued, (u8)0, __ATOMIC_RELAXED);
        }
        if (cs->writes != 0xffffffffu)
            cs->writes++;
        s->gc.cl[cl].ceil_idx = plan.new_ceil;
        guard_apply_caps(&s->gs, &s->gc);
    }

    /* the word leaves BUSY (the event), bounded by the clock; one check at least */
    t0 = io && io->now_us ? io->now_us(io->ctx) : 0;
    rc = PSC_PENDING;
    for (u32 n = 0; n < CPUPERF_RAISE_SPIN_MAX; n++) {
        rc = psc_check(p->io, &c, (u8)idx);
        if (rc != PSC_PENDING)
            break;
        if (!io || !io->now_us || io->now_us(io->ctx) - t0 >= CPUPERF_RAISE_SPIN_US)
            break;
    }
    now_w = p->io->rd64(p->io->ctx, c.pa);
    if (rc == PSC_DONE) {
        p->st[cl].at_idx = (u8)idx;
        p->st[cl].pending = 0;
        p->st[cl].pend_polls = 0;
    } else { /* BUSY past the bound, or a word that does not show the index: the applier's check decides (and faults when it must) */
        p->st[cl].pending = 1;
        p->st[cl].pend_idx = (u8)idx;
        p->st[cl].pend_polls = 0;
    }
    snprintf(line, sizeof line, "cpuperf: raise c%u readback psc 0x%llx idx %u (%u MHz) busy=%u %s", cl, (unsigned long long)now_w,
             (u32)cpuperf_psc_idx(&p->cl[cl], now_w), cpuperf_idx_mhz(&p->cl[cl], cpuperf_psc_idx(&p->cl[cl], now_w)),
             (u32)((now_w >> 31) & 1u), rc == PSC_DONE ? "done" : rc == PSC_PENDING ? "pending" : "mismatch");
    say(io, line);
    return 0;
}

int cpuperf_apsc_exec(struct cpuperf_svc *s, u32 cl, bool disable, int adt_table, const struct cpuperf_raise_io *io)
{
    struct cpuperf_policy *p = s->pol;
    struct cpuperf_raise_state st;
    enum cpuperf_raise_why why;
    char line[160];
    u64 old, nw, rb, t0;

    if (!p || !p->io || !p->io->rd64 || !p->io->wr64 || cl >= p->ncl || cl >= CPUPERF_POL_MAX_CLUSTERS || !psc_addr_allowed(p->cl[cl].psc_pa)) {
        snprintf(line, sizeof line, "cpuperf: apsc c%u refused %s (no store)", cl, cpuperf_raise_why_str(CRW_BAD_CLUSTER));
        say(io, line);
        return -1;
    }
    old = p->io->rd64(p->io->ctx, p->cl[cl].psc_pa);
    cpuperf_raise_state_of(&st, s, cl, adt_table);
    why = cpuperf_apsc_check(&p->cl[cl], cl, p->ncl, disable, old, &st);
    if (why == CRW_APSC_SAME) {
        snprintf(line, sizeof line, "cpuperf: apsc c%u already %s, psc=0x%llx, nothing stored", cl, disable ? "off" : "on", (unsigned long long)old);
        say(io, line);
        return 0;
    }
    if (why != CRW_OK) {
        snprintf(line, sizeof line, "cpuperf: apsc c%u %s refused %s (no store) psc=0x%llx mode=%u", cl, disable ? "off" : "on", cpuperf_raise_why_str(why),
                 (unsigned long long)old, (u32)st.mode);
        say(io, line);
        return -1;
    }
    /* bit 23 only, as macOS enableAPSC(false/true): every other bit, the index and bit 22 included, is kept; no SET bit (the index is not changed) */
    nw = disable ? (old | PSC_B23) : (old & ~PSC_B23);
    snprintf(line, sizeof line, "cpuperf: apsc c%u psc 0x%llx -> 0x%llx (APSC %s, bit 23 %s)", cl, (unsigned long long)old, (unsigned long long)nw,
             disable ? "off" : "on", disable ? "set" : "clear");
    say(io, line); /* before the store */
    if (p->io->wr64(p->io->ctx, p->cl[cl].psc_pa, nw) < 0) {
        snprintf(line, sizeof line, "cpuperf: apsc c%u %s (no store)", cl, cpuperf_raise_why_str(CRW_STORE));
        say(io, line);
        return -1;
    }
    /* enableAPSC waits for bit 7 (APSC busy) to clear; bounded by the clock, one read at least */
    t0 = io && io->now_us ? io->now_us(io->ctx) : 0;
    rb = old;
    for (u32 n = 0; n < CPUPERF_RAISE_SPIN_MAX; n++) {
        rb = p->io->rd64(p->io->ctx, p->cl[cl].psc_pa);
        if (!(rb & (PSC_APSC_PND | PSC_BUSY)))
            break;
        if (!io || !io->now_us || io->now_us(io->ctx) - t0 >= CPUPERF_RAISE_SPIN_US)
            break;
    }
    snprintf(line, sizeof line, "cpuperf: apsc c%u readback psc 0x%llx idx %u apsc_%s busy=%u apsc_pending=%u", cl, (unsigned long long)rb,
             (u32)cpuperf_psc_idx(&p->cl[cl], rb), (rb & PSC_B23) ? "off" : "on", (u32)((rb >> 31) & 1u), (u32)((rb >> 7) & 1u));
    say(io, line);
    return 0;
}

enum cpuperf_raise_why cpuperf_unlatch_check(const struct cpuperf_raise_state *st, s32 ctrl_mc)
{
    if (!st || !st->svc_owner || st->mode == GUARD_DISARMED)
        return CRW_NOT_ARMED;
    if (!st->latched)
        return CRW_NOT_LATCHED;
    if (!st->have_gts || st->gts_fresh_mask != (1u << GTS_NCLUSTER) - 1u || st->bad_mask != 0 || st->t_eff_mc == INT32_MAX)
        return CRW_NO_FRESH;
    if (st->gts_state == GTS_DEAD || st->gts_why != GTS_WHY_NONE || st->deadman_latched)
        return CRW_TRIP;
    if (st->t_eff_mc >= ctrl_mc)
        return CRW_TOO_HOT;
    return CRW_OK;
}

int cpuperf_unlatch_exec(struct cpuperf_svc *s, const struct cpuperf_raise_io *io)
{
    struct cpuperf_raise_state st;
    enum cpuperf_raise_why why;
    char line[200];

    cpuperf_raise_state_of(&st, s, 0, 1);
    why = cpuperf_unlatch_check(&st, s->gc.ctrl_mc);
    if (why != CRW_OK) {
        if (st.t_eff_mc == INT32_MAX)
            snprintf(line, sizeof line, "cpuperf: unlatch refused %s (nothing changed): mode=%u latched=%u hard=%u t_eff=bad bad=0x%x fresh=0x%x",
                     cpuperf_raise_why_str(why), (u32)st.mode, (u32)st.latched, s->gs.hard_entries, st.bad_mask, st.gts_fresh_mask);
        else
            snprintf(line, sizeof line, "cpuperf: unlatch refused %s (nothing changed): mode=%u latched=%u hard=%u t_eff=%d (limit %d) bad=0x%x fresh=0x%x",
                     cpuperf_raise_why_str(why), (u32)st.mode, (u32)st.latched, s->gs.hard_entries, st.t_eff_mc, s->gc.ctrl_mc, st.bad_mask,
                     st.gts_fresh_mask);
        say(io, line);
        return -1;
    }
    snprintf(line, sizeof line, "cpuperf: unlatch: mode=%u hard=%u t_eff=%d fresh=0x%x bad=0x%x: clearing the latch", (u32)st.mode, s->gs.hard_entries,
             st.t_eff_mc, st.gts_fresh_mask, st.bad_mask);
    say(io, line);
    s->gs.latched = false;
    s->gs.hard_entries = 0;
    snprintf(line, sizeof line, "cpuperf: unlatch done: latched=0 hard=0, the mode steps on from %u (EMERG -> CTRL -> NORMAL need their clear rounds)", (u32)s->gs.mode);
    say(io, line);
    return 0;
}
