/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tsens_gts.c: the G-TS round over the 63 T6050 cluster temperature sites (tsens_gts.h; design.md 23.2, 24.2, 24.3; plan Task
 * BU4-2). Pure, integer only. The only hardware access is io->rd32 of a site's sample PA (tsens_sample_pa); nothing is stored to
 * any device word (G5).
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC / thermal zone with EL2-backed registers),
 * later a native Windows driver. */
#include "tsens_gts.h"

void tsens_gts_init(struct tsens_gts *g)
{
    u8 *b = (u8 *)g;

    if (!g)
        return;
    for (u32 i = 0; i < sizeof(*g); i++)
        b[i] = 0;
    g->state = GTS_IDLE;
    g->why = GTS_WHY_NONE;
    for (u32 c = 0; c < GTS_NCLUSTER; c++)
        g->max_mc[c] = INT32_MIN;
}

static void all_missing(struct guard_sample out[GTS_NCLUSTER], u64 now_ms)
{
    for (u32 c = 0; c < GTS_NCLUSTER; c++) {
        out[c].present = false;
        out[c].mc = 0;
        out[c].t_ms = now_ms;
    }
}

static bool round_due(const struct tsens_gts *g, u64 now_ms)
{
    if (!g->started)
        return true;
    /* a clock that went back starts a round at once rather than freezing the source */
    return now_ms < g->last_round_ms || now_ms - g->last_round_ms >= GTS_ROUND_MS;
}

/* The end of a round (all sites read, or the round deadline): G3, G3b, G4 reductions, out[] filled, the round's words kept. */
static void finish(struct tsens_gts *g, u64 now_ms, struct guard_sample out[GTS_NCLUSTER])
{
    bool changed[GTS_NCLUSTER] = {false, false, false};

    for (u32 c = 0; c < GTS_NCLUSTER; c++) {
        g->max_mc[c] = INT32_MIN;
        g->nvalid[c] = 0;
    }
    /* compare every site read in this and in the previous round; a site not read in both keeps its count (G3 errs late) */
    for (u32 i = 0; i < TSENS_NSITES; i++) {
        u32 c = tsens_sites[i].cluster;

        if (c >= GTS_NCLUSTER || !g->have[i] || !g->prev_have[i])
            continue;
        if (g->raw[i] == g->prev[i]) {
            if (g->same_rounds[i] != 0xffffu)
                g->same_rounds[i]++;
        } else {
            g->same_rounds[i] = 0;
            changed[c] = true;
        }
    }
    /* reduction over the valid sites read this round (G4: a clear bit 31 is no sample, never a value) */
    for (u32 i = 0; i < TSENS_NSITES; i++) {
        u32 c = tsens_sites[i].cluster;
        struct tsens_sample s;
        s32 mc;

        if (c >= GTS_NCLUSTER || !g->have[i])
            continue;
        tsens_decode(g->raw[i], &s);
        if (!s.valid)
            continue;
        mc = tsens_cal_mc(s.t64, tsens_sites[i].cal64);
        if (g->nvalid[c] == 0 || mc > g->max_mc[c])
            g->max_mc[c] = mc;
        g->nvalid[c]++;
    }
    g->fresh_mask = 0;
    for (u32 c = 0; c < GTS_NCLUSTER; c++) {
        bool fresh;

        if (changed[c]) {
            if (!(g->ever_mask & (1u << c)))
                g->first_change_ms[c] = now_ms;
            g->ever_mask |= 1u << c;
            g->last_change_ms[c] = now_ms;
        }
        /* G3b: a change at most GTS_FRESH_MS ago; a last change that lies after now (clock went back) is not fresh */
        fresh = (g->ever_mask & (1u << c)) && now_ms >= g->last_change_ms[c] &&
                now_ms - g->last_change_ms[c] <= GTS_FRESH_MS;
        if (fresh)
            g->fresh_mask |= 1u << c;
        out[c].present = fresh && g->nvalid[c] > 0; /* a frozen site keeps its word in the maximum; the cluster is missing only when no site moved for GTS_FRESH_MS */
        out[c].mc = g->nvalid[c] > 0 ? g->max_mc[c] : 0;
        out[c].t_ms = now_ms;
    }
    for (u32 i = 0; i < TSENS_NSITES; i++) {
        g->prev[i] = g->raw[i];
        g->prev_have[i] = g->have[i];
    }
    if (g->rounds != 0xffffffffu)
        g->rounds++;
    g->last_round_ms = g->round_start_ms;
    g->state = GTS_IDLE;
}

bool tsens_gts_step(struct tsens_gts *g, const struct tsens_gts_io *io, u64 now_ms, u32 budget,
                    struct guard_sample out[GTS_NCLUSTER])
{
    if (!g || !io || !io->rd32 || !out)
        return false;

    if (g->state == GTS_DEAD) {
        /* G4 sticky: no load ever again; one all-missing round per GTS_ROUND_MS (a clock that went back gives one at once) */
        if (now_ms >= g->last_round_ms && now_ms - g->last_round_ms < GTS_ROUND_MS)
            return false;
        g->last_round_ms = now_ms;
        all_missing(out, now_ms);
        return true;
    }

    if (g->state == GTS_IDLE) {
        if (!round_due(g, now_ms))
            return false;
        g->next = 0;
        for (u32 i = 0; i < TSENS_NSITES; i++)
            g->have[i] = 0;
        g->round_start_ms = now_ms;
        g->started = true;
        g->state = GTS_READING;
    }

    for (u32 n = 0; n < budget && g->next < TSENS_NSITES; n++) {
        const struct tsens_site *t = &tsens_sites[g->next];
        u64 pa = 0;
        u32 v = 0;
        int rc;

        if (!tsens_sample_pa(t->cluster, t->sub, t->idx, &pa)) {
            g->next++; /* not reachable for the static table (BU3-1 checks every row); never a load of another PA */
            continue;
        }
        if (!g->all_sites && !tsens_site_proven(t->cluster, t->sub, t->idx)) {
            g->next++; /* a site no hardware run has read: no load (a skipped site is just not read this round) */
            continue;
        }
        rc = io->rd32(io->ctx, pa, &v);
        if (rc != 0) {
            g->state = GTS_DEAD;
            g->why = rc == 2 ? GTS_WHY_SERROR : GTS_WHY_FAULT;
            g->dead_pa = pa;
            g->last_round_ms = now_ms;
            for (u32 c = 0; c < GTS_NCLUSTER; c++) {
                g->max_mc[c] = INT32_MIN;
                g->nvalid[c] = 0;
            }
            g->fresh_mask = 0;
            all_missing(out, now_ms);
            return true;
        }
        g->raw[g->next] = v;
        g->have[g->next] = 1;
        g->next++;
    }

    if (g->next >= TSENS_NSITES ||
        (now_ms >= g->round_start_ms && now_ms - g->round_start_ms >= GTS_ROUND_MS)) {
        finish(g, now_ms, out);
        return true;
    }
    return false;
}

/* ---- seqlock carrier: one writer (the reading core), readers on the guard host ---- */

void tsens_gts_publish(struct tsens_gts_pub *p, const struct tsens_gts *g, const struct guard_sample out[GTS_NCLUSTER])
{
    u32 odd, round;

    if (!p || !g || !out)
        return;
    odd = __atomic_load_n(&p->seq, __ATOMIC_RELAXED) | 1u;
    __atomic_store_n(&p->seq, odd, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE); /* the odd seq is visible before any field store */
    round = __atomic_load_n(&p->round, __ATOMIC_RELAXED) + 1u;
    __atomic_store_n(&p->round, round, __ATOMIC_RELAXED);
    __atomic_store_n(&p->state, g->state, __ATOMIC_RELAXED);
    for (u32 c = 0; c < GTS_NCLUSTER; c++) {
        __atomic_store_n(&p->mc[c], out[c].mc, __ATOMIC_RELAXED);
        __atomic_store_n(&p->present[c], (u8)(out[c].present ? 1u : 0u), __ATOMIC_RELAXED);
        __atomic_store_n(&p->t_ms[c], out[c].t_ms, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&p->fresh_mask, g->fresh_mask, __ATOMIC_RELAXED);
    __atomic_store_n(&p->why, g->why, __ATOMIC_RELAXED);
    __atomic_store_n(&p->dead_pa, g->dead_pa, __ATOMIC_RELAXED);
    __atomic_store_n(&p->seq, odd + 1u, __ATOMIC_RELEASE);
}

bool tsens_gts_consume_info(const struct tsens_gts_pub *p, u32 *last_round, struct guard_sample out[GTS_NCLUSTER],
                            struct tsens_gts_info *info)
{
    struct guard_sample tmp[GTS_NCLUSTER];
    struct tsens_gts_info inf;
    u32 s1, s2;

    if (!p || !last_round || !out)
        return false;
    s1 = __atomic_load_n(&p->seq, __ATOMIC_ACQUIRE);
    if (s1 & 1u)
        return false;
    inf.round = __atomic_load_n(&p->round, __ATOMIC_RELAXED);
    inf.state = __atomic_load_n(&p->state, __ATOMIC_RELAXED);
    for (u32 c = 0; c < GTS_NCLUSTER; c++) {
        tmp[c].mc = __atomic_load_n(&p->mc[c], __ATOMIC_RELAXED);
        tmp[c].present = __atomic_load_n(&p->present[c], __ATOMIC_RELAXED) != 0;
        tmp[c].t_ms = __atomic_load_n(&p->t_ms[c], __ATOMIC_RELAXED);
    }
    inf.fresh_mask = __atomic_load_n(&p->fresh_mask, __ATOMIC_RELAXED);
    inf.why = __atomic_load_n(&p->why, __ATOMIC_RELAXED);
    inf.dead_pa = __atomic_load_n(&p->dead_pa, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE); /* the field loads complete before the second seq load */
    s2 = __atomic_load_n(&p->seq, __ATOMIC_RELAXED);
    if (s1 != s2 || inf.round == 0 || inf.round == *last_round)
        return false;
    for (u32 c = 0; c < GTS_NCLUSTER; c++)
        out[c] = tmp[c];
    if (info)
        *info = inf;
    *last_round = inf.round;
    return true;
}

bool tsens_gts_consume(const struct tsens_gts_pub *p, u32 *last_round, struct guard_sample out[GTS_NCLUSTER])
{
    return tsens_gts_consume_info(p, last_round, out, NULL);
}
