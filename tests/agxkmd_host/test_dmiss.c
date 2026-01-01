// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DISPLAY.md 17 (119): the DisplayMode 2 miss counters (core/agx_dmiss.c) and the vsync phase they judge */
#include <stdio.h>
#include <string.h>
#include "agx_test.h"
#include "agx_dmiss.h"

#define QPF 24000000ull /* the ARM64 counter */

/* a run of n ticks at hz; present[k] = presents in period k; the count from the real tick grid */
static void run_ticks(struct agx_dmiss *m, const unsigned *present, unsigned n)
{
    unsigned k, i;

    for (k = 0; k < n; k++) {
        agx_dmiss_tick(m, 1000u + k, 1u, 300);
        for (i = 0; i < present[k]; i++)
            agx_dmiss_present(m, 350, 40);
    }
}

TEST(dmiss_empty_ticks_between_presents_idle_gaps_apart)
{
    struct agx_dmiss m;
    unsigned p[40], k;
    char a[400];

    for (k = 0; k < 40; k++)
        p[k] = 1;
    p[0] = p[1] = 0;                /* before the first present: not a miss */
    p[10] = 0;                      /* one DWM skip */
    p[20] = p[21] = 0;              /* two in a row */
    for (k = 28; k < 36; k++)       /* 8 ticks: idle */
        p[k] = 0;
    p[38] = 2;                      /* two presents in one period */
    agx_dmiss_init(&m);
    run_ticks(&m, p, 40);
    CHECK_EQ(m.ticks, 40);
    CHECK_EQ(m.empty, 3);
    CHECK_EQ(m.idle, 1);
    CHECK_EQ(m.presents, 40 - 2 - 1 - 2 - 8 + 1);
    agx_dmiss_tick(&m, 1040u, 1u, 300); /* closes period 39 (one present) and counts period 38's second one */
    CHECK_EQ(m.multi, 1);
    CHECK(agx_dmiss_active(&m));
    CHECK(agx_dmiss_line_a(a, sizeof a, &m) > 0);
    CHECK(strstr(a, "ticks 41 pres 28 empty 3 idle 1 multi 1 slip0 0 slip2 0 late 300/300/300 us") == a);
    CHECK(agx_dmiss_line_b(a, sizeof a, &m) > 0);
    CHECK(strstr(a, "arr max 350 ddi 40/40 prog 0/0 us; coal inflight 0 tick 0 other 0 posts 0") == a);
    /* a window reset keeps the run: a gap open across the boundary still counts */
    agx_dmiss_tick(&m, 1041u, 1u, 0);
    agx_dmiss_reset(&m);
    agx_dmiss_tick(&m, 1042u, 1u, 0);
    agx_dmiss_present(&m, 300, 30);
    CHECK_EQ(m.empty, 2); /* periods 40 and 41 had none */
    CHECK(!agx_dmiss_active(&(struct agx_dmiss){0}));
}

/* the tick grid at phase pct after dxgkrnl's boundary, every tick late by late_us[k % nl] (us, may be negative); returns the count slips over n ticks */
static unsigned slips(unsigned phase, const int *late_us, unsigned nl, unsigned n)
{
    struct agx_dmiss m;
    uint64_t t0 = 5000000123ull, now = t0 + 777777u, anchor = agx_dflip_tick_phase_anchor(now, t0, QPF, 120, phase);
    unsigned k;

    agx_dmiss_init(&m);
    for (k = 0; k < n; k++) {
        int64_t t100 = (int64_t)agx_dflip_tick_target(anchor, 120, k) + (int64_t)late_us[k % nl] * 10;
        uint64_t q = t0 + (uint64_t)t100 * QPF / 10000000ull;

        agx_dmiss_tick(&m, agx_dflip_vsync_count(q, QPF, 120), 1u, late_us[k % nl]);
    }
    return m.slip0 + m.slip2;
}

TEST(dmiss_phase_6_keeps_dxgkrnls_count_one_per_tick_with_the_measured_lateness)
{
    /* 115 F (ETW 1146): lateness 0.03-0.6 ms from the 0.5 ms clock quantum, one tick 0.45 ms early in 7600 */
    static const int lat[] = {40, 310, 560, 120, 600, 250, 30, 480, 200, 590, 90, 330};
    static const int lat_early[] = {40, 310, 560, -450, 600, 250, 30, 480, 200, 590, 90, 330};

    CHECK_EQ(slips(25, lat, 12, 4000), 0);
    CHECK_EQ(slips(6, lat, 12, 4000), 0);
    CHECK_EQ(slips(6, lat_early, 12, 4000), 0);   /* 0.5 ms of phase covers the early outlier */
    CHECK(slips(1, lat_early, 12, 4000) > 0);    /* 83 us does not: the reason the default is 6, not 1 */
    CHECK(slips(99, lat, 12, 4000) > 0);         /* a grid just before the boundary: 0 / 2 steps */
}

TEST(dmiss_gone_drift_gives_the_panels_beat_against_our_grid)
{
    struct agx_dmiss m;
    char b[400];
    unsigned k;

    /* a panel at 119.93 Hz: each gone 8338.2 us after the last, plus 0-900 us of poll jitter */
    agx_dmiss_init(&m);
    for (k = 0; k < 120; k++) {
        int64_t t = 2000000ll + (int64_t)k * 1000000000ll * 100 / 11993 + (int64_t)((k * 7919u) % 900u) * 1000;

        agx_dmiss_gone(&m, t, 120);
    }
    CHECK_EQ(m.gone.n, 120);
    CHECK(m.g2g_n >= 110);
    {
        int64_t dr = agx_dflip_drift_ns_per_s(&m.gone), beat = dr / 8333;

        CHECK(beat > 55 && beat < 85); /* 120 - 119.93 = 70 mHz */
    }
    CHECK(agx_dmiss_line_c(b, sizeof b, &m, 120) > 0);
    CHECK(strstr(b, "gone 120 g2g n ") == b && strstr(b, " mHz wraps ") != NULL && strlen(b) < 120);
    /* a long idle gap does not count as a DCP frame */
    agx_dmiss_reset(&m);
    agx_dmiss_gone(&m, 3000000000ll, 120);
    CHECK_EQ(m.g2g_n, 0);
    agx_dmiss_coalesce(&m, AGX_DMISS_COAL_INFLIGHT);
    agx_dmiss_coalesce(&m, AGX_DMISS_COAL_TICK);
    agx_dmiss_coalesce(&m, (enum agx_dmiss_why)7);
    agx_dmiss_post(&m);
    CHECK_EQ(m.coal[0], 1);
    CHECK_EQ(m.coal[1], 1);
    CHECK_EQ(m.coal[2], 1);
    CHECK(agx_dmiss_active(&m));
}

TEST(dmiss_band_is_the_rows_of_valid_rectangles_only)
{
    struct agx_fb_rect r[3] = {{40, 839, 2070, 1449}, {100, 10, 200, 20}, {0, 2000, 3456, 2234}};
    uint32_t y0 = 0, y1 = 0;

    CHECK(agx_dmiss_band(r, 2, 3456, 2234, &y0, &y1));
    CHECK_EQ(y0, 10);
    CHECK_EQ(y1, 1449);
    CHECK(agx_dmiss_band(r, 3, 3456, 2234, &y0, &y1));
    CHECK_EQ(y1, 2234);
    r[2].bottom = 2235; /* outside: lock whole */
    CHECK(!agx_dmiss_band(r, 3, 3456, 2234, &y0, &y1));
    r[2].bottom = 2000; /* empty */
    CHECK(!agx_dmiss_band(r, 3, 3456, 2234, &y0, &y1));
    CHECK(!agx_dmiss_band(r, 0, 3456, 2234, &y0, &y1));
}

/* ---- 119 (DISPLAY.md 17): the tick latch against the DCP's own vblank ---------------------------------------------------------------------------------------------------
 * A 10 us step model: our grid at 120.000 Hz (each tick 0-600 us late, the 0.5 ms clock quantum), dxgkrnl's BLTQUEUE calls PresentDisplayOnly 350 us after every tick
 * (DWM always ready), the shadow copy 100-400 us then the progress, a build 100-300 us, the ring with the 500 us hold after gone, one flip at the display. The DCP latches a
 * swap at its first vblank at least 500 us after the SHOW (its vblanks at dcp_mhz / 1000 Hz from phase_us) and reports it gone 0-1000 us (the 1 ms poll) + 100-300 us later.
 * latch 1 = the 079 grid (a built frame leaves at the next tick), latch 0 = DisplayFlipPostReady. Counts frames DWM gave us that never flipped (coalesced). */
struct dcp_sim {
    uint32_t presents, flips, coalesced;
};

static uint32_t dsim_rand(uint32_t *s, uint32_t lo, uint32_t hi)
{
    *s = *s * 1103515245u + 12345u;
    return lo + (uint32_t)((*s >> 8) % (hi - lo + 1u));
}

static void dcp_run(_Bool latch, uint32_t dcp_mhz, uint32_t phase_us, uint32_t secs, struct dcp_sim *o)
{
    const uint64_t T_END = (uint64_t)secs * 1000000u, STEP = 10;
    struct agx_dflip_ring r;
    uint32_t seed = 4242u + phase_us, tick_n = 0, pend_tick = 0, k = 0;
    uint64_t t, next_tick = 8333, ddi_at = 0, busy_until = 0, done_seen = 0;
    _Bool job = 0, due = 0, inflight = 0;
    int phase = 0; /* 0 idle, 1 shadow copy, 2 build */
    uint8_t sb = AGX_DFLIP_NONE;

    memset(o, 0, sizeof *o);
    agx_dflip_ring_init(&r, 3);
    for (t = 0; t < T_END; t += STEP) {
        if (t >= next_tick) {
            tick_n++;
            k++;
            next_tick = (uint64_t)(k + 1) * 1000000u / 120u + dsim_rand(&seed, 0, 600);
            ddi_at = t + 350;
        }
        if (ddi_at && t >= ddi_at) {
            ddi_at = 0;
            job = 1;
            o->presents++;
        }
        if (inflight && done_seen && t >= done_seen) {
            agx_dflip_ring_done(&r, t, 500);
            inflight = 0;
            done_seen = 0;
        }
        if (t < busy_until)
            continue;
        if (phase == 1) {
            phase = 0;
            due = 1;
        } else if (phase == 2) {
            phase = 0;
            if (r.pending >= r.nbuf)
                pend_tick = tick_n;
            agx_dflip_ring_written(&r, sb, NULL, 0, 0);
        }
        if (job) {
            job = 0;
            phase = 1;
            busy_until = t + dsim_rand(&seed, 100, 400);
            continue;
        }
        if (due) {
            uint64_t fa;
            uint8_t s = agx_dflip_ring_pick_now(&r, t, &fa);

            if (s < r.nbuf) {
                if (s == r.pending)
                    o->coalesced++;
                due = 0;
                sb = s;
                phase = 2;
                busy_until = t + dsim_rand(&seed, 100, 300);
                continue;
            }
        }
        if (agx_dflip_post_rule(r.pending < r.nbuf, latch, tick_n, pend_tick, inflight) == AGX_DFLIP_POST_NOW) {
            /* the DCP: the first vblank at least 500 us after the SHOW */
            uint64_t per_ns = 1000000000000ull / dcp_mhz, x = (t + 500) * 1000u, v;
            uint64_t n = x > (uint64_t)phase_us * 1000u ? (x - (uint64_t)phase_us * 1000u + per_ns - 1u) / per_ns : 0;

            v = ((uint64_t)phase_us * 1000u + n * per_ns) / 1000u;
            agx_dflip_ring_posted(&r, r.pending);
            inflight = 1;
            done_seen = v + dsim_rand(&seed, 0, 1000) + dsim_rand(&seed, 100, 300);
            o->flips++;
        }
    }
}

TEST(dmiss_post_ready_loses_no_frame_where_the_tick_latch_loses_them_by_the_dcps_phase)
{
    struct dcp_sim a, b;
    uint32_t ph, worst_latch = 0, worst_ready = 0, sum_latch = 0, sum_ready = 0;

    /* the panel locked at 120.000 Hz, every phase of its vblank against our ticks */
    for (ph = 0; ph < 8333; ph += 417) {
        dcp_run(1, 120000, ph, 5, &a);
        dcp_run(0, 120000, ph, 5, &b);
        sum_latch += a.coalesced;
        sum_ready += b.coalesced;
        if (a.coalesced > worst_latch)
            worst_latch = a.coalesced;
        if (b.coalesced > worst_ready)
            worst_ready = b.coalesced;
    }
    printf("  119 dcp 120.000 Hz, 20 phases x 5 s: coalesced tick latch %u (worst phase %u), post ready %u (worst %u)\n", sum_latch, worst_latch, sum_ready, worst_ready);
    CHECK(worst_latch > 20);   /* some phases lose frames every second at the tick */
    CHECK_EQ(worst_ready, 0);  /* post-ready loses none at any phase */
    /* the panel at 119.93 Hz (the research notes-REFRESH 8): one frame per beat (14.3 s) must go; the tick latch loses many more around each crossing */
    dcp_run(1, 119930, 1000, 30, &a);
    dcp_run(0, 119930, 1000, 30, &b);
    printf("  119 dcp 119.930 Hz, 30 s: tick latch presents %u flips %u coalesced %u; post ready flips %u coalesced %u\n", a.presents, a.flips, a.coalesced, b.flips,
           b.coalesced);
    CHECK(b.coalesced >= 1 && b.coalesced <= 4);
    CHECK(a.coalesced > 3 * b.coalesced);
}
