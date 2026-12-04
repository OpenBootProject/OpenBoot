// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* cpuperf_raise.c, the pure parts: the refusal rules and their order, idx -> MHz, the PSC word's index, the bias range, and the guard's bias
 * application and cap refresh; tsens_site_proven (the nine sites of the hardware runs). The command over the real policy and guard is in
 * test_cpusvc.c (raise_*). No hardware. */
#include "dbg_test.h"
#include "cpuperf_guard.h"
#include "cpuperf_raise.h"
#include "tsens_gts.h"
#include "soc/t6050/tsens_t6050.h"
#include <string.h>

/* the state of an armed, healthy guard on fresh G-TS data, cluster 1 at idx 0 */
static void ok_state(struct cpuperf_raise_state *st)
{
    memset(st, 0, sizeof *st);
    st->write_build = st->svc_owner = st->owned = st->convention_ok = st->p_raise_allowed = st->have_gts = true;
    st->adt_table = 1;
    st->mode = GUARD_NORMAL;
    st->t_eff_mc = 58000;
    st->gts_fresh_mask = 7;
}

#define PSC_IDLE(idx) ((u64)(idx) + 2u)

TEST(raise_check_idx_to_mhz_and_word_index)
{
    const struct cpuperf_cluster_desc *m = &cpuperf_t6050[1], *p = &cpuperf_t6050[2];

    CHECK_EQ(cpuperf_idx_mhz(m, 0), 1344);
    CHECK_EQ(cpuperf_idx_mhz(m, 1), 1644);
    CHECK_EQ(cpuperf_idx_mhz(m, 4), 2652);
    CHECK_EQ(cpuperf_idx_mhz(m, 8), 3696);
    CHECK_EQ(cpuperf_idx_mhz(m, 14), 4380);
    CHECK_EQ(cpuperf_idx_mhz(m, 15), 0);   /* above the table top */
    CHECK_EQ(cpuperf_idx_mhz(p, 19), 4608);
    CHECK_EQ(cpuperf_idx_mhz(p, 20), 0);
    CHECK_EQ(cpuperf_idx_mhz(NULL, 0), 0);
    CHECK_EQ(cpuperf_psc_idx(m, 0x400102), 0);
    CHECK_EQ(cpuperf_psc_idx(m, 0x400106), 4);
    CHECK_EQ(cpuperf_psc_idx(m, 0x2000010), 14);          /* low 5 bits 16 = idx 14, a SET bit above them */
    CHECK_EQ(cpuperf_psc_idx(m, 0x400101), CPUPERF_IDX_UNKNOWN); /* below 2 */
    CHECK_EQ(cpuperf_psc_idx(m, 0x400111), CPUPERF_IDX_UNKNOWN); /* 17 = idx 15 = nstates */
    CHECK_EQ(cpuperf_psc_idx(NULL, 6), CPUPERF_IDX_UNKNOWN);
}

TEST(raise_check_ok_and_plan)
{
    struct cpuperf_raise_state st;
    struct cpuperf_raise_plan pl;

    ok_state(&st);
    CHECK_EQ(cpuperf_raise_check(&cpuperf_t6050[1], 1, 3, 1, PSC_IDLE(0), &st, &pl), CRW_OK);
    CHECK(pl.raising);
    CHECK(!pl.noop);
    CHECK_EQ(pl.cur_idx, 0);
    CHECK_EQ(pl.new_ceil, 4);          /* below the default ceiling: unchanged */
    CHECK_EQ(cpuperf_raise_check(&cpuperf_t6050[1], 1, 3, 8, PSC_IDLE(0), &st, &pl), CRW_OK);
    CHECK_EQ(pl.new_ceil, 8);
    CHECK_EQ(cpuperf_raise_check(&cpuperf_t6050[1], 1, 3, 14, PSC_IDLE(0), &st, &pl), CRW_OK);
    CHECK_EQ(pl.new_ceil, 14);         /* the table top */
    CHECK_EQ(cpuperf_raise_check(&cpuperf_t6050[1], 1, 3, 15, PSC_IDLE(0), &st, &pl), CRW_BAD_IDX);
    CHECK_EQ(cpuperf_raise_check(&cpuperf_t6050[2], 2, 3, 19, PSC_IDLE(0), &st, &pl), CRW_OK);
    CHECK_EQ(pl.new_ceil, 19);
    CHECK_EQ(cpuperf_raise_check(&cpuperf_t6050[2], 2, 3, 20, PSC_IDLE(0), &st, &pl), CRW_BAD_IDX);
    CHECK_EQ(cpuperf_raise_check(&cpuperf_t6050[1], 1, 3, 0, PSC_IDLE(0), &st, &pl), CRW_OK);
    CHECK(pl.noop);
    CHECK(!pl.raising);
    CHECK_EQ(cpuperf_raise_check(&cpuperf_t6050[1], 3, 3, 1, PSC_IDLE(0), &st, &pl), CRW_BAD_CLUSTER);
    CHECK_EQ(cpuperf_raise_check(NULL, 1, 3, 1, PSC_IDLE(0), &st, &pl), CRW_BAD_CLUSTER);
    CHECK_EQ(cpuperf_raise_check(&cpuperf_t6050[1], 1, 3, 1, PSC_IDLE(0), NULL, &pl), CRW_BAD_CLUSTER);
    CHECK_EQ(cpuperf_raise_check(&cpuperf_t6050[1], 1, 3, 0xffffffffu, PSC_IDLE(0), &st, &pl), CRW_BAD_IDX);
}

TEST(raise_check_rule_order)
{
    struct cpuperf_raise_state st;
    struct cpuperf_raise_plan pl;
    const struct cpuperf_cluster_desc *d = &cpuperf_t6050[1];

    /* everything wrong at once: the refusals come in the documented order */
    ok_state(&st);
    st.write_build = false;
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 20, PSC_IDLE(0), &st, &pl), CRW_BAD_IDX); /* before the build */
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0) | PSC_BUSY, &st, &pl), CRW_NO_WRITE_BUILD);
    st.write_build = true;
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0) | PSC_BUSY, &st, &pl), CRW_PSC_BUSY);
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0) | PSC_APSC_PND, &st, &pl), CRW_PSC_BUSY);
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, 0x1f, &st, &pl), CRW_PSC_CONVENTION);
    st.cluster_pending = true;
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0), &st, &pl), CRW_PENDING);
    st.cluster_pending = false;
    st.svc_owner = false;
    st.mode = GUARD_EMERG;
    st.gts_fresh_mask = 0;
    st.latched = true;
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0), &st, &pl), CRW_NOT_ARMED);
    st.svc_owner = true;
    st.owned = false;
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0), &st, &pl), CRW_NOT_ARMED);
    st.owned = true;
    st.mode = GUARD_DISARMED;
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0), &st, &pl), CRW_NOT_ARMED);
    st.mode = GUARD_EMERG;
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0), &st, &pl), CRW_NOT_NORMAL);
    st.mode = GUARD_CTRL;
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0), &st, &pl), CRW_NOT_NORMAL);
    st.mode = GUARD_NORMAL;
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0), &st, &pl), CRW_NO_FRESH);
    st.gts_fresh_mask = 7;
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0), &st, &pl), CRW_TRIP); /* latched */
    st.latched = false;
    st.bias_mc = -1;
    st.p_raise_allowed = false;
    st.convention_ok = false;
    st.adt_table = -1;
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0), &st, &pl), CRW_BIAS_NEG);
    st.bias_mc = 0;
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0), &st, &pl), CRW_CONVENTION); /* an M cluster is no P-rule case */
    CHECK_EQ(cpuperf_raise_check(&cpuperf_t6050[2], 2, 3, 1, PSC_IDLE(0), &st, &pl), CRW_P_CLUSTER);
    st.convention_ok = true;
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0), &st, &pl), CRW_ADT_TABLE);
    st.adt_table = 0; /* no ADT table to compare: noted, not refused */
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0), &st, &pl), CRW_OK);
}

TEST(raise_check_each_trip_state_and_fresh_data_rule)
{
    struct cpuperf_raise_state st;
    struct cpuperf_raise_plan pl;
    const struct cpuperf_cluster_desc *d = &cpuperf_t6050[1];

    ok_state(&st);
    st.gts_state = GTS_DEAD;
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0), &st, &pl), CRW_TRIP);
    ok_state(&st);
    st.gts_why = GTS_WHY_SERROR;
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0), &st, &pl), CRW_TRIP);
    ok_state(&st);
    st.deadman_latched = true;
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0), &st, &pl), CRW_TRIP);
    ok_state(&st);
    st.cluster_fault = true;
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0), &st, &pl), CRW_TRIP);
    ok_state(&st);
    st.have_gts = false; /* the SMC keys feed the guard: no G-TS data */
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0), &st, &pl), CRW_NO_FRESH);
    ok_state(&st);
    st.gts_fresh_mask = 3;
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0), &st, &pl), CRW_NO_FRESH);
    ok_state(&st);
    st.bad_mask = 4;
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0), &st, &pl), CRW_NO_FRESH);
    ok_state(&st);
    st.t_eff_mc = INT32_MAX;
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 1, PSC_IDLE(0), &st, &pl), CRW_NO_FRESH);
    /* a lowering request is never refused for these reasons */
    st.gts_state = GTS_DEAD;
    st.latched = true;
    st.mode = GUARD_EMERG;
    st.bias_mc = -5;
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 2, PSC_IDLE(8), &st, &pl), CRW_OK);
    CHECK(!pl.raising);
    CHECK_EQ(pl.new_ceil, 4);
    CHECK_EQ(cpuperf_raise_check(d, 1, 3, 0, PSC_IDLE(8), &st, &pl), CRW_OK);
}

TEST(raise_why_strings)
{
    CHECK_STR(cpuperf_raise_why_str(CRW_OK), "ok");
    CHECK_STR(cpuperf_raise_why_str(CRW_NOT_NORMAL), "not-normal");
    CHECK_STR(cpuperf_raise_why_str(CRW_NO_FRESH), "no-fresh-data");
    CHECK_STR(cpuperf_raise_why_str(CRW_TRIP), "trip-state");
    CHECK_STR(cpuperf_raise_why_str(CRW_STORE), "store-refused");
    CHECK_STR(cpuperf_raise_why_str((enum cpuperf_raise_why)99), "?");
}

TEST(bias_range_and_application)
{
    s32 v = 7;
    struct guard_sample in[3] = {{true, 58000, 10}, {false, 0, 11}, {true, 2147480000, 12}}, out[3];

    CHECK(cpuperf_bias_valid(0, &v));
    CHECK_EQ(v, 0);
    CHECK(cpuperf_bias_valid(100000, &v));
    CHECK_EQ(v, 100000);
    CHECK(cpuperf_bias_valid(-100000, &v));
    CHECK_EQ(v, -100000);
    CHECK(!cpuperf_bias_valid(100001, &v));
    CHECK(!cpuperf_bias_valid(-100001, &v));
    CHECK_EQ(v, -100000); /* untouched on refusal */
    CHECK(!cpuperf_bias_valid((s64)1 << 40, NULL));

    guard_bias_samples(in, 3, 35000, out);
    CHECK_EQ(out[0].mc, 93000);
    CHECK(out[0].present);
    CHECK_EQ(out[0].t_ms, 10);
    CHECK(!out[1].present); /* a missing sample stays missing, with no value invented */
    CHECK_EQ(out[1].mc, 0);
    CHECK_EQ(out[2].mc, INT32_MAX - 1); /* saturates below the bad mark */
    guard_bias_samples(in, 3, -35000, out);
    CHECK_EQ(out[0].mc, 23000);
    guard_bias_samples(in, 3, 0, out);
    CHECK_MEM(in, out, sizeof in);
    in[0].mc = INT32_MIN + 5;
    guard_bias_samples(in, 1, -100000, out);
    CHECK_EQ(out[0].mc, INT32_MIN + 1);
    memset(out, 0x5a, sizeof out);
    guard_bias_samples(in, GUARD_MAX_SENSORS + 1, 1, out); /* too many: nothing written */
    CHECK_EQ(((u8 *)out)[0], 0x5a);
    guard_bias_samples(NULL, 1, 1, out);
}

TEST(bias_through_the_guard_reaches_passive_and_hard)
{
    struct guard_cfg c;
    struct guard_state g;
    struct guard_sample in[1], b[1];

    guard_cfg_default(&c, 3);
    guard_init(&g, &c);
    for (u32 i = 0; i < 3; i++) {
        in[0] = (struct guard_sample){true, 58000, i};
        guard_step(&g, &c, in, 1, i, true);
    }
    CHECK_EQ(g.mode, GUARD_NORMAL);
    in[0] = (struct guard_sample){true, 58000, 1000};
    guard_bias_samples(in, 1, 48000, b); /* 58 + 48 = 106 C */
    guard_step(&g, &c, b, 1, 1000, true);
    CHECK_EQ(g.mode, GUARD_CTRL); /* >= 106 C: the controller engages */
    CHECK_EQ(g.cap[0], 4);           /* the entry round only initializes: the ceiling, no step */
    in[0].t_ms = 2000;
    guard_bias_samples(in, 1, 52000, b); /* 58 + 52 = 110 C */
    guard_step(&g, &c, b, 1, 2000, true);
    CHECK_EQ(g.mode, GUARD_EMERG);    /* >= 110 C */
    CHECK_EQ(g.cap[0], 3);            /* already controller: the fast stepping starts at once */
    in[0].t_ms = 3000;
    guard_bias_samples(in, 1, 52000, b);
    guard_step(&g, &c, b, 1, 3000, true);
    CHECK_EQ(g.cap[0], 2);            /* one idx per round, however fast */
}

TEST(guard_apply_caps_follows_the_cfg)
{
    struct guard_cfg c;
    struct guard_state g;
    struct guard_sample in[1];

    guard_cfg_default(&c, 3);
    guard_init(&g, &c);
    for (u32 i = 0; i < 3; i++) {
        in[0] = (struct guard_sample){true, 50000, i};
        guard_step(&g, &c, in, 1, i, true);
    }
    CHECK_EQ(g.mode, GUARD_NORMAL);
    CHECK_EQ(g.cap[1], 4);
    c.cl[1].ceil_idx = 8;
    guard_apply_caps(&g, &c);
    CHECK_EQ(g.cap[1], 8);
    CHECK_EQ(g.cap[0], 4);
    g.mode = GUARD_CTRL;
    g.pcap[1] = 3;
    guard_apply_caps(&g, &c);
    CHECK_EQ(g.cap[1], 3);              /* the walked CTRL cap stands */
    g.pcap[1] = 12;
    guard_apply_caps(&g, &c);
    CHECK_EQ(g.cap[1], 8);              /* clamped to the cfg's ceiling */
    g.mode = GUARD_EMERG;
    g.pcap[1] = 5;                      /* EMERG walks the same pcap (no immediate 0) */
    guard_apply_caps(&g, &c);
    CHECK_EQ(g.cap[1], 5);
    c.cl[1].ceil_idx = 1;               /* floor 2 > ceil 1: invalid cfg: no change */
    g.mode = GUARD_NORMAL;
    guard_apply_caps(&g, &c);
    CHECK_EQ(g.cap[1], 5);
    guard_apply_caps(NULL, &c);
    guard_apply_caps(&g, NULL);
}

TEST(tsens_proven_sites_are_exactly_the_nine_of_the_hardware_runs)
{
    u32 n = 0;
    /* the nine of dbg_hwprobe.c hwprobe_tsens_rows (ADT ids 7, 30, 50, 19, 24, 39, 41, 59, 61) */
    static const u8 ids[9] = {7, 30, 50, 19, 24, 39, 41, 59, 61};

    for (u32 i = 0; i < TSENS_NSITES; i++) {
        const struct tsens_site *t = &tsens_sites[i];
        bool want = false;

        for (u32 k = 0; k < 9; k++)
            want |= t->adt_id == ids[k];
        CHECK_EQ(tsens_site_proven(t->cluster, t->sub, t->idx), want);
        n += want;
    }
    CHECK_EQ(n, 9);
    CHECK(!tsens_site_proven(3, 0, 0));
    CHECK(!tsens_site_proven(0, 3, 0));
    CHECK(!tsens_site_proven(0, 0, 12));
}

/* the reader's default reads only those nine sites; all_sites reads 63 */
static u32 g_reads[TSENS_NSITES + 8];
static u32 g_nreads;
static int count_rd(void *ctx, u64 pa, u32 *val)
{
    (void)ctx;
    (void)pa;
    g_nreads++;
    *val = 0x87000a00u;
    return 0;
}

TEST(gts_default_reads_only_the_nine_proven_sites)
{
    static struct tsens_gts g;
    struct guard_sample out[GTS_NCLUSTER];
    const struct tsens_gts_io io = {count_rd, NULL};
    bool done = false;

    (void)g_reads;
    tsens_gts_init(&g);
    CHECK(!g.all_sites);
    g_nreads = 0;
    for (u32 k = 0; k < 20 && !done; k++)
        done = tsens_gts_step(&g, &io, 0, GTS_SITES_PER_STEP, out);
    CHECK(done);
    CHECK_EQ(g_nreads, 9);
    tsens_gts_init(&g);
    g.all_sites = true;
    g_nreads = 0;
    done = false;
    for (u32 k = 0; k < 20 && !done; k++)
        done = tsens_gts_step(&g, &io, 0, GTS_SITES_PER_STEP, out);
    CHECK(done);
    CHECK_EQ(g_nreads, TSENS_NSITES);
}

TEST(apsc_check_rules)
{
    struct cpuperf_raise_state st;
    const struct cpuperf_cluster_desc *d = &cpuperf_t6050[1];
    const u64 on = 0x400102, off = 0xc00102;

    ok_state(&st);
    CHECK_EQ(cpuperf_apsc_check(d, 1, 3, true, on, &st), CRW_OK);
    CHECK_EQ(cpuperf_apsc_check(d, 1, 3, true, off, &st), CRW_APSC_SAME);
    CHECK_EQ(cpuperf_apsc_check(d, 1, 3, false, off, &st), CRW_OK);
    CHECK_EQ(cpuperf_apsc_check(d, 1, 3, false, on, &st), CRW_APSC_SAME);
    CHECK_EQ(cpuperf_apsc_check(d, 3, 3, true, on, &st), CRW_BAD_CLUSTER);
    CHECK_EQ(cpuperf_apsc_check(d, 1, 3, true, on | PSC_BUSY, &st), CRW_PSC_BUSY);
    CHECK_EQ(cpuperf_apsc_check(d, 1, 3, false, off | PSC_APSC_PND, &st), CRW_PSC_BUSY);
    CHECK_EQ(cpuperf_apsc_check(d, 1, 3, true, 0x400100, &st), CRW_PSC_CONVENTION);
    st.cluster_pending = true;
    CHECK_EQ(cpuperf_apsc_check(d, 1, 3, true, on, &st), CRW_PENDING);
    st.cluster_pending = false;
    st.mode = GUARD_CTRL;
    CHECK_EQ(cpuperf_apsc_check(d, 1, 3, true, on, &st), CRW_NOT_NORMAL);
    CHECK_EQ(cpuperf_apsc_check(d, 1, 3, false, off, &st), CRW_OK); /* ON never needs the guard */
    st.mode = GUARD_NORMAL;
    st.bias_mc = -1;
    CHECK_EQ(cpuperf_apsc_check(d, 1, 3, true, on, &st), CRW_BIAS_NEG);
    st.bias_mc = 0;
    st.write_build = false;
    CHECK_EQ(cpuperf_apsc_check(d, 1, 3, false, off, &st), CRW_NO_WRITE_BUILD);
    st.write_build = true;
    st.p_raise_allowed = false;
    CHECK_EQ(cpuperf_apsc_check(&cpuperf_t6050[2], 2, 3, true, on, &st), CRW_P_CLUSTER);
    CHECK_STR(cpuperf_raise_why_str(CRW_APSC_SAME), "apsc-unchanged");
}
