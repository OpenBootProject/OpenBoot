// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* cpuperf_gts_host.c: the G-TS temperature sweep as one core-agnostic EL2 periodic-tick function (F3 of the integrated-object plan). The hardware glue
 * (the 32-bit load, the enable word, the first-sweep line) is replaced here by recorders; no hardware. The word of a site is valid with a value that moves
 * every round (G3b: a cluster whose words never change is never fresh). */
#include "dbg_test.h"
#include "cpuperf_gts_host.h"
#include "cpuperf_guard.h"
#include "tsens_gts.h"
#include "soc/t6050/tsens_t6050.h"
#include <string.h>

#define MAXLOG 4096
#define STEPS_PER_ROUND 9u /* 63 sites at 8 per step; a skipped site costs budget too */

static u64 LOG[MAXLOG];
static u32 NLOG, STARTED, ROUND_NO, ROUNDS_SEEN;
static bool ENABLED, REENTER;
static u64 CLOCK;

int cpuperf_gts_hw_rd32(u64 pa, u32 *val)
{
    if (NLOG < MAXLOG)
        LOG[NLOG++] = pa;
    *val = 0x80000000u | (2560u + ROUND_NO);
    if (REENTER) {
        REENTER = false;
        cpuperf_gts_host_step(CLOCK); /* a tick on another core while this one is inside the sweep */
    }
    return 0;
}

bool cpuperf_gts_hw_enabled(void)
{
    return ENABLED;
}

void cpuperf_gts_hw_started(void)
{
    STARTED++;
}

void cpuperf_gts_hw_round(void)
{
    ROUNDS_SEEN++;
}

static void setup(bool enabled)
{
    cpuperf_gts_host_reset();
    NLOG = STARTED = ROUND_NO = ROUNDS_SEEN = 0;
    ENABLED = enabled;
    REENTER = false;
}

/* one sweep round at r seconds: the steps the service core's polls make while it runs */
static void round_at(u32 r)
{
    ROUND_NO = r;
    for (u32 k = 0; k < STEPS_PER_ROUND; k++) {
        CLOCK = 1000u * r + k;
        cpuperf_gts_host_step(CLOCK);
    }
}

static bool site_of(u64 pa, u32 *i)
{
    for (u32 s = 0; s < TSENS_NSITES; s++) {
        u64 p;

        if (tsens_sample_pa(tsens_sites[s].cluster, tsens_sites[s].sub, tsens_sites[s].idx, &p) && p == pa) {
            *i = s;
            return true;
        }
    }
    return false;
}

TEST(svc_gts_reads_only_proven_sites)
{
    u64 seen[16];
    u32 nseen = 0;

    setup(true);
    for (u32 r = 0; r < 20; r++)
        round_at(r);
    CHECK_EQ(NLOG, 20u * 9u);
    for (u32 n = 0; n < NLOG; n++) {
        const struct tsens_site *t;
        u32 s;
        bool dup = false;

        CHECK(site_of(LOG[n], &s));
        t = &tsens_sites[s];
        CHECK(tsens_site_proven(t->cluster, t->sub, t->idx));
        for (u32 k = 0; k < nseen; k++)
            dup |= seen[k] == LOG[n];
        if (!dup && nseen < 16)
            seen[nseen++] = LOG[n];
    }
    CHECK_EQ(nseen, 9u);
}

TEST(svc_gts_publishes_rounds)
{
    struct guard_sample out[GTS_NCLUSTER];
    struct tsens_gts_info inf;
    u32 cursor = 0;

    setup(true);
    for (u32 r = 0; r < 5; r++) {
        CHECK(!tsens_gts_consume_info(&g_gts_pub, &cursor, out, &inf) || r > 0);
        round_at(r);
        CHECK(tsens_gts_consume_info(&g_gts_pub, &cursor, out, &inf));
        CHECK_EQ(inf.round, r + 1);
        CHECK_EQ(inf.state, GTS_IDLE);
        CHECK(!tsens_gts_consume_info(&g_gts_pub, &cursor, out, &inf)); /* one publish per completed round */
        /* the first round has nothing to compare with; from the second on all three clusters moved and are fresh */
        CHECK_EQ(inf.fresh_mask, r == 0 ? 0u : 7u);
        for (u32 c = 0; c < GTS_NCLUSTER; c++)
            CHECK_EQ(out[c].present, r == 0 ? 0u : 1u);
    }
    CHECK_EQ(STARTED, 1u); /* the first-sweep line is named once, not per round */
    CHECK_EQ(ROUNDS_SEEN, 5u); /* the host marker is written once per published round, by whichever core ran it */
}

TEST(svc_gts_disabled_reads_nothing)
{
    struct guard_sample out[GTS_NCLUSTER];
    u32 cursor = 0;

    setup(false);
    for (u32 r = 0; r < 3; r++)
        round_at(r);
    CHECK_EQ(NLOG, 0u);
    CHECK_EQ(STARTED, 0u);
    CHECK(!tsens_gts_consume_info(&g_gts_pub, &cursor, out, NULL));
}

TEST(svc_gts_off_stops_the_reads)
{
    setup(true);
    round_at(0);
    CHECK_EQ(NLOG, 9u);
    ENABLED = false;
    round_at(1);
    CHECK_EQ(NLOG, 9u);
    ENABLED = true;
    round_at(2);
    CHECK_EQ(NLOG, 18u);
}

TEST(svc_gts_unproven_pa_is_not_loadable)
{
    u32 ok = 0;

    for (u32 s = 0; s < TSENS_NSITES; s++) {
        const struct tsens_site *t = &tsens_sites[s];
        u64 pa;

        CHECK(tsens_sample_pa(t->cluster, t->sub, t->idx, &pa));
        CHECK_EQ(cpuperf_gts_pa_ok(pa), tsens_site_proven(t->cluster, t->sub, t->idx));
        ok += cpuperf_gts_pa_ok(pa);
    }
    CHECK_EQ(ok, 9u);
    CHECK(!cpuperf_gts_pa_ok(0));
    CHECK(!cpuperf_gts_pa_ok(0x210ee4001ull)); /* not the word of a site */
    CHECK(!cpuperf_gts_pa_ok(0x210ee4004ull));
}

TEST(svc_gts_concurrent_tick_is_locked_out)
{
    setup(true);
    REENTER = true; /* the first load of the sweep is interrupted by a second caller */
    round_at(0);
    CHECK_EQ(NLOG, 9u); /* the inner call took no load: one sweep at a time whichever cores tick */
}
