/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Stage-2 CPPC register model; see cppc_model.h. Shim reason: Windows has no Apple DVFS or SMC
 * driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a native Windows driver.
 *
 * Concurrency: the trap handler of any vCPU writes the request registers and clears PERF_LIMITED;
 * the service core runs cppc_guard_update and cppc_cluster_target. Every shared field is accessed
 * with __atomic builtins; PERF_LIMITED is only ever changed by one atomic OR (EL2) or one atomic
 * exchange (guest write of 0), never a read-modify-write split across the two writers (B5). */
#include "cppc_model.h"
#include "cppc_ctr.h"

enum kind { K_FAULT, K_RESERVED, K_REQ, K_PL, K_GUAR, K_CTR, K_TMP, K_MODE, K_OSC };

static u8 top_idx(const struct cppc_cluster *c)
{
    u8 n = c->nstates > CPPC_MAX_STATES ? (u8)CPPC_MAX_STATES : c->nstates;
    return n ? (u8)(n - 1u) : 0;
}

static u8 bound_idx(const struct cppc_cluster *c, u8 idx)
{
    u8 t = top_idx(c);
    return idx > t ? t : idx;
}

static u32 idx_mhz(const struct cppc_cluster *c, u8 idx)
{
    if (!c || c->nstates == 0)
        return 0;
    return c->khz[bound_idx(c, idx)] / 1000u;
}

u32 cppc_lowest(const struct cppc_cluster *c) { return idx_mhz(c, 0); }
u32 cppc_nominal(const struct cppc_cluster *c) { return c ? idx_mhz(c, c->ceil_idx) : 0; }
u32 cppc_highest(const struct cppc_cluster *c) { return c ? idx_mhz(c, c->max_idx) : 0; }
u32 cppc_guaranteed(const struct cppc_cluster *c, u8 cap)
{
    if (!c)
        return 0;
    u8 g = c->guar_idx ? c->guar_idx : c->ceil_idx;
    return idx_mhz(c, cap < g ? cap : g);
}

u8 cppc_perf_to_idx(const struct cppc_cluster *c, u32 perf)
{
    if (!c || c->nstates == 0 || perf == 0 || perf < cppc_lowest(c))
        return 0;
    u8 maxi = bound_idx(c, c->max_idx);
    for (u8 i = 0; i <= maxi; i++)
        if (c->khz[i] / 1000u >= perf)
            return i;
    return maxi; /* above Highest */
}

void cppc_model_init(struct cppc_model *m, const struct cppc_cluster *cl, u8 ncl, const u8 *cpu_cluster, u8 ncpu)
{
    if (!m)
        return;
    u8 *p = (u8 *)m; /* byte-wise, padding included */
    for (u32 i = 0; i < sizeof(*m); i++)
        p[i] = 0;
    m->t_eff_mc = INT32_MAX;
    m->guard_mode = GUARD_DISARMED;
    if (!cl)
        ncl = 0;
    if (!cpu_cluster)
        ncpu = 0;
    m->ncl = ncl > CPPC_MAX_CLUSTERS ? (u8)CPPC_MAX_CLUSTERS : ncl;
    m->ncpu = ncpu > CPPC_MAX_CPUS ? (u8)CPPC_MAX_CPUS : ncpu;
    for (u32 c = 0; c < m->ncl; c++) {
        m->cl[c] = cl[c];
        m->guaranteed_mhz[c] = cppc_guaranteed(&m->cl[c], 0xff);
        m->guaranteed_t_ms[c] = CPPC_GUARANTEED_NEVER;
    }
    for (u32 i = 0; i < m->ncpu; i++) {
        struct cppc_cpu *u = &m->cpu[i];
        u->cluster = cpu_cluster[i];
        if (u->cluster < m->ncl) {
            u->minimum = cppc_lowest(&m->cl[u->cluster]);
            u->maximum = cppc_highest(&m->cl[u->cluster]);
        }
    }
}

/* Classifies an access; *cpu and *reg are set for the per-CPU block. */
static enum kind decode(const struct cppc_model *m, u32 off, u8 width, u32 *cpu, u32 *reg)
{
    if (width != 4 && width != 8)
        return K_FAULT;
    if (off >= CPPC_WIN_SIZE || off > CPPC_WIN_SIZE - width || (off & (width - 1u)) != 0)
        return K_FAULT;
    if (off < CPPC_MAX_CPUS * CPPC_CPU_STRIDE) {
        *cpu = off / CPPC_CPU_STRIDE;
        *reg = off % CPPC_CPU_STRIDE;
        if (*cpu >= m->ncpu || *reg >= CPPC_ENABLE + 4u)
            return K_RESERVED;
        if (*reg >= CPPC_REF_CTR && *reg < CPPC_GUARANTEED) /* the two 64-bit counters */
            return width == 8 ? K_CTR : K_FAULT;            /* alignment checked above */
        if (width != 4)
            return K_FAULT;
        switch (*reg) {
        case CPPC_PERF_LIMITED:
            return K_PL;
        case CPPC_GUARANTEED:
            return K_GUAR;
        default: /* DESIRED, MINIMUM, MAXIMUM, ENABLE */
            return K_REQ;
        }
    }
    if (off == CPPC_TMP_DK)
        return width == 4 ? K_TMP : K_FAULT;
    if (off == CPPC_GUARD_MODE)
        return K_MODE; /* width 8 at 0x804 is misaligned, refused above */
    if (off >= CPPC_OSC_BASE && off < CPPC_OSC_BASE + 4u * CPPC_OSC_WORDS)
        return K_OSC; /* alignment and the end of the window are checked above: an 8-byte access covers two words, 0xfcc is refused */
    return K_RESERVED;
}

static u32 *req_field(struct cppc_cpu *u, u32 reg)
{
    switch (reg) {
    case CPPC_DESIRED:
        return &u->desired;
    case CPPC_MINIMUM:
        return &u->minimum;
    case CPPC_MAXIMUM:
        return &u->maximum;
    default:
        return &u->enable;
    }
}

int cppc_reg_write(struct cppc_model *m, u32 off, u8 width, u64 v)
{
    u32 cpu = 0, reg = 0;
    if (!m)
        return CPPC_FAULT;
    enum kind k = decode(m, off, width, &cpu, &reg);
    struct cppc_cpu *u = &m->cpu[cpu];
    switch (k) {
    case K_FAULT:
        __atomic_fetch_add(&m->ctr.bad_access, 1u, __ATOMIC_RELAXED);
        return CPPC_FAULT;
    case K_RESERVED:
        return CPPC_OK;
    case K_OSC:
        for (u32 w = (off - CPPC_OSC_BASE) / 4u, k = 0; k < width / 4u; k++)
            __atomic_store_n(&m->acct.osc_w[w + k], (u32)(v >> (32u * k)), __ATOMIC_RELAXED);
        return CPPC_OK;
    case K_REQ:
        __atomic_store_n(req_field(u, reg), (u32)v, __ATOMIC_RELAXED);
        if (u->cluster < m->ncl)
            __atomic_fetch_or(&m->dirty_mask, 1u << u->cluster, __ATOMIC_RELEASE);
        return CPPC_OK;
    case K_PL:
        if ((u32)v == 0)
            (void)__atomic_exchange_n(&u->perf_limited, 0u, __ATOMIC_ACQ_REL); /* clears both bits at once (B5) */
        else
            __atomic_fetch_add(&m->ctr.perf_limited_wr_nz, 1u, __ATOMIC_RELAXED);
        return CPPC_OK;
    default: /* GUARANTEED, counters, TMP_DK, GUARD_MODE */
        __atomic_fetch_add(&m->ctr.ro_writes, 1u, __ATOMIC_RELAXED);
        return CPPC_OK;
    }
}

static u32 tmp_dk(s32 t_eff_mc)
{
    if (t_eff_mc < 5000 || t_eff_mc > 130000)
        return CPPC_TMP_INVALID_DK; /* R-C4, B9: an invalid reading is _PSV + 1 C, never _CRT */
    return (u32)(t_eff_mc / 100) + 2732u;
}

static int ctr_read(const struct cppc_ctrs *ctrs, u32 cpu, u32 reg, u64 now_ns, u64 *v)
{
    u64 ref, del;
    if (!ctrs || cpu >= ctrs->n) {
        *v = 0; /* no counter block for this CPU */
        return CPPC_OK;
    }
    if (!cppc_ctr_read(ctrs, (u8)cpu, now_ns, &ref, &del))
        return CPPC_RETRY;
    *v = reg == CPPC_REF_CTR ? ref : del;
    return CPPC_OK;
}

int cppc_reg_read(const struct cppc_model *m, const struct cppc_ctrs *ctrs, u64 now_ns, u32 off, u8 width, u64 *v)
{
    u32 cpu = 0, reg = 0;
    if (!m || !v)
        return CPPC_FAULT;
    enum kind k = decode(m, off, width, &cpu, &reg);
    const struct cppc_cpu *u = &m->cpu[cpu];
    switch (k) {
    case K_FAULT:
        return CPPC_FAULT;
    case K_REQ:
        *v = __atomic_load_n(reg == CPPC_DESIRED ? &u->desired : reg == CPPC_MINIMUM ? &u->minimum
                             : reg == CPPC_MAXIMUM ? &u->maximum : &u->enable, __ATOMIC_RELAXED);
        return CPPC_OK;
    case K_PL:
        *v = __atomic_load_n(&u->perf_limited, __ATOMIC_ACQUIRE);
        return CPPC_OK;
    case K_GUAR:
        *v = u->cluster < m->ncl ? __atomic_load_n(&m->guaranteed_mhz[u->cluster], __ATOMIC_RELAXED) : 0;
        return CPPC_OK;
    case K_TMP:
        *v = tmp_dk(__atomic_load_n(&m->t_eff_mc, __ATOMIC_RELAXED));
        return CPPC_OK;
    case K_MODE:
        *v = __atomic_load_n(&m->guard_mode, __ATOMIC_RELAXED);
        return CPPC_OK;
    case K_CTR:
        return ctr_read(ctrs, cpu, reg, now_ns, v);
    case K_OSC:
        *v = 0;
        for (u32 w = (off - CPPC_OSC_BASE) / 4u, k = 0; k < width / 4u; k++)
            *v |= (u64)__atomic_load_n(&m->acct.osc_w[w + k], __ATOMIC_RELAXED) << (32u * k);
        return CPPC_OK;
    default: /* reserved */
        *v = 0;
        return CPPC_OK;
    }
}

static u32 acct_slot(u32 reg)
{
    switch (reg) {
    case CPPC_DESIRED:
        return CPPC_ACCT_DESIRED;
    case CPPC_MINIMUM:
        return CPPC_ACCT_MINIMUM;
    case CPPC_MAXIMUM:
        return CPPC_ACCT_MAXIMUM;
    case CPPC_PERF_LIMITED:
        return CPPC_ACCT_PERF_LIMITED;
    case CPPC_REF_CTR:
        return CPPC_ACCT_REF_CTR;
    case CPPC_DEL_CTR:
        return CPPC_ACCT_DEL_CTR;
    case CPPC_GUARANTEED:
        return CPPC_ACCT_GUARANTEED;
    default: /* CPPC_ENABLE */
        return CPPC_ACCT_ENABLE;
    }
}

void cppc_acct_note(struct cppc_model *m, u32 off, u8 width, bool write)
{
    u32 cpu = 0, reg = 0, slot;

    if (!m)
        return;
    switch (decode(m, off, width, &cpu, &reg)) {
    case K_REQ:
    case K_PL:
    case K_GUAR:
    case K_CTR:
        slot = acct_slot(reg);
        break;
    case K_TMP:
        slot = CPPC_ACCT_TMP_DK;
        break;
    case K_MODE:
        slot = CPPC_ACCT_GUARD_MODE;
        break;
    case K_OSC:
        __atomic_fetch_add(&m->acct.osc_n, 1u, __ATOMIC_RELAXED);
        return;
    default: /* refused or reserved: nothing to count here (bad_access is counted by the write) */
        return;
    }
    __atomic_fetch_add(write ? &m->acct.wr[slot] : &m->acct.rd[slot], 1u, __ATOMIC_RELAXED);
}

/* S§5: clamp(DESIRED or Lowest when 0, MINIMUM, MAXIMUM); MAXIMUM is applied last, so it wins
 * when MINIMUM > MAXIMUM. */
static u32 cpu_request(const struct cppc_cpu *u, u32 lowest)
{
    u32 d = __atomic_load_n(&u->desired, __ATOMIC_RELAXED);
    u32 lo = __atomic_load_n(&u->minimum, __ATOMIC_RELAXED);
    u32 hi = __atomic_load_n(&u->maximum, __ATOMIC_RELAXED);
    u32 r = d ? d : lowest;
    if (r < lo)
        r = lo;
    if (r > hi)
        r = hi;
    return r;
}

static bool cpu_in(const struct cppc_cpu *u, u8 cl)
{
    return u->cluster == cl && (__atomic_load_n(&u->enable, __ATOMIC_RELAXED) & 1u);
}

u8 cppc_cluster_target(const struct cppc_model *m, u8 cl, u8 guard_cap)
{
    if (!m || guard_cap == GUARD_CAP_NONE || cl >= m->ncl)
        return CPPC_NO_TARGET; /* DISARMED: EL2 applies no CPPC request at all */
    const struct cppc_cluster *c = &m->cl[cl];
    u32 lowest = cppc_lowest(c), req = 0;
    bool any = false;
    for (u32 i = 0; i < m->ncpu; i++) {
        if (!cpu_in(&m->cpu[i], cl))
            continue;
        u32 r = cpu_request(&m->cpu[i], lowest);
        if (!any || r > req)
            req = r;
        any = true;
    }
    if (!any)
        return CPPC_NO_TARGET;
    u8 idx = cppc_perf_to_idx(c, req);
    if (idx > guard_cap)
        idx = guard_cap;
    return bound_idx(c, idx > c->max_idx ? c->max_idx : idx);
}

static bool guaranteed_due(u64 last_ms, u64 now_ms)
{
    return last_ms == CPPC_GUARANTEED_NEVER || (now_ms >= last_ms && now_ms - last_ms >= CPPC_GUARANTEED_MIN_MS);
}

void cppc_guard_update(struct cppc_model *m, u32 guard_mode, const u8 caps[4], s32 t_eff_mc, u64 now_ms)
{
    if (!m)
        return;
    __atomic_store_n(&m->guard_mode, guard_mode, __ATOMIC_RELAXED);
    __atomic_store_n(&m->t_eff_mc, t_eff_mc, __ATOMIC_RELAXED);
    bool soft = guard_mode == GUARD_NORMAL || guard_mode == GUARD_CTRL;

    /* GUARANTEED: long-term limits (the walked CTRL cap, a latched ceiling), at most once per 1000 ms (B6, B7) */
    for (u8 c = 0; c < m->ncl; c++) {
        const struct cppc_cluster *k = &m->cl[c];
        u8 cap = caps ? caps[c] : (u8)GUARD_CAP_NONE;
        u32 want = soft ? cppc_guaranteed(k, cap) : m->pending_guaranteed[c];
        u32 cur = __atomic_load_n(&m->guaranteed_mhz[c], __ATOMIC_RELAXED);
        if (want == 0)
            continue; /* nothing held (DISARMED, EMERG) or a cluster without states */
        if (want == cur) {
            m->pending_guaranteed[c] = 0; /* a held change that reverted */
            continue;
        }
        if (guaranteed_due(m->guaranteed_t_ms[c], now_ms)) {
            __atomic_store_n(&m->guaranteed_mhz[c], want, __ATOMIC_RELAXED);
            m->guaranteed_t_ms[c] = now_ms;
            m->pending_guaranteed[c] = 0;
        } else if (m->pending_guaranteed[c] != want) {
            m->pending_guaranteed[c] = want;
            m->ctr.guaranteed_held++;
        }
    }

    /* PERF_LIMITED: EMERG is the short-term event (B6); re-set after a guest clear is allowed (U-G4-4) */
    if (guard_mode != GUARD_EMERG)
        return;
    for (u8 c = 0; c < m->ncl; c++) {
        const struct cppc_cluster *k = &m->cl[c];
        u8 tgt = cppc_cluster_target(m, c, caps ? caps[c] : (u8)GUARD_CAP_NONE);
        if (tgt == CPPC_NO_TARGET)
            continue;
        u32 granted = idx_mhz(k, tgt), hi = cppc_highest(k), lowest = cppc_lowest(k);
        for (u32 i = 0; i < m->ncpu; i++) {
            struct cppc_cpu *u = &m->cpu[i];
            if (!cpu_in(u, c))
                continue;
            u32 r = cpu_request(u, lowest);
            u32 mn = __atomic_load_n(&u->minimum, __ATOMIC_RELAXED);
            u32 bits = 0;
            if ((r < hi ? r : hi) > granted) /* capped at Highest: CppcMaxIndex never sets a bit */
                bits |= CPPC_PL_DESIRED;
            if (granted < (mn < hi ? mn : hi))
                bits |= CPPC_PL_MINIMUM;
            if (bits)
                __atomic_fetch_or(&u->perf_limited, bits, __ATOMIC_RELEASE);
        }
    }
}
