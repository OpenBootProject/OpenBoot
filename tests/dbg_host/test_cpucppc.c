// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* test_cpucppc.c: the CPPC applier (cpuperf_policy.c cppc_step) against a simulated DVFS with the hardware facts of runs cpu-raise-4/5/6
 * (c1 to idx >= 4 refused while c0 is at idx >= 4; P to idx >= 16 refused unless both M clusters are at idx 0; a refused request leaves
 * TGT where it was and PSC[4:0] holding the refused value), the real cppc_model.c as the guest's register file, the guard on top. */
#include "dbg_test.h"
#include "cppc_model.h"
#include "cpuperf_plan.h"
#include "cpuperf_policy.h"
#include "cpuperf_psc.h"
#include "soc/t6050/cpuperf_t6050.h"
#include <string.h>

static const u64 PSC_PA[3] = {0x210e20020ULL, 0x211e20020ULL, 0x212e20020ULL};

struct sim {
    u64 psc[3];       /* the held copy: PSC[4:0] of the last store */
    u8 tgt[3], cur[3]; /* PSC values (idx + 2) */
    u32 busy_left[3]; /* status reads that still show busy after a taken store */
    u32 busy_reads;   /* busy duration of a taken store */
    u32 refused, stores, same_idx_stores;
    bool hidden_cap_on; /* a refusal the planner does not know about: c0 above hidden_cap */
    u8 hidden_cap;
    bool hw_limit_on; /* the SoC limits c0: a store above hw_limit is ACCEPTED (TGT moves) but CUR stays at hw_limit (HW 2026-11-14, 0x1f0) */
    u8 hw_limit, hw_limit_cl; /* the limited cluster (0 by default) */
    bool stuck[3];    /* a refused cluster stops following (cpu-idx4) */
    bool stuck_on_refusal;
    u32 log_n;
    u8 log_cl[64], log_idx[64];
};

static u8 sim_idx(const struct sim *s, u32 i) { return (u8)(s->cur[i] - 2); }

static bool sim_would_refuse(const struct sim *s, u32 i, u8 idx)
{
    u8 c[3] = {sim_idx(s, 0), sim_idx(s, 1), sim_idx(s, 2)};

    if (s->stuck[i])
        return true;
    if (s->hidden_cap_on && i == 0 && idx > s->hidden_cap)
        return true;
    if (idx <= c[i])
        return false;
    if (i == 1 && idx >= 4 && c[0] >= 4)
        return true;
    if (i == 2 && idx >= 16 && (c[0] != 0 || c[1] != 0))
        return true;
    return false;
}

static u64 sim_rd(void *ctx, u64 pa)
{
    struct sim *s = ctx;

    for (u32 i = 0; i < 3; i++) {
        if (pa == PSC_PA[i])
            return s->psc[i];
        if (pa == PSC_PA[i] + DVFS_STATUS_OFF) {
            u64 w;

            if (!s->hw_limit_on && !s->busy_left[i])
                s->cur[i] = s->tgt[i]; /* the limit lifted: the hardware gets to its target on its own */
            w = (u64)s->tgt[i] | ((u64)s->cur[i] << 5);

            if (s->busy_left[i]) {
                w |= 1ULL << 31;
                if (--s->busy_left[i] == 0)
                    s->cur[i] = s->tgt[i];
            }
            return w;
        }
    }
    return 0;
}

static int sim_wr(void *ctx, u64 pa, u64 v)
{
    struct sim *s = ctx;

    for (u32 i = 0; i < 3; i++) {
        if (pa != PSC_PA[i])
            continue;
        u8 val = (u8)(v & 0x1f), idx = (u8)(val - 2);

        s->stores++;
        if (s->log_n < 64) {
            s->log_cl[s->log_n] = (u8)i;
            s->log_idx[s->log_n] = idx;
            s->log_n++;
        }
        if (val == s->tgt[i] && !s->stuck[i])
            s->same_idx_stores++;
        s->psc[i] = (s->psc[i] & ~0x1fULL) | val;
        if (sim_would_refuse(s, i, idx)) {
            s->refused++;
            if (s->stuck_on_refusal)
                s->stuck[i] = true;
            return 0; /* silently dropped: TGT stays */
        }
        s->tgt[i] = val;
        if (i == s->hw_limit_cl && s->hw_limit_on && idx > s->hw_limit) {
            s->cur[i] = (u8)(s->hw_limit + 2); /* accepted, not delivered, not busy */
            return 0;
        }
        if (s->busy_reads)
            s->busy_left[i] = s->busy_reads;
        else
            s->cur[i] = val;
        return 0;
    }
    return -1;
}

static void sim_init(struct sim *s)
{
    memset(s, 0, sizeof *s);
    s->psc[0] = 0x400000u | 6; /* the iBoot state: c0 idx 4, c1 and c2 idx 0 */
    s->psc[1] = 0x400000u | 2;
    s->psc[2] = 0x400000u | 2;
    s->tgt[0] = s->cur[0] = 6;
    s->tgt[1] = s->cur[1] = 2;
    s->tgt[2] = s->cur[2] = 2;
}

/* ---- the guest side: the real model ---- */

struct world {
    struct sim sim;
    struct psc_io io;
    struct cppc_model m;
    struct cpuperf_cppc_src src;
    struct cpuperf_policy p;
    struct guard_state g;
    u32 applied_calls;
    u8 applied_last[3];
    bool act_on;   /* the source offers the running-vCPU count (cpuperf-r2) */
    u32 act[3];    /* running vCPUs per cluster */
};

static u8 w_target(void *ctx, u32 cl, u8 cap)
{
    struct world *w = ctx;

    return cppc_cluster_target(&w->m, (u8)cl, cap);
}

static void w_applied(void *ctx, u32 cl, u8 idx, u64 now)
{
    struct world *w = ctx;

    (void)now;
    w->applied_calls++;
    w->applied_last[cl] = idx;
}

static u32 w_active(void *ctx, u32 cl)
{
    struct world *w = ctx;

    return w->act_on ? w->act[cl] : CPUPERF_ACTIVE_UNKNOWN;
}

static void w_init(struct world *w)
{
    struct cppc_cluster cl[3];
    u8 map[18];
    static const u8 top[3] = {14, 14, 18};

    memset(w, 0, sizeof *w);
    sim_init(&w->sim);
    w->io = (struct psc_io){sim_rd, sim_wr, &w->sim};
    memset(cl, 0, sizeof cl);
    for (int c = 0; c < 3; c++) {
        cl[c].nstates = (u8)(top[c] + 1);
        cl[c].ceil_idx = cl[c].max_idx = top[c];
        memcpy(cl[c].khz, cpuperf_t6050[c].khz, (top[c] + 1u) * sizeof(u32));
    }
    for (int i = 0; i < 18; i++)
        map[i] = i < 6 ? 0 : i < 12 ? 1 : 2;
    cppc_model_init(&w->m, cl, 3, map, 18);
    w->src = (struct cpuperf_cppc_src){w, w_target, w_applied, NULL, NULL, w_active};
    cpuperf_policy_init(&w->p, cpuperf_t6050, 3, &w->io);
    w->p.write_build = true;
    w->p.owned = true;
    w->p.cppc = &w->src;
    for (int i = 0; i < 3; i++) {
        struct cpuperf_cl_state *s = &w->p.st[i];

        s->boot_idx = s->cur_idx = s->target = s->at_idx = i == 0 ? 4 : 0;
    }
    memset(&w->g, 0, sizeof w->g);
    w->g.mode = GUARD_NORMAL;
    w->g.cap[0] = w->g.cap[1] = 14;
    w->g.cap[2] = 18;
    w->g.cap[3] = GUARD_CAP_NONE;
}

/* the guest asks for `mhz` on every CPU of cluster cl, ENABLE set */
static void ask(struct world *w, u32 cl, u32 mhz)
{
    for (u32 i = 0; i < 18; i++) {
        u32 c = i < 6 ? 0 : i < 12 ? 1 : 2;

        if (c != cl)
            continue;
        CHECK_EQ(cppc_reg_write(&w->m, i * CPPC_CPU_STRIDE + CPPC_ENABLE, 4, 1), CPPC_OK);
        CHECK_EQ(cppc_reg_write(&w->m, i * CPPC_CPU_STRIDE + CPPC_DESIRED, 4, mhz), CPPC_OK);
    }
}

static void steps(struct world *w, u32 n)
{
    for (u32 i = 0; i < n; i++) {
        w->p.now_ms++;
        cpuperf_runtime_step(&w->p, &w->g);
    }
}

static u8 at(const struct world *w, u32 cl) { return sim_idx(&w->sim, cl); }

TEST(cppc_no_request_holds_the_boot_state)
{
    struct world w;

    w_init(&w);
    steps(&w, 50);
    CHECK_EQ(w.sim.stores, 0);
    CHECK_EQ(at(&w, 0), 4);
    CHECK_EQ(at(&w, 1), 0);
}

TEST(cppc_single_cluster_up_in_jumps_of_four)
{
    struct world w;

    w_init(&w);
    ask(&w, 2, 4512); /* P to its Highest, idx 18, while c0 stays at 4 */
    steps(&w, 80);
    CHECK_EQ(w.sim.refused, 0);
    CHECK_EQ(at(&w, 2), 18);
    CHECK_EQ(at(&w, 1), 0);
    CHECK_EQ(w.sim.same_idx_stores, 0);
    for (u32 i = 1; i < w.sim.log_n; i++) /* no jump above 4 */
        if (w.sim.log_cl[i] == 2)
            CHECK(w.sim.log_idx[i] <= 18);
}

TEST(cppc_both_m_clusters_to_highest_from_the_boot_state)
{
    struct world w;

    w_init(&w);
    ask(&w, 0, 4380);
    ask(&w, 1, 4380);
    steps(&w, 120);
    CHECK_EQ(w.sim.refused, 0); /* c1 > 3 while c0 was at 4: c0 was parked first */
    CHECK_EQ(at(&w, 0), 14);
    CHECK_EQ(at(&w, 1), 14);
    CHECK(w.p.ca[0].parks >= 1);
    CHECK_EQ(w.sim.same_idx_stores, 0);
    CHECK_EQ(w.p.ca[0].not_taken + w.p.ca[1].not_taken, 0);
    CHECK(w.applied_calls >= 6);
}

TEST(cppc_full_load_p_above_15_with_m_high)
{
    struct world w;

    w_init(&w);
    ask(&w, 0, 4380);
    ask(&w, 1, 4380);
    ask(&w, 2, 4512);
    steps(&w, 300);
    CHECK_EQ(w.sim.refused, 0);
    CHECK_EQ(at(&w, 0), 14);
    CHECK_EQ(at(&w, 1), 14);
    CHECK_EQ(at(&w, 2), 18);
    CHECK_EQ(w.sim.same_idx_stores, 0);
}

TEST(cppc_request_is_the_max_over_the_clusters_cpus_and_follows_down)
{
    struct world w;

    w_init(&w);
    ask(&w, 0, 1344);
    CHECK_EQ(cppc_reg_write(&w.m, 3 * CPPC_CPU_STRIDE + CPPC_DESIRED, 4, 3000), CPPC_OK); /* cpu3 asks for 3000 MHz = idx 6 (3240) */
    steps(&w, 30);
    CHECK_EQ(at(&w, 0), 6);
    ask(&w, 0, 1344);
    steps(&w, 30);
    CHECK_EQ(at(&w, 0), 0);
    CHECK_EQ(w.sim.refused, 0);
}

TEST(cppc_busy_status_is_waited_for_not_overtaken)
{
    struct world w;

    w_init(&w);
    w.sim.busy_reads = 4; /* a taken store shows busy for four status reads */
    ask(&w, 2, 4512);
    steps(&w, 300);
    CHECK_EQ(w.sim.refused, 0);
    CHECK_EQ(at(&w, 2), 18);
    CHECK_EQ(w.p.ca[2].not_taken, 0);
}

TEST(cppc_guard_always_wins_hard_passive_and_recovery)
{
    struct world w;

    w_init(&w);
    ask(&w, 0, 4380);
    ask(&w, 1, 4380);
    ask(&w, 2, 4512);
    steps(&w, 300);
    CHECK_EQ(at(&w, 0), 14);
    CHECK_EQ(at(&w, 2), 18);

    w.g.mode = GUARD_CTRL; /* cap 2 */
    w.g.cap[0] = w.g.cap[1] = w.g.cap[2] = 2;
    steps(&w, 20);
    CHECK_EQ(at(&w, 0), 2);
    CHECK_EQ(at(&w, 1), 2);
    CHECK_EQ(at(&w, 2), 2);

    w.g.mode = GUARD_EMERG;
    w.g.cap[0] = w.g.cap[1] = w.g.cap[2] = 0;
    steps(&w, 20);
    CHECK_EQ(at(&w, 0), 0);
    CHECK_EQ(at(&w, 1), 0);
    CHECK_EQ(at(&w, 2), 0);

    w.g.mode = GUARD_NORMAL; /* back to NORMAL: the guest's requests come back, in the safe order */
    w.g.cap[0] = w.g.cap[1] = 14;
    w.g.cap[2] = 18;
    steps(&w, 400);
    CHECK_EQ(w.sim.refused, 0);
    CHECK_EQ(at(&w, 0), 14);
    CHECK_EQ(at(&w, 1), 14);
    CHECK_EQ(at(&w, 2), 18);
}

TEST(cppc_lowering_is_issued_before_any_raise)
{
    struct world w;

    w_init(&w);
    ask(&w, 0, 4380);
    ask(&w, 1, 4380);
    steps(&w, 120);
    CHECK_EQ(at(&w, 0), 14);
    w.g.mode = GUARD_CTRL;
    w.g.cap[0] = w.g.cap[1] = w.g.cap[2] = 2;
    ask(&w, 2, 4512); /* the guest wants P high in the same moment the guard clamps: the first store is a lowering */
    w.sim.log_n = 0;
    steps(&w, 1);
    CHECK_EQ(w.sim.log_n, 1);
    CHECK(w.sim.log_idx[0] == 2);
}

TEST(cppc_disarmed_guard_applies_no_request)
{
    struct world w;

    w_init(&w);
    w.g.mode = GUARD_DISARMED;
    w.g.cap[0] = w.g.cap[1] = w.g.cap[2] = GUARD_CAP_NONE;
    ask(&w, 1, 4380);
    steps(&w, 50);
    CHECK_EQ(w.sim.stores, 0); /* target() is NO_TARGET without a cap: the cluster is held */
}

TEST(cppc_not_taken_is_capped_logged_and_retried_after_the_backoff)
{
    struct world w;
    struct cpuperf_event e;

    w_init(&w);
    w.sim.hidden_cap_on = true; /* a limit the planner does not know: c0 above idx 8 is dropped */
    w.sim.hidden_cap = 8;
    ask(&w, 0, 4380);
    steps(&w, 60);
    CHECK(w.sim.refused >= 1);
    CHECK_EQ(at(&w, 0), 8); /* held at the last good idx */
    CHECK_EQ(w.p.ca[0].cap, 8);
    CHECK_EQ(w.p.ca[0].not_taken, 1);
    CHECK_EQ(w.p.ca[0].backoff_ms, 2000);
    CHECK(cpuperf_event_pop(&w.p, &e));
    CHECK_EQ(e.kind, CPEV_NOT_TAKEN);
    CHECK_EQ(e.cl, 0);
    CHECK_EQ(e.a, 12); /* the request that was not taken: 8 + 4 */
    CHECK_EQ(e.b, 8);  /* capped at */
    CHECK_EQ(e.status & 0x1f, 10); /* the status word then: TGT stayed at idx 8 + 2 */
    {
        u32 refused = w.sim.refused;

        steps(&w, 1500); /* inside the 2 s back-off: the same idx is not issued again */
        CHECK_EQ(w.sim.refused, refused);
        CHECK_EQ(w.p.ca[0].cap, 8);
        steps(&w, 700); /* the back-off is over: the cap is dropped and the request above it is tried again */
        CHECK(w.sim.refused > refused);
        CHECK_EQ(w.p.ca[0].not_taken, 2);
        CHECK_EQ(w.p.ca[0].backoff_ms, 4000); /* doubled */
        CHECK_EQ(at(&w, 0), 8);
    }
    /* the re-sync store (the held copy had the refused value) was taken and cleared */
    steps(&w, 1200);
    CHECK_EQ(w.p.ca[0].resync, 0);
    CHECK_EQ(w.p.ca[0].dead, 0);
    CHECK_EQ((u32)(w.sim.psc[0] & 0x1f), 10);
}

/* HW 2026-11-16 (prod-cpu17fix6, all-core stress): c0 in re-sync to idx 12 while PSC[4:0] already held idx 12 + 2 (the field had changed
 * after the not-taken raise), so every re-sync try was a PSC_NOOP (noop=18303, one per 50 ms) and resync never cleared; the re-sync goes before
 * the planner, so c1 (blocked by c0 high, needs the park) stayed at idx 0 for minutes while Windows asked for idx 14. */
TEST(cppc_resync_whose_value_the_word_already_holds_ends_and_frees_the_planner)
{
    struct world w;

    w_init(&w);
    w.sim.hidden_cap_on = true; /* c0 above idx 8 is dropped once */
    w.sim.hidden_cap = 8;
    ask(&w, 0, 4380);
    for (u32 i = 0; i < 200 && !w.p.ca[0].resync; i++)
        steps(&w, 1);
    CHECK_EQ(w.p.ca[0].resync, 1);
    CHECK_EQ(w.p.ca[0].resync_idx, 8);
    w.sim.hidden_cap_on = false;
    w.sim.psc[0] = (w.sim.psc[0] & ~0x1fULL) | (8 + 2); /* the index field holds the re-sync value already: the store is a no-op */
    ask(&w, 1, 4380);
    steps(&w, 1200);
    CHECK_EQ(w.p.ca[0].resync, 0);
    CHECK_EQ(w.p.ca[0].dead, 0);
    CHECK(w.p.ca[0].noop <= 1);
    steps(&w, 3000);
    CHECK_EQ(at(&w, 1), 14); /* the planner ran: c0 parked, c1 raised */
    CHECK_EQ(at(&w, 0), 14);
}

/* HW 2026-11-16: P asked for idx 18, the SoC held it at 13 (hw-limited) even with both M clusters parked; each time the back-off ran out the
 * applier parked c0 and c1 at idx 0 again for the P raise to 17. P now climbs to 15 (no park needed) first and parks only from there. */
TEST(cppc_hw_limited_p_below_15_parks_no_m_cluster)
{
    struct world w;
    u32 parks0, parks1;

    w_init(&w);
    w.sim.hw_limit_on = true;
    w.sim.hw_limit_cl = 2;
    w.sim.hw_limit = 13;
    ask(&w, 0, 4380);
    ask(&w, 1, 4380);
    ask(&w, 2, 4512);
    steps(&w, 5000);
    CHECK_EQ(at(&w, 0), 14);
    CHECK_EQ(at(&w, 1), 14);
    CHECK_EQ(at(&w, 2), 13);
    parks0 = w.p.ca[0].parks;
    parks1 = w.p.ca[1].parks;
    steps(&w, 120000); /* two minutes of back-offs running out */
    CHECK_EQ(w.p.ca[0].parks, parks0);
    CHECK_EQ(w.p.ca[1].parks, parks1);
    CHECK_EQ(at(&w, 0), 14);
    CHECK_EQ(at(&w, 1), 14);
    CHECK(w.p.ca[2].noop < 5);
    /* the limit lifts: P reaches its accepted 15 by itself, then the park and the raise to 18 follow */
    w.sim.hw_limit_on = false;
    steps(&w, 40000);
    CHECK_EQ(at(&w, 2), 18);
}

TEST(cppc_failed_raises_alone_never_make_a_cluster_dead_and_the_backoff_caps_at_30s)
{
    struct world w;

    w_init(&w);
    w.sim.hidden_cap_on = true;
    w.sim.hidden_cap = 8;
    ask(&w, 0, 4380);
    steps(&w, 200000); /* 200 s of a request the hardware keeps dropping */
    CHECK(w.p.ca[0].not_taken >= 8);
    CHECK_EQ(w.p.ca[0].dead, 0);
    CHECK_EQ(w.p.ca[0].backoff_ms, 30000);
    CHECK_EQ(w.p.ca[0].hw_limited, 0);
    CHECK_EQ(at(&w, 0), 8);
    /* the hardware stops dropping it: the next try after the back-off is taken, the cap is gone and the back-off starts over */
    w.sim.hidden_cap_on = false;
    steps(&w, 31000);
    CHECK_EQ(at(&w, 0), 14);
    CHECK_EQ(w.p.ca[0].cap, CPUPERF_IDX_UNKNOWN);
    CHECK_EQ(w.p.ca[0].backoff_ms, 0);
}

TEST(cppc_hw_limited_is_delivered_cur_not_refused_not_capped_for_good)
{
    struct world w;
    struct cpuperf_event e;
    bool saw_hw = false, saw_nt = false;

    w_init(&w);
    w.sim.hw_limit_on = true; /* c0 accepts idx 14 but stops at 13 */
    w.sim.hw_limit = 13;
    ask(&w, 0, 4380);
    steps(&w, 300);
    CHECK_EQ(w.p.ca[0].hw_limited, 1);
    CHECK_EQ(w.p.ca[0].not_taken, 0); /* a separate counter: not "refused" */
    CHECK_EQ(w.p.ca[0].dead, 0);
    CHECK_EQ(w.p.ca[0].resync, 0);
    CHECK_EQ(w.p.ca[0].cur, 13);
    CHECK_EQ(w.applied_last[0], 13); /* delivered = CUR, not the accepted 14 */
    CHECK_EQ(w.p.ca[0].limited, 1);
    while (cpuperf_event_pop(&w.p, &e)) {
        saw_hw |= e.kind == CPEV_HW_LIMITED;
        saw_nt |= e.kind == CPEV_NOT_TAKEN || e.kind == CPEV_STUCK;
        if (e.kind == CPEV_HW_LIMITED) {
            CHECK_EQ(e.a, 14);
            CHECK_EQ(e.b, 13);
        }
    }
    CHECK(saw_hw);
    CHECK(!saw_nt);
    {
        u32 stores = w.sim.stores;

        steps(&w, 40000); /* no permanent cap and no store flood: the cap expires, the accepted target covers the want */
        CHECK_EQ(w.sim.stores, stores);
        CHECK_EQ(w.p.ca[0].cap, CPUPERF_IDX_UNKNOWN);
        CHECK_EQ(w.p.ca[0].noop, 0);
        CHECK_EQ(w.p.ca[0].dead, 0);
        CHECK_EQ(w.p.ca[0].hw_limited, 1);
    }
    /* the SoC lifts its limit: CUR reaches TGT on its own and Windows is told */
    w.sim.hw_limit_on = false;
    steps(&w, 10);
    CHECK_EQ(w.applied_last[0], 14);
    CHECK_EQ(w.p.ca[0].limited, 0);
    CHECK_EQ(w.p.ca[0].cur, 14);
}

/* ---- the hw-limited back-off follows the running-vCPU count (cpuperf-r2, item 3 of the cpu-perf review) ---- */

/* P hw-limited at idx 13 with all 6 P cores running (an all-core load); Windows then lowers its request, the SoC limit lifts and Windows asks again for P 18: the cap holds P
 * at 13 while the count is unchanged, and the moment the count drops (the all-core phase is over, one thread left) the cap is lifted and P reaches 18 - seconds before the timer. */
TEST(cppc_hw_limited_cap_is_lifted_when_the_running_count_drops)
{
    struct world w;

    w_init(&w);
    w.act_on = true;
    w.act[0] = w.act[1] = w.act[2] = 6;
    w.sim.hw_limit_on = true;
    w.sim.hw_limit_cl = 2;
    w.sim.hw_limit = 13;
    ask(&w, 2, 4512);
    steps(&w, 600);
    CHECK_EQ(w.p.ca[2].hw_limited, 1);
    CHECK_EQ(w.p.ca[2].cap, 13);
    CHECK_EQ(w.p.ca[2].cap_hwlim, 1);
    CHECK_EQ(w.p.ca[2].cap_act, 6);
    CHECK_EQ(w.p.ca[2].cap_tot, 18);
    ask(&w, 2, 1308); /* the all-core phase is over: Windows asks for the lowest */
    steps(&w, 400);
    CHECK_EQ(at(&w, 2), 0);
    w.sim.hw_limit_on = false; /* the SoC limit is gone with the load */
    ask(&w, 2, 4512);          /* a single-thread burst on a P core: the count is still 6, the cap still holds */
    steps(&w, 5000);
    CHECK_EQ(at(&w, 2), 13);
    CHECK_EQ(w.p.ca[2].cap, 13);
    CHECK_EQ(w.p.ca[2].act_retries, 0);
    w.act[0] = w.act[1] = 0; /* the other cores went to sleep; the P cluster is down to one running vCPU */
    w.act[2] = 1;
    steps(&w, 2000);
    CHECK_EQ(w.p.ca[2].act_retries, 1);
    CHECK_EQ(w.p.ca[2].cap, CPUPERF_IDX_UNKNOWN);
    CHECK_EQ(at(&w, 2), 18); /* about 8 s after the limit, not 30 s */
    {
        struct cpuperf_event e;
        u32 n = 0;

        while (cpuperf_event_pop(&w.p, &e)) {
            if (e.kind != CPEV_HWLIM_RETRY)
                continue;
            n++;
            CHECK_EQ(e.cl, 2);
            CHECK_EQ(e.a, 6);                /* the cluster's count when the cap was set */
            CHECK_EQ(e.b, 1);                /* and now */
            CHECK_EQ(e.status, (18u << 8) | 1u); /* all clusters */
        }
        CHECK_EQ(n, 1);
    }
}

/* a rising count lifts nothing; the timer is only the fallback (30 s), and a cap does not live longer than that */
TEST(cppc_hw_limited_cap_ignores_a_rising_count_and_ends_by_the_fallback_timer)
{
    struct world w;

    w_init(&w);
    w.act_on = true;
    w.act[0] = w.act[1] = 2;
    w.act[2] = 3;
    w.sim.hw_limit_on = true;
    w.sim.hw_limit_cl = 2;
    w.sim.hw_limit = 13;
    ask(&w, 2, 4512);
    steps(&w, 600);
    CHECK_EQ(w.p.ca[2].cap, 13);
    w.act[2] = 6; /* more cores woke up */
    steps(&w, 20000);
    CHECK_EQ(w.p.ca[2].cap, 13);
    CHECK_EQ(w.p.ca[2].act_retries, 0);
    steps(&w, 11000);
    CHECK_EQ(w.p.ca[2].cap, CPUPERF_IDX_UNKNOWN); /* 30 s after it was set */
    CHECK_EQ(w.p.ca[2].act_retries, 0);
}

/* the cap is not lifted sooner than CPUPERF_HWLIM_RETRY_MIN_MS after it was set, even when the count has already dropped */
TEST(cppc_hw_limited_cap_waits_the_minimum_time_before_a_drop_lifts_it)
{
    struct world w;
    u64 set_ms;

    w_init(&w);
    w.act_on = true;
    w.act[0] = w.act[1] = w.act[2] = 6;
    w.sim.hw_limit_on = true;
    w.sim.hw_limit_cl = 2;
    w.sim.hw_limit = 13;
    ask(&w, 2, 4512);
    for (u32 i = 0; i < 2000 && w.p.ca[2].cap == CPUPERF_IDX_UNKNOWN; i++)
        steps(&w, 1);
    CHECK_EQ(w.p.ca[2].cap, 13);
    set_ms = w.p.ca[2].cap_set_ms;
    w.act[2] = 1;
    while (w.p.now_ms < set_ms + CPUPERF_HWLIM_RETRY_MIN_MS - 1) {
        steps(&w, 1);
        CHECK_EQ(w.p.ca[2].cap, 13);
    }
    steps(&w, 3);
    CHECK_EQ(w.p.ca[2].act_retries, 1);
}

/* a retry that the SoC limits again sets a new cap with the lower count: another retry needs another drop, so a limited cluster is not hammered. (While the accepted
 * target still covers the request the hardware lifts the limit by itself and a lifted cap needs no store; the store of a retry is the one after Windows lowered its request.) */
TEST(cppc_hw_limited_again_after_a_retry_needs_a_further_drop)
{
    struct world w;
    u32 stores;

    w_init(&w);
    w.act_on = true;
    w.act[0] = w.act[1] = 0;
    w.act[2] = 6;
    w.sim.hw_limit_on = true; /* the limit stays on: it is not a load limit */
    w.sim.hw_limit_cl = 2;
    w.sim.hw_limit = 13;
    ask(&w, 2, 4512);
    steps(&w, 800);
    CHECK_EQ(w.p.ca[2].hw_limited, 1);
    ask(&w, 2, 1308); /* Windows lowers the request ... */
    steps(&w, 400);
    CHECK_EQ(at(&w, 2), 0);
    ask(&w, 2, 4512); /* ... and asks again: the cap keeps P at 13 while the count is unchanged */
    steps(&w, 2000);
    CHECK_EQ(at(&w, 2), 13);
    CHECK_EQ(w.p.ca[2].hw_limited, 1);
    w.act[2] = 4;
    steps(&w, 1500);
    CHECK_EQ(w.p.ca[2].act_retries, 1);
    CHECK_EQ(w.p.ca[2].hw_limited, 2); /* the retry stored 18, accepted, limited at 13 again */
    CHECK_EQ(w.p.ca[2].cap, 13);
    CHECK_EQ(w.p.ca[2].cap_act, 4); /* the new cap carries the new count */
    stores = w.sim.stores;
    steps(&w, 20000); /* no further drop: no further retry, no store flood */
    CHECK_EQ(w.p.ca[2].act_retries, 1);
    CHECK_EQ(w.sim.stores, stores);
    w.act[2] = 3;
    steps(&w, 1500);
    CHECK_EQ(w.p.ca[2].act_retries, 2);
}

/* a drop of the TOTAL count lifts the cap as well (the SoC's limit is shared: the other clusters going quiet frees headroom for this one) */
TEST(cppc_hw_limited_cap_is_lifted_by_a_drop_of_the_total_count)
{
    struct world w;

    w_init(&w);
    w.act_on = true;
    w.act[0] = w.act[1] = 6;
    w.act[2] = 4;
    w.sim.hw_limit_on = true;
    w.sim.hw_limit_cl = 2;
    w.sim.hw_limit = 13;
    ask(&w, 2, 4512);
    steps(&w, 800);
    CHECK_EQ(w.p.ca[2].cap, 13);
    CHECK_EQ(w.p.ca[2].cap_tot, 16);
    w.act[0] = w.act[1] = 0; /* the M clusters went to sleep; the P cluster still has its four */
    steps(&w, 100);
    CHECK_EQ(w.p.ca[2].act_retries, 1);
}

/* no count from the source: the cap ends by the fallback timer only, as a clock-only policy; a not-taken cap is unchanged (2 s doubling) */
TEST(cppc_hw_limited_cap_without_a_count_ends_by_the_fallback_timer_only)
{
    struct world w;

    w_init(&w);
    w.sim.hw_limit_on = true;
    w.sim.hw_limit_cl = 2;
    w.sim.hw_limit = 13;
    ask(&w, 2, 4512);
    steps(&w, 600);
    CHECK_EQ(w.p.ca[2].cap, 13);
    CHECK_EQ(w.p.ca[2].cap_act, 0xff);
    steps(&w, 20000);
    CHECK_EQ(w.p.ca[2].cap, 13);
    steps(&w, 11000);
    CHECK_EQ(w.p.ca[2].cap, CPUPERF_IDX_UNKNOWN);
    CHECK_EQ(w.p.ca[2].act_retries, 0);
}

TEST(cppc_hw_limited_cluster_still_lowers_for_the_guard)
{
    struct world w;

    w_init(&w);
    w.sim.hw_limit_on = true;
    w.sim.hw_limit = 13;
    ask(&w, 0, 4380);
    steps(&w, 300);
    CHECK_EQ(w.p.ca[0].cur, 13);
    w.g.mode = GUARD_EMERG; /* TGT != CUR, not busy: the planner must still lower it */
    w.g.cap[0] = w.g.cap[1] = w.g.cap[2] = 0;
    steps(&w, 300);
    CHECK_EQ(at(&w, 0), 0);
    CHECK_EQ(w.p.ca[0].dead, 0);
    CHECK_EQ(w.p.ca[0].limited, 0);
}

TEST(cppc_stuck_cluster_after_a_refusal_is_only_dropped)
{
    struct world w;
    struct cpuperf_event e;
    bool saw_stuck = false;

    w_init(&w);
    w.sim.hidden_cap_on = true;
    w.sim.hidden_cap = 8;
    w.sim.stuck_on_refusal = true; /* the cluster stops following PSC after the refusal */
    ask(&w, 0, 4380);
    steps(&w, 4000);
    while (cpuperf_event_pop(&w.p, &e))
        saw_stuck |= e.kind == CPEV_STUCK || e.kind == CPEV_NOT_TAKEN;
    CHECK(saw_stuck);
    CHECK(w.sim.stores < 40); /* backoff: no flood of stores into a cluster that does not follow */
    CHECK(w.p.ca[0].not_taken >= 1);
    CHECK_EQ(w.p.ca[0].dead, 0); /* raises that fail, however often, never make the cluster dead */
    /* a guard drop on a stuck cluster is still tried (and still not taken, the cluster is stuck: it is only the attempt that matters) */
    w.g.mode = GUARD_EMERG;
    w.g.cap[0] = w.g.cap[1] = w.g.cap[2] = 0;
    {
        u32 before = w.sim.stores;

        steps(&w, 6000);
        CHECK(w.sim.stores > before);
        CHECK_EQ(w.p.ca[0].dead, 1); /* lowerings the hardware drops three times in a row: now it is dead, only ever dropped to 0 */
    }
}

TEST(cppc_deadman_mask_and_raise_flags)
{
    struct world w;

    w_init(&w);
    ask(&w, 1, 2652); /* idx 4 on c1 */
    steps(&w, 40);
    CHECK_EQ(at(&w, 1), 4);
    CHECK(cpuperf_deadman_mask(&w.p) & 2u); /* a raise above the boot idx joins the dead-man mask */
    CHECK(cpuperf_raised_mask(&w.p) & 2u);
    /* the latched dead-man wins over the request: want 0 */
    CHECK(cpuperf_deadman(&w.p, 100000, 0));
    steps(&w, 40);
    CHECK_EQ(at(&w, 1), 0);
    steps(&w, 200);
    CHECK_EQ(at(&w, 1), 0); /* and stays: the latch holds for the rest of the boot */
}

TEST(cppc_without_a_source_the_old_applier_runs)
{
    struct world w;

    w_init(&w);
    w.p.cppc = NULL;
    ask(&w, 2, 4512);
    steps(&w, 30);
    CHECK_EQ(w.sim.stores, 0); /* the old applier holds cur_idx; the guest's request means nothing without the source */
}

/* The P cluster is cpu12..17: the request is the max over all six, and cpu16/17 alone are enough (the model used to stop at 16 CPUs). */
TEST(policy_p_cluster_takes_cpu16_17_requests)
{
    struct world w;

    w_init(&w);
    CHECK_EQ(w.m.ncpu, 18);
    CHECK_EQ(w.m.cpu[16].cluster, 2);
    CHECK_EQ(w.m.cpu[17].cluster, 2);
    /* nothing enabled: no target, no store */
    CHECK_EQ(cppc_cluster_target(&w.m, 2, 18), CPPC_NO_TARGET);
    /* only cpu17 enabled and asking for Highest (4512 MHz = idx 18) */
    CHECK_EQ(cppc_reg_write(&w.m, 17 * CPPC_CPU_STRIDE + CPPC_ENABLE, 4, 1), CPPC_OK);
    CHECK_EQ(cppc_reg_write(&w.m, 17 * CPPC_CPU_STRIDE + CPPC_DESIRED, 4, 4512), CPPC_OK);
    CHECK_EQ(cppc_cluster_target(&w.m, 2, 18), 18);
    CHECK_EQ(cppc_cluster_target(&w.m, 0, 14), CPPC_NO_TARGET);
    CHECK_EQ(cppc_cluster_target(&w.m, 1, 14), CPPC_NO_TARGET);
    steps(&w, 80);
    CHECK_EQ(w.p.ca[2].req, 18);
    CHECK_EQ(at(&w, 2), 18);
    CHECK_EQ(w.sim.refused, 0);
    /* cpu16 enabled with a low request does not lower it: the max wins; with cpu17 off it follows cpu16 down to idx 1 (1620 MHz) */
    CHECK_EQ(cppc_reg_write(&w.m, 16 * CPPC_CPU_STRIDE + CPPC_ENABLE, 4, 1), CPPC_OK);
    CHECK_EQ(cppc_reg_write(&w.m, 16 * CPPC_CPU_STRIDE + CPPC_DESIRED, 4, 1620), CPPC_OK);
    steps(&w, 30);
    CHECK_EQ(w.p.ca[2].req, 18);
    CHECK_EQ(cppc_reg_write(&w.m, 17 * CPPC_CPU_STRIDE + CPPC_ENABLE, 4, 0), CPPC_OK);
    steps(&w, 60);
    CHECK_EQ(w.p.ca[2].req, 1);
    CHECK_EQ(at(&w, 2), 1);
}
