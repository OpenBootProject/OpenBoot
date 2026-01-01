// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* cpuperf_guard.c: the smooth thermal guard (maintainer 2026-11-15: proportional+integral controller at a 106 C target, EMERG fast
 * stepping below the floor, a critical that alone may go idx 0; a bad round holds everything). The fake sensor is an array of
 * guard_sample, the fake clock a u64 the test advances by 1000 per round unless a test steps it itself. */
#include "dbg_test.h"
#include "cpuperf_guard.h"
#include <string.h>

struct rig {
    struct guard_cfg c;
    struct guard_state s;
    struct guard_sample in[GUARD_MAX_SENSORS];
    u32 n;
    u64 now;
};

static void rig_init(struct rig *r, u32 nsensors)
{
    memset(r, 0, sizeof(*r));
    guard_cfg_default(&r->c, 3);
    guard_init(&r->s, &r->c);
    r->n = nsensors;
    r->now = 100000;
}

/* One round: every sensor present at mc, sampled now; the clock moves by 1000 first. */
static void round_all(struct rig *r, s32 mc)
{
    r->now += 1000;
    for (u32 i = 0; i < r->n; i++)
        r->in[i] = (struct guard_sample){.present = true, .mc = mc, .t_ms = r->now};
    guard_step(&r->s, &r->c, r->in, r->n, r->now, true);
}

/* Round with the samples as the test left them in r->in (t_ms kept as set). */
static void round_raw(struct rig *r)
{
    r->now += 1000;
    guard_step(&r->s, &r->c, r->in, r->n, r->now, true);
}

/* One round at mc after a manual clock step of dt_ms (sub-second tests). */
static void round_dt(struct rig *r, s32 mc, u32 dt_ms)
{
    r->now += dt_ms;
    for (u32 i = 0; i < r->n; i++)
        r->in[i] = (struct guard_sample){.present = true, .mc = mc, .t_ms = r->now};
    guard_step(&r->s, &r->c, r->in, r->n, r->now, true);
}

static void check_caps(const struct guard_state *s, u8 want)
{
    for (u32 i = 0; i < 3; i++)
        CHECK_EQ(s->cap[i], want);
}

static void arm(struct rig *r)
{
    for (int i = 0; i < 3; i++)
        round_all(r, 80000);
    CHECK_EQ(r->s.mode, GUARD_NORMAL);
}

TEST(guard_n0_never_arms)
{
    struct rig r;
    rig_init(&r, 0);
    for (int i = 0; i < 1000; i++) {
        round_all(&r, 80000);
        CHECK_EQ(r.s.mode, GUARD_DISARMED);
        for (u32 k = 0; k < GUARD_MAX_CLUSTERS; k++)
            CHECK_EQ(r.s.cap[k], GUARD_CAP_NONE);
    }
    CHECK_EQ(r.s.transitions, 0);
}

TEST(guard_arms_after_3_good)
{
    struct rig r;
    rig_init(&r, 2);
    check_caps(&r.s, GUARD_CAP_NONE);
    round_all(&r, 80000);
    CHECK_EQ(r.s.mode, GUARD_DISARMED);
    check_caps(&r.s, GUARD_CAP_NONE);
    round_all(&r, 80000);
    CHECK_EQ(r.s.mode, GUARD_DISARMED);
    check_caps(&r.s, GUARD_CAP_NONE);
    round_all(&r, 80000);
    CHECK_EQ(r.s.mode, GUARD_NORMAL);
    check_caps(&r.s, 4);
    CHECK_EQ(r.s.cap[3], GUARD_CAP_NONE); /* not a configured cluster */
    CHECK_EQ(r.s.t_eff_mc, 80000);
    CHECK_EQ(r.s.bad_mask, 0);
    CHECK_EQ(r.s.transitions, 1);
}

TEST(guard_arm_needs_below_ctrl_minus_hyst)
{
    struct rig r;
    rig_init(&r, 1);
    for (int i = 0; i < 100; i++) {
        round_all(&r, 101000); /* 101 C is not below 106 - 5 = 101 C */
        CHECK_EQ(r.s.mode, GUARD_DISARMED);
    }
    /* 96999 is below 106000 - 5000 = 101000: three of them arm */
    round_all(&r, 96999);
    round_all(&r, 96999);
    CHECK_EQ(r.s.mode, GUARD_DISARMED);
    round_all(&r, 96999);
    CHECK_EQ(r.s.mode, GUARD_NORMAL);
}

TEST(guard_arm_run_resets)
{
    struct rig r;
    rig_init(&r, 1);
    round_all(&r, 80000);
    round_all(&r, 80000);
    round_all(&r, 101000); /* good but not below the arm threshold (106 - 5 = 101 C) */
    round_all(&r, 80000);
    round_all(&r, 80000);
    CHECK_EQ(r.s.mode, GUARD_DISARMED);
    r.in[0].present = false; /* a bad round in DISARMED resets good_run */
    round_raw(&r);
    CHECK_EQ(r.s.good_run, 0);
    round_all(&r, 80000);
    round_all(&r, 80000);
    CHECK_EQ(r.s.mode, GUARD_DISARMED);
    round_all(&r, 80000);
    CHECK_EQ(r.s.mode, GUARD_NORMAL);
}

/* ---- bad rounds hold: no emergency from INT32_MAX, no timer advance ---- */

TEST(guard_stale_round_holds)
{
    struct rig r;
    rig_init(&r, 1);
    arm(&r);
    /* age exactly 3000 ms is fresh */
    r.in[0] = (struct guard_sample){.present = true, .mc = 80000, .t_ms = r.now + 1000 - 3000};
    round_raw(&r);
    CHECK_EQ(r.s.mode, GUARD_NORMAL);
    /* age 3001 ms is stale: a blind round, the caps and the mode hold */
    r.in[0] = (struct guard_sample){.present = true, .mc = 80000, .t_ms = r.now + 1000 - 3001};
    round_raw(&r);
    CHECK_EQ(r.s.mode, GUARD_NORMAL);
    check_caps(&r.s, 4);
    CHECK_EQ(r.s.t_eff_mc, INT32_MAX);
    CHECK_EQ(r.s.bad_mask, 0x1);
    CHECK_EQ(r.s.hard_entries, 0); /* no manufactured emergency */
}

TEST(guard_implausible_round_holds)
{
    static const s32 bad[] = {4999, 130001, INT32_MIN, -1};
    for (u32 k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
        struct rig r;
        rig_init(&r, 1);
        arm(&r);
        round_all(&r, bad[k]);
        CHECK_EQ(r.s.mode, GUARD_NORMAL);
        check_caps(&r.s, 4);
        CHECK_EQ(r.s.bad_mask, 0x1);
        CHECK_EQ(r.s.t_eff_mc, INT32_MAX);
        CHECK_EQ(r.s.hard_entries, 0);
    }
    /* the low bound itself is plausible */
    struct rig r;
    rig_init(&r, 1);
    arm(&r);
    round_all(&r, 5000);
    CHECK_EQ(r.s.mode, GUARD_NORMAL);
    CHECK_EQ(r.s.bad_mask, 0);
    CHECK_EQ(r.s.t_eff_mc, 5000);
}

TEST(guard_one_bad_of_many_holds)
{
    struct rig r;
    rig_init(&r, 3);
    arm(&r);
    r.now += 1000;
    r.in[0] = (struct guard_sample){.present = true, .mc = 70000, .t_ms = r.now};
    r.in[1] = (struct guard_sample){.present = true, .mc = 75000, .t_ms = r.now};
    r.in[2] = (struct guard_sample){.present = false, .mc = 60000, .t_ms = r.now};
    guard_step(&r.s, &r.c, r.in, r.n, r.now, true);
    CHECK_EQ(r.s.mode, GUARD_NORMAL);
    CHECK_EQ(r.s.bad_mask, 0x4);
    CHECK_EQ(r.s.t_eff_mc, INT32_MAX);
    check_caps(&r.s, 4);
}

TEST(guard_teff_is_max_of_good)
{
    struct rig r;
    rig_init(&r, 3);
    arm(&r);
    r.now += 1000;
    r.in[0] = (struct guard_sample){.present = true, .mc = 70000, .t_ms = r.now};
    r.in[1] = (struct guard_sample){.present = true, .mc = 106000, .t_ms = r.now};
    r.in[2] = (struct guard_sample){.present = true, .mc = 60000, .t_ms = r.now};
    guard_step(&r.s, &r.c, r.in, r.n, r.now, true);
    CHECK_EQ(r.s.t_eff_mc, 106000);
    CHECK_EQ(r.s.mode, GUARD_CTRL);
}

TEST(guard_future_sample_bad)
{
    struct rig r;
    rig_init(&r, 1);
    round_all(&r, 80000);
    round_all(&r, 80000);
    r.in[0] = (struct guard_sample){.present = true, .mc = 80000, .t_ms = r.now + 1000 + 1};
    round_raw(&r);
    CHECK_EQ(r.s.mode, GUARD_DISARMED);
    CHECK_EQ(r.s.bad_mask, 0x1);
    CHECK_EQ(r.s.good_run, 0);
    arm(&r);
    r.in[0] = (struct guard_sample){.present = true, .mc = 80000, .t_ms = r.now + 1000 + 1};
    round_raw(&r);
    CHECK_EQ(r.s.mode, GUARD_NORMAL); /* holds, no emergency */
    CHECK_EQ(r.s.t_eff_mc, INT32_MAX);
}

/* A future stamp that u64 age arithmetic alone would read as 1001 ms old. */
TEST(guard_future_sample_wrap_bad)
{
    struct guard_cfg c;
    struct guard_state s;
    guard_cfg_default(&c, 3);
    guard_init(&s, &c);
    u64 now = 0;
    for (int i = 0; i < 3; i++) {
        now += 1000;
        struct guard_sample in = {.present = true, .mc = 80000, .t_ms = now};
        guard_step(&s, &c, &in, 1, now, true);
    }
    CHECK_EQ(s.mode, GUARD_NORMAL);
    struct guard_sample fut = {.present = true, .mc = 80000, .t_ms = UINT64_MAX};
    guard_step(&s, &c, &fut, 1, 1000, true);
    CHECK_EQ(s.bad_mask, 0x1);
    CHECK_EQ(s.mode, GUARD_NORMAL);
}

TEST(guard_too_many_sensors_bad)
{
    struct rig r;
    rig_init(&r, 1);
    struct guard_sample nine[GUARD_MAX_SENSORS + 1];
    for (int i = 0; i < 5; i++) {
        r.now += 1000;
        for (u32 k = 0; k < GUARD_MAX_SENSORS + 1; k++)
            nine[k] = (struct guard_sample){.present = true, .mc = 50000, .t_ms = r.now};
        guard_step(&r.s, &r.c, nine, GUARD_MAX_SENSORS + 1, r.now, true);
        CHECK_EQ(r.s.mode, GUARD_DISARMED);
        CHECK_EQ(r.s.t_eff_mc, INT32_MAX);
        CHECK_EQ(r.s.good_run, 0);
    }
    arm(&r);
    guard_step(&r.s, &r.c, nine, GUARD_MAX_SENSORS + 1, r.now, true);
    CHECK_EQ(r.s.mode, GUARD_NORMAL); /* holds */
}

/* A malformed round after arming must not trip anything, from NORMAL and from CTRL. */
TEST(guard_empty_round_after_arming_holds)
{
    for (int from = 0; from < 2; from++) {
        for (int kind = 0; kind < 3; kind++) {
            struct rig r;
            rig_init(&r, 2);
            arm(&r);
            u8 caps_before[GUARD_MAX_CLUSTERS];
            memcpy(caps_before, r.s.cap, sizeof caps_before);
            if (from) {
                round_all(&r, 107000);
                CHECK_EQ(r.s.mode, GUARD_CTRL);
                memcpy(caps_before, r.s.cap, sizeof caps_before);
            }
            r.now += 1000;
            if (kind == 0)
                guard_step(&r.s, &r.c, r.in, 0, r.now, true);
            else if (kind == 1)
                guard_step(&r.s, &r.c, NULL, 2, r.now, true);
            else
                guard_step(&r.s, &r.c, r.in, GUARD_MAX_SENSORS + 1, r.now, true);
            CHECK_EQ(r.s.mode, from ? GUARD_CTRL : GUARD_NORMAL);
            CHECK(!memcmp(caps_before, r.s.cap, sizeof caps_before)); /* caps hold */
            CHECK_EQ(r.s.hard_entries, 0);
            CHECK_EQ(r.s.t_eff_mc, INT32_MAX);
        }
    }
}

TEST(guard_never_disarms)
{
    struct rig r;
    rig_init(&r, 2);
    arm(&r);
    for (int i = 0; i < 50; i++) {
        r.in[0].present = false;
        round_raw(&r);
        CHECK(r.s.mode != GUARD_DISARMED);
        guard_step(&r.s, &r.c, r.in, 0, r.now, true); /* n == 0 after arming is a bad round */
        CHECK(r.s.mode != GUARD_DISARMED);
        guard_step(&r.s, &r.c, r.in, GUARD_MAX_SENSORS + 1, r.now, true);
        CHECK(r.s.mode != GUARD_DISARMED);
        guard_step(&r.s, &r.c, NULL, 2, r.now, true);
        CHECK(r.s.mode != GUARD_DISARMED);
        for (int k = 0; k < 7; k++)
            round_all(&r, 50000);
        CHECK(r.s.mode != GUARD_DISARMED);
    }
}

/* ---- the smooth CTRL controller ---- */

static void floors(struct rig *r)
{
    r->c.cl[0].ceil_idx = r->c.cl[1].ceil_idx = 14;
    r->c.cl[2].ceil_idx = 18;
    r->c.cl[0].floor_idx = r->c.cl[1].floor_idx = GUARD_CTRL_FLOOR_IDX_M;
    r->c.cl[2].floor_idx = GUARD_CTRL_FLOOR_IDX_P;
    guard_init(&r->s, &r->c); /* the cfg changed: re-init the state */
    r->now = 100000;
}

/* Owner review 2026-11-15: blindness must not manufacture an emergency - no EMERG, no latch, no timer or integrator advance.
 * Cpu-perf review 2026-11-18 (safety item 1): it is not "hold for ever" either; the only movement is the blind fallback, a walk down to the floor. */
TEST(guard_sustained_blindness_holds_forever)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    round_all(&r, 109999); /* CTRL, one step in, just below EMERG: the controller is live */
    round_all(&r, 109999);
    u8 cap = r.s.cap[2];
    s64 i = r.s.i_midx[2];
    CHECK(r.s.mode == GUARD_CTRL && cap < 18);
    for (int k = 0; k < 100; k++) { /* far past any threshold: 100 blind rounds */
        r.in[0].present = false;
        round_raw(&r);
        CHECK_EQ(r.s.mode, GUARD_CTRL); /* no blind EMERG, no latch */
        CHECK(r.s.cap[2] <= cap);       /* caps only walk down ... */
        CHECK(r.s.cap[2] >= 8 || cap < 8); /* ... never below the floor */
        CHECK_EQ(r.s.i_midx[2], i);     /* the integrator does not advance */
        CHECK(!r.s.crit_have);
        CHECK_EQ(r.s.hard_entries, 0u);
    }
    CHECK_EQ(r.s.cap[2], 8);
    /* in EMERG too: blindness holds the fast steps and the critical clock, and walks nothing below the EMERG cap */
    round_all(&r, 111000);
    CHECK_EQ(r.s.mode, GUARD_EMERG);
    u8 ecap = r.s.cap[2];
    for (int k = 0; k < 20; k++) {
        r.in[0].present = false;
        round_raw(&r);
        CHECK_EQ(r.s.mode, GUARD_EMERG);
        CHECK(r.s.cap[2] <= ecap); /* no blind walk-down below the floor */
        CHECK(r.s.cap[2] >= 8 || ecap < 8);
        CHECK(!r.s.crit_have);
    }
}

TEST(guard_good_round_after_blindness_does_not_integrate_the_blind_time)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    round_all(&r, 109999); /* CTRL, one step in */
    round_all(&r, 109999);
    s64 i = r.s.i_midx[2];
    u8 cap = r.s.cap[2];
    for (int k = 0; k < 5; k++) { /* 5 s of blindness */
        r.in[0].present = false;
        round_raw(&r);
    }
    CHECK_EQ(r.s.i_midx[2], i);
    /* the next good round: dt is one round, not the blind gap: the integrator advances by err*1 s only */
    r.now += 1000;
    r.in[0] = (struct guard_sample){.present = true, .mc = 109999, .t_ms = r.now};
    guard_step(&r.s, &r.c, r.in, 1, r.now, true);
    CHECK(r.s.i_midx[2] - i <= 199 + 1); /* 3999 mC * 1000 ms / 20000 = 199 mIdx; not the 5 s gap */
    CHECK(r.s.cap[2] <= cap && r.s.cap[2] >= 8); /* the blind fallback may have lowered the cap; no jump up on the good round */
}

TEST(guard_valid_hot_sample_after_blindness_controls_normally)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    for (int k = 0; k < 12; k++) {
        r.in[0].present = false;
        round_raw(&r);
    }
    CHECK_EQ(r.s.mode, GUARD_NORMAL); /* blindness alone never left NORMAL */
    round_all(&r, 111000); /* a valid hot sample: ordinary control at once */
    CHECK_EQ(r.s.mode, GUARD_EMERG);
    CHECK_EQ(r.s.pcap[2], 18); /* no step on the entry round */
    round_all(&r, 111000);
    CHECK_EQ(r.s.pcap[2], 17); /* the progressive fast steps work normally */
}

/* Finding 4: no entry path pins the recovery below the ceiling. */
TEST(guard_every_entry_references_the_ceiling)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    r.s.applied[2] = 14; /* the applier holds the cluster below the ceiling */
    round_all(&r, 106000); /* CTRL entry at exactly the target */
    CHECK_EQ(r.s.pbase[2], 18);
    CHECK_EQ(r.s.cap[2], 14);
    round_all(&r, 111000); /* EMERG entry from CTRL keeps the reference */
    CHECK_EQ(r.s.pbase[2], 18);
    for (int i = 0; i < 3; i++) /* EMERG -> CTRL and the climb reaches the ceiling */
        round_all(&r, 104000);
    CHECK_EQ(r.s.mode, GUARD_CTRL);
    CHECK_EQ(r.s.pbase[2], 18);
    for (int i = 0; i < 30; i++)
        round_all(&r, 80000);
    CHECK_EQ(r.s.cap[2], 18); /* full recovery to the ceiling, no pin */
    CHECK_EQ(r.s.mode, GUARD_NORMAL);
    /* a straight NORMAL -> EMERG entry references the ceiling too */
    round_all(&r, 111000);
    CHECK_EQ(r.s.pbase[2], 18);
    CHECK_EQ(r.s.cap[2], 14); /* no step on the entry round; the cap starts at the applied hint */
}

TEST(guard_ctrl_entry_is_at_the_applied_idx_no_step_no_jump)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    r.s.applied[2] = 14; /* the SoC holds the cluster at 14 under load */
    round_all(&r, 106000); /* exactly the target: engage */
    CHECK_EQ(r.s.mode, GUARD_CTRL);
    CHECK_EQ(r.s.cap[2], 14); /* the entry round only initializes: no step, the bound meets the hardware where it is */
    CHECK_EQ(r.s.cap[0], 14); /* no hint: the ceiling */
    for (int i = 0; i < 10; i++) { /* at exactly the target there is no loss: the cap walks back up at the up rate, never jumping */
        u8 last = r.s.cap[2];
        round_all(&r, 106000);
        CHECK(r.s.cap[2] == last || r.s.cap[2] == last + 1);
        CHECK(r.s.cap[2] <= 18);
    }
    CHECK_EQ(r.s.cap[2], 18);
}

TEST(guard_ctrl_steps_down_rate_limited_and_never_jumps)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r); /* no applied hint: the entry cap is the ceiling */
    round_all(&r, 109999); /* entry: init only, just below EMERG */
    CHECK_EQ(r.s.cap[2], 18);
    CHECK_EQ(r.s.cap[0], 14);
    u8 last = 18;
    for (int i = 0; i < 10; i++) { /* 109999 mc: err 3999 -> P is ~1 idx down, the integral adds ~1 idx per 5 s */
        round_all(&r, 109999);
        CHECK(r.s.cap[2] == last || r.s.cap[2] == last - 1); /* at most one idx per round */
        CHECK(r.s.cap[2] <= last);
        last = r.s.cap[2];
    }
    CHECK(last <= 16); /* it actually walked down */
    CHECK(r.s.cap[2] >= GUARD_CTRL_FLOOR_IDX_P);
}

TEST(guard_ctrl_sustained_error_walks_to_the_floor_then_stops)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    round_all(&r, 109999); /* entry, just below EMERG */
    for (int i = 0; i < 90; i++)
        round_all(&r, 109999);
    /* a constant 109999 mc means the die is not cooling: the controller keeps pulling, but never
     * below the floor, and the integrator is bounded (no windup) */
    CHECK_EQ(r.s.mode, GUARD_CTRL);
    CHECK_EQ(r.s.cap[2], 8);
    CHECK_EQ(r.s.cap[0], 8);
    CHECK_EQ(r.s.hard_entries, 0);
    CHECK(r.s.i_midx[2] <= (s64)(18 - 0 + 2) * 1000);
}

TEST(guard_ctrl_up_rate_is_one_idx_per_second)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    round_all(&r, 110000); /* straight into EMERG: the caps step down fast */
    CHECK_EQ(r.s.mode, GUARD_EMERG);
    round_all(&r, 104000); /* back under emerg: the caps hold in EMERG */
    u8 here = r.s.cap[2];
    for (int i = 0; i < 3; i++) /* below 105 C for 3 rounds: EMERG -> CTRL */
        round_all(&r, 104000);
    CHECK_EQ(r.s.mode, GUARD_CTRL);
    u8 last = r.s.cap[2];
    for (int i = 0; i < 30; i++) { /* cool: the cap climbs toward the ceiling, 1 idx per round (1 s >= up_ms), never jumping */
        round_all(&r, 80000);
        CHECK(r.s.cap[2] == last || r.s.cap[2] == last + 1);
        CHECK(r.s.cap[2] >= last);
        last = r.s.cap[2];
    }
    (void)here;
    CHECK_EQ(r.s.cap[2], 18);
    CHECK_EQ(r.s.mode, GUARD_NORMAL); /* 3 clear rounds below 97 C with the cap restored */
}

TEST(guard_ctrl_never_below_the_floor)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    for (int i = 0; i < 90; i++) /* a minute and a half at 109.9 C: still CTRL, the cap stops at the floor */
        round_all(&r, 109900);
    CHECK_EQ(r.s.mode, GUARD_CTRL);
    CHECK_EQ(r.s.cap[2], 8);
    CHECK_EQ(r.s.cap[0], 8);
    CHECK_EQ(r.s.cap[1], 8);
    CHECK_EQ(r.s.hard_entries, 0);
    CHECK(r.s.i_midx[2] <= (s64)(18 - 0 + 2) * 1000); /* the integrator is bounded: no windup */
}

TEST(guard_ctrl_exit_needs_three_rounds_and_a_restored_cap)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    for (int i = 0; i < 15; i++)
        round_all(&r, 109000); /* hot: the controller walks the cap down */
    CHECK(r.s.cap[2] < 18 && r.s.cap[2] >= 8);
    u8 down = r.s.cap[2];
    round_all(&r, 96000); /* below 97 C: the exit run starts, but the cap is not restored */
    round_all(&r, 96000);
    round_all(&r, 96000);
    CHECK_EQ(r.s.mode, GUARD_CTRL); /* 3 clear rounds but the cap is still below the ceiling */
    for (int i = 0; i < 30; i++)
        round_all(&r, 96000); /* it climbs 1 per second ... */
    CHECK_EQ(r.s.cap[2], 18);
    round_all(&r, 96000);
    round_all(&r, 96000);
    CHECK_EQ(r.s.mode, GUARD_NORMAL); /* ... and only then the exit */
    CHECK_EQ(r.s.cap[0], 14);
    CHECK_EQ(r.s.cap[1], 14);
    CHECK_EQ(r.s.cap[2], 18);
    CHECK(down < 18);
}

/* ---- EMERG: fast steps below the floor, never a jump; the critical alone may go to idx 0 ---- */

TEST(guard_emerg_entry_never_goes_straight_to_idx0)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    r.s.applied[2] = 14;
    round_all(&r, 110000); /* one round at 110 C: EMERG, not idx 0, no step on the entry round */
    CHECK_EQ(r.s.mode, GUARD_EMERG);
    CHECK_EQ(r.s.hard_entries, 1u);
    CHECK_EQ(r.s.cap[2], 14);
    CHECK_EQ(r.s.cap[0], 14);
    round_all(&r, 110000); /* the stepping starts on the next round: one idx, not a jump */
    CHECK_EQ(r.s.cap[2], 13);
    CHECK_EQ(r.s.cap[0], 13);
}

TEST(guard_emerg_steps_down_fast_below_the_floor_never_jumping)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    r.s.applied[2] = 14;
    round_all(&r, 106000); /* CTRL first, at the target: no error, the cap holds at the applied idx */
    round_all(&r, 111000); /* EMERG */
    CHECK_EQ(r.s.mode, GUARD_EMERG);
    u8 last = r.s.cap[2];
    CHECK(last >= 12);
    for (int i = 0; i < 20; i++) { /* 1 s rounds: one idx per round toward min, however long */
        round_all(&r, 111000);
        CHECK(r.s.cap[2] == last || r.s.cap[2] == last - 1); /* never a jump */
        CHECK(r.s.cap[2] <= last);
        last = r.s.cap[2];
    }
    CHECK_EQ(r.s.cap[2], 0); /* it walked all the way down ... */
    round_all(&r, 111000);
    CHECK_EQ(r.s.cap[2], 0); /* ... and holds there */
}

TEST(guard_emerg_subsecond_steps_one_idx_per_200ms)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    r.s.applied[2] = 14;
    round_dt(&r, 111000, 1000); /* EMERG entry; 200 ms rounds: a step every round */
    u8 last = r.s.cap[2];
    for (int i = 0; i < 10; i++) {
        round_dt(&r, 111000, 200);
        CHECK(r.s.cap[2] == last || r.s.cap[2] == last - 1);
        last = r.s.cap[2];
    }
    struct rig q; /* 100 ms rounds: at most one idx per 200 ms */
    rig_init(&q, 1);
    floors(&q);
    arm(&q);
    q.s.applied[2] = 14;
    round_dt(&q, 111000, 1000);
    last = q.s.cap[2];
    for (int i = 0; i < 10; i++) {
        round_dt(&q, 111000, 100);
        CHECK(q.s.cap[2] == last || q.s.cap[2] == last - 1);
        last = q.s.cap[2];
    }
}

/* HW 2026-11-16: the 1 Hz sensor round is re-evaluated on the 200 ms cadence (new_round false); one 110.1 C reading cut five steps and the
 * caps went far below the floor. Above the floor the 200 ms rate stands; at/below it a step needs a new round still at/above 110 C. */
TEST(guard_emerg_rereads_of_one_hot_round_stop_at_the_floor)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    r.s.applied[0] = r.s.applied[1] = r.s.applied[2] = 14;
    round_dt(&r, 110100, 1000); /* EMERG entry */
    CHECK_EQ(r.s.mode, GUARD_EMERG);
    CHECK_EQ(r.s.cap[2], 14);
    for (int i = 0; i < 20; i++) { /* 4 s of 200 ms re-reads of a sample 1 s old at most: the same round */
        r.now += 200;
        r.in[0].t_ms = r.now - 100;
        guard_step(&r.s, &r.c, r.in, r.n, r.now, false);
    }
    CHECK_EQ(r.s.cap[0], 8); /* 14 -> 8 at the 200 ms rate, then held at the floor */
    CHECK_EQ(r.s.cap[2], 8);
    round_dt(&r, 110100, 200); /* a new round still at 110 C: one step below the floor */
    CHECK_EQ(r.s.cap[2], 7);
    round_dt(&r, 110100, 200);
    CHECK_EQ(r.s.cap[2], 6);
    round_dt(&r, 115000, 1000); /* the critical path is untouched: 115 C for 2 s still goes to idx 0 */
    round_dt(&r, 115000, 1000);
    round_dt(&r, 115000, 1000);
    CHECK_EQ(r.s.cap[2], 0);
}

/* After the EMERG exit, well below the target the cap climbs one idx per 250 ms up to one below the pre-EMERG cap, then the PI's 1 s rate;
 * near the target (within 2 C) the ordinary PI rates apply from the start. */
TEST(guard_ctrl_recovers_fast_after_emerg_to_one_below_the_pre_emerg_cap)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    r.s.applied[0] = r.s.applied[1] = 14;
    r.s.applied[2] = 13;
    round_dt(&r, 110100, 1000);
    CHECK_EQ(r.s.mode, GUARD_EMERG);
    CHECK_EQ(r.s.pre_emerg[0], 14);
    CHECK_EQ(r.s.pre_emerg[2], 13);
    for (int i = 0; i < 8; i++)
        round_dt(&r, 110100, 200);
    CHECK(r.s.cap[0] <= 8);
    for (int i = 0; i < 3; i++)
        round_dt(&r, 100000, 1000); /* the exit run: EMERG -> CTRL */
    CHECK_EQ(r.s.mode, GUARD_CTRL);
    {
        u8 c0 = r.s.cap[0];
        u32 ms = 0;

        while (r.s.cap[0] < 13 && ms < 10000) {
            round_dt(&r, 100000, 250);
            ms += 250;
        }
        CHECK_EQ(r.s.cap[0], 13);
        CHECK(ms <= (u32)(13 - c0) * 250u + 250u); /* one idx per 250 ms */
        CHECK_EQ(r.s.cap[2], 12);
        round_dt(&r, 100000, 250); /* one below the pre-EMERG cap: the PI's 1 s rate from here */
        CHECK_EQ(r.s.cap[0], 13);
        CHECK_EQ(r.s.pre_emerg[0], GUARD_CAP_NONE);
        round_dt(&r, 100000, 250);
        CHECK_EQ(r.s.cap[0], 13);
        for (int i = 0; i < 8; i++)
            round_dt(&r, 100000, 250);
        CHECK_EQ(r.s.cap[0], 13); /* the last idx back to the cap that tripped is the PI's: the integrator unwinds at 6 C in ~13 s */
        for (int i = 0; i < 52; i++)
            round_dt(&r, 100000, 250);
        CHECK_EQ(r.s.cap[0], 14);
        CHECK(r.s.cap[2] >= 12); /* P (ceiling 18) goes on at the PI rate past its pre-EMERG 13 */
    }
    {
        struct rig q; /* near the target: the ordinary 1 s up rate */
        rig_init(&q, 1);
        floors(&q);
        arm(&q);
        q.s.applied[0] = q.s.applied[1] = q.s.applied[2] = 14;
        round_dt(&q, 110100, 1000);
        for (int i = 0; i < 8; i++)
            round_dt(&q, 110100, 200);
        for (int i = 0; i < 3; i++)
            round_dt(&q, 104500, 1000);
        CHECK_EQ(q.s.mode, GUARD_CTRL);
        u8 c0 = q.s.cap[0];
        for (int i = 0; i < 4; i++) /* 1 s at 104.5 C (1.5 C under the target) */
            round_dt(&q, 104500, 250);
        CHECK(q.s.cap[0] <= c0 + 1);
    }
}

TEST(guard_emerg_exit_to_ctrl_below_105_for_3_rounds)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    r.s.applied[2] = 14;
    round_all(&r, 110000);
    CHECK_EQ(r.s.mode, GUARD_EMERG);
    round_all(&r, 106000); /* the exit run does not start at/above 105 C */
    round_all(&r, 106000);
    round_all(&r, 106000);
    CHECK_EQ(r.s.mode, GUARD_EMERG);
    round_all(&r, 104000);
    round_all(&r, 104000);
    CHECK_EQ(r.s.mode, GUARD_EMERG);
    round_all(&r, 104000);
    CHECK_EQ(r.s.mode, GUARD_CTRL); /* never straight to NORMAL */
    u8 here = r.s.cap[2];
    round_all(&r, 104000);
    CHECK(r.s.cap[2] == here || r.s.cap[2] == here + 1); /* CTRL walks the cap again: up if the PI target is above */
}

TEST(guard_crit_valid_115c_for_2s_goes_idx0)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    r.s.applied[2] = 14;
    round_dt(&r, 115000, 1000); /* EMERG at once (>= 110), the critical clock starts, no step on the entry round */
    CHECK_EQ(r.s.mode, GUARD_EMERG);
    CHECK_EQ(r.s.cap[2], 14);
    round_dt(&r, 115000, 1000);
    CHECK(r.s.cap[2] > 0); /* 1 s of valid >= 115 C: not yet */
    round_dt(&r, 115000, 1000);
    CHECK_EQ(r.s.cap[2], 0); /* 2 s: the one allowed jump */
    CHECK_EQ(r.s.cap[0], 0);
    CHECK_EQ(r.s.cap[1], 0);
}

TEST(guard_crit_timer_resets_on_a_bad_round)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    r.s.applied[2] = 14;
    round_dt(&r, 115000, 1000);
    round_dt(&r, 115000, 1000); /* 1 s of critical, not yet */
    CHECK(r.s.cap[2] > 0);
    r.in[0].present = false; /* a blind round: the critical clock must not advance through it */
    r.now += 1000;
    guard_step(&r.s, &r.c, r.in, r.n, r.now, true);
    CHECK(r.s.cap[2] > 0);
    round_dt(&r, 115000, 1000); /* the clock starts again */
    CHECK(r.s.cap[2] > 0);
    round_dt(&r, 115000, 1000);
    CHECK(r.s.cap[2] > 0); /* 1 s after the blind round: not yet */
    round_dt(&r, 115000, 1000);
    CHECK_EQ(r.s.cap[2], 0); /* 2 s after the blind round */
}

TEST(guard_crit_never_from_int32_max)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    r.s.applied[2] = 14;
    round_dt(&r, 115000, 1000);
    for (int i = 0; i < 10; i++) { /* blind rounds at what would be a critical temperature: nothing moves */
        r.in[0].present = false;
        r.now += 1000;
        guard_step(&r.s, &r.c, r.in, r.n, r.now, true);
        CHECK(r.s.cap[2] > 0);
        CHECK(r.s.crit_have == false);
    }
}

TEST(guard_emerg_bad_round_holds_the_caps_and_the_exit_run)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    r.s.applied[2] = 14;
    round_all(&r, 110000);
    CHECK_EQ(r.s.mode, GUARD_EMERG);
    round_all(&r, 104000);
    round_all(&r, 104000); /* 2 rounds into the exit run */
    r.in[0].present = false;
    round_raw(&r); /* blind: the exit run restarts, the caps hold */
    CHECK_EQ(r.s.mode, GUARD_EMERG);
    round_all(&r, 104000);
    round_all(&r, 104000);
    CHECK_EQ(r.s.mode, GUARD_EMERG);
    round_all(&r, 104000);
    CHECK_EQ(r.s.mode, GUARD_CTRL);
}

TEST(guard_emerg_from_normal_at_110c)
{
    struct rig r;
    rig_init(&r, 1);
    arm(&r);
    round_all(&r, 110000);
    CHECK_EQ(r.s.mode, GUARD_EMERG);
    CHECK_EQ(r.s.cap[2], 4); /* the entry cap (the ceiling), not idx 0, no step on the entry round */
    CHECK_EQ(r.s.hard_entries, 1u);
    round_all(&r, 110000);
    CHECK_EQ(r.s.cap[2], 3); /* one step down on the next round, not a jump */
}

TEST(guard_normal_caps_unchanged_14_14_18)
{
    struct rig r;
    rig_init(&r, 1);
    r.c.cl[0].ceil_idx = r.c.cl[1].ceil_idx = 14;
    r.c.cl[2].ceil_idx = 18;
    guard_init(&r.s, &r.c);
    arm(&r);
    CHECK_EQ(r.s.cap[0], 14);
    CHECK_EQ(r.s.cap[1], 14);
    CHECK_EQ(r.s.cap[2], 18);
}

TEST(guard_latch_after_three_emerg)
{
    struct rig r;
    rig_init(&r, 1);
    arm(&r);
    for (u32 e = 1; e <= 3; e++) {
        round_all(&r, 110000);
        CHECK_EQ(r.s.mode, GUARD_EMERG);
        CHECK_EQ(r.s.hard_entries, e);
        CHECK_EQ(r.s.latched, e >= 3);
        for (int i = 0; i < 3; i++)
            round_all(&r, 70000);
        CHECK_EQ(r.s.mode, GUARD_CTRL);
        for (int i = 0; i < 30; i++) /* the controller cap climbs back at 1 idx per second */
            round_all(&r, 70000);
        CHECK_EQ(r.s.mode, e < 3 ? GUARD_NORMAL : GUARD_CTRL);
    }
    for (int i = 0; i < 1000; i++) {
        round_all(&r, 50000);
        CHECK_EQ(r.s.mode, GUARD_CTRL);
    }
    CHECK_EQ(r.s.cap[2], 4); /* latched: never NORMAL again, the CTRL cap still follows the temperature */
    CHECK(r.s.latched);
}

/* ---- cfg validity and the config-integrity fail-safe ---- */

TEST(guard_invalid_cfg_never_arms)
{
    struct rig r;
    rig_init(&r, 1);
    r.c.ctrl_mc = 110000; /* == emerg */
    guard_init(&r.s, &r.c);
    CHECK(r.s.cfg_bad);
    for (int i = 0; i < 100; i++) {
        round_all(&r, 50000);
        CHECK_EQ(r.s.mode, GUARD_DISARMED);
        for (u32 k = 0; k < GUARD_MAX_CLUSTERS; k++)
            CHECK_EQ(r.s.cap[k], GUARD_CAP_NONE);
    }
    /* restoring the cfg does not revive a guard that was initialised with a bad one */
    guard_cfg_default(&r.c, 3);
    for (int i = 0; i < 10; i++)
        round_all(&r, 50000);
    CHECK_EQ(r.s.mode, GUARD_DISARMED);
}

TEST(guard_cfg_valid_rules)
{
    struct guard_cfg c;
    guard_cfg_default(&c, 3);
    CHECK(guard_cfg_valid(&c));
    CHECK_EQ(c.ctrl_mc, 106000);
    CHECK_EQ(c.emerg_mc, 110000);
    CHECK_EQ(c.crit_mc, 115000);
    CHECK_EQ(c.crit_ms, 2000u);
    CHECK_EQ(c.hyst_mc, 5000);
    CHECK_EQ(c.down_ms, 500u);
    CHECK_EQ(c.up_ms, 1000u);
    CHECK_EQ(c.emg_down_ms, 200u);
    CHECK_EQ(c.plaus_lo_mc, 5000);
    CHECK_EQ(c.plaus_hi_mc, 130000);
    CHECK_EQ(c.max_age_ms, 3000);
    CHECK_EQ(c.arm_samples, 3);
    CHECK_EQ(c.clear_samples, 3);
    CHECK_EQ(c.hard_latch, 3);
    CHECK_EQ(c.nclusters, 3);
    for (u32 i = 0; i < GUARD_MAX_CLUSTERS; i++) {
        CHECK_EQ(c.cl[i].min_idx, 0);
        CHECK_EQ(c.cl[i].floor_idx, 2);
        CHECK_EQ(c.cl[i].ceil_idx, 4);
    }
    CHECK(!guard_cfg_valid(NULL));

#define BAD(stmt)                                                                                  \
    do {                                                                                           \
        guard_cfg_default(&c, 3);                                                                  \
        stmt;                                                                                      \
        CHECK(!guard_cfg_valid(&c));                                                               \
    } while (0)
#define OK(stmt)                                                                                   \
    do {                                                                                           \
        guard_cfg_default(&c, 3);                                                                  \
        stmt;                                                                                      \
        CHECK(guard_cfg_valid(&c));                                                                \
    } while (0)
    BAD(c.hyst_mc = 0);
    BAD(c.hyst_mc = -1);
    BAD(c.hyst_mc = 101000);                 /* ctrl - hyst == plaus_lo */
    OK(c.hyst_mc = 100999);
    BAD(c.ctrl_mc = INT32_MIN);             /* ctrl - hyst must not wrap */
    BAD(c.hyst_mc = INT32_MAX);
    BAD(c.emerg_mc = 106000);               /* ctrl == emerg */
    BAD(c.emerg_mc = 130001);               /* emerg > plaus_hi */
    BAD(c.crit_mc = 110000);               /* crit == emerg */
    BAD(c.crit_mc = 130001);               /* crit > plaus_hi */
    OK(c.crit_mc = 130000);
    BAD(c.crit_ms = 0);
    BAD(c.down_ms = 0);
    BAD(c.up_ms = 0);
    BAD(c.emg_down_ms = 0);
    BAD(c.nclusters = 0);
    BAD(c.nclusters = 5);
    OK(c.nclusters = 4);
    OK(c.nclusters = 1);
    BAD(c.cl[2].min_idx = 3);              /* min > floor */
    BAD(c.cl[1].floor_idx = 5);            /* floor > ceil */
    BAD(c.cl[0].ceil_idx = GUARD_CAP_NONE; c.cl[0].floor_idx = 2);
    OK(c.cl[3].min_idx = 9);               /* cluster 3 is not configured with nclusters 3 */
    OK(c.cl[0].min_idx = 4; c.cl[0].floor_idx = 4);
    BAD(c.arm_samples = 0);
    BAD(c.clear_samples = 0);
    BAD(c.hard_latch = 0);
#undef BAD
#undef OK
}

TEST(guard_cfg_turned_invalid_while_armed_is_emerg)
{
    struct rig r;
    rig_init(&r, 1);
    arm(&r);
    r.c.nclusters = 9; /* a corrupted cfg after arming: no threshold or index is trusted */
    round_all(&r, 50000);
    CHECK(r.s.cfg_bad);
    CHECK_EQ(r.s.mode, GUARD_EMERG);
    CHECK_EQ(r.s.hard_entries, 1);
    CHECK_EQ(r.s.t_eff_mc, INT32_MAX);
    for (u32 k = 0; k < GUARD_MAX_CLUSTERS; k++)
        CHECK_EQ(r.s.cap[k], 0);
    /* sticky: a restored cfg does not leave EMERG */
    guard_cfg_default(&r.c, 3);
    for (int i = 0; i < 10; i++)
        round_all(&r, 50000);
    CHECK_EQ(r.s.mode, GUARD_EMERG);
    CHECK_EQ(r.s.hard_entries, 1);
}

TEST(guard_null_cfg_while_armed_is_emerg)
{
    struct rig r;
    rig_init(&r, 1);
    arm(&r);
    r.now += 1000;
    r.in[0] = (struct guard_sample){.present = true, .mc = 50000, .t_ms = r.now};
    guard_step(&r.s, NULL, r.in, 1, r.now, true);
    CHECK_EQ(r.s.mode, GUARD_EMERG);
    for (u32 i = 0; i < GUARD_MAX_CLUSTERS; i++)
        CHECK_EQ(r.s.cap[i], 0);
    CHECK(r.s.cfg_bad);
    CHECK(r.s.latched);
    CHECK_EQ(r.s.hard_entries, 1);
}

/* ---- the pure PI pieces ---- */

TEST(guard_pi_loss_is_proportional_and_saturating)
{
    CHECK_EQ(GUARD_KP_MC, 4000);
    CHECK_EQ(GUARD_KI_DIV, 20000);
    CHECK_EQ(guard_pi_loss_midx(0, 0), 0);
    CHECK_EQ(guard_pi_loss_midx(4000, 0), 1000);      /* 1 idx per 4 C */
    CHECK_EQ(guard_pi_loss_midx(8000, 0), 2000);
    CHECK_EQ(guard_pi_loss_midx(4000, 500), 1500);    /* plus the integrator */
    CHECK_EQ(guard_pi_loss_midx(-4000, 500), 500);    /* cooling: P cannot push the cap up */
    CHECK_EQ(guard_pi_loss_midx(-4000, -500), 0);     /* the loss never goes negative */
    CHECK(guard_pi_loss_midx(2000000, 0) <= (s64)4 * 32 * 1000);
}

TEST(guard_i_advance_integrates_and_is_bounded)
{
    CHECK_EQ(guard_i_advance(0, 4000, 1000, 20), 200);   /* 1 idx per 5 s at 4 C */
    CHECK_EQ(guard_i_advance(0, 4000, 500, 20), 100);    /* proportional to dt */
    CHECK_EQ(guard_i_advance(0, -4000, 1000, 20), -200); /* it unwinds on cooling */
    CHECK_EQ(guard_i_advance(0, 4000, 0, 20), 0);
    CHECK_EQ(guard_i_advance(0, 4000, 60000, 20), 2000);     /* dt is capped at 10 s: 4000*10000/20000 */
    CHECK_EQ(guard_i_advance(19900, 4000, 1000, 20), 20000); /* clamped at +span*1000 */
    CHECK_EQ(guard_i_advance(-19900, -4000, 1000, 20), -20000);
}

TEST(guard_ctrl_want_clamps_floor_and_ceiling)
{
    struct guard_cfg c;
    guard_cfg_default(&c, 3);
    c.cl[2].ceil_idx = 18;
    c.cl[2].floor_idx = 8;
    CHECK_EQ(guard_ctrl_want(&c, 2, 18, 0, false), 18);         /* no loss: the base */
    CHECK_EQ(guard_ctrl_want(&c, 2, 18, 1000, false), 17);     /* one idx of loss */
    CHECK_EQ(guard_ctrl_want(&c, 2, 18, 9500, false), 8);      /* the floor binds under normal control */
    CHECK_EQ(guard_ctrl_want(&c, 2, 18, 10000, true), 8);      /* 10 idx of loss */
    CHECK_EQ(guard_ctrl_want(&c, 2, 18, 18000, true), 0);      /* EMERG ignores the floor */
    CHECK_EQ(guard_ctrl_want(&c, 2, 18, 0, true), 18);
    CHECK_EQ(guard_ctrl_want(&c, 2, 12, 0, false), 12);       /* never above the base */
    CHECK_EQ(guard_ctrl_want(&c, 2, 4, 0, false), 8);         /* below the floor: the floor binds */
    CHECK_EQ(guard_ctrl_want(&c, 2, 200, 1000000, true), 0);  /* the base clamps into range first, then the loss */
    c.cl[2].floor_idx = 30;                                    /* a floor above the ceiling is clamped to it */
    CHECK_EQ(guard_ctrl_want(&c, 2, 18, 9000, false), 18);
}

static void script(struct guard_state *s, struct guard_cfg *c)
{
    static const s32 temps[] = {80000, 80000, 80000, 106000, 99000, 99000, 99000, 110000, 70000,
                                0,     70000, 70000, 70000, 70000, 70000, 70000, 120000};
    struct guard_sample in[2];
    u64 now = 5000;
    guard_cfg_default(c, 3);
    guard_init(s, c);
    for (u32 i = 0; i < sizeof(temps) / sizeof(temps[0]); i++) {
        now += 1000;
        in[0] = (struct guard_sample){.present = temps[i] != 0, .mc = temps[i], .t_ms = now};
        in[1] = (struct guard_sample){.present = true, .mc = 60000, .t_ms = now - 500};
        guard_step(s, c, in, 2, now, true);
    }
}

TEST(guard_deterministic)
{
    struct guard_state a, b;
    struct guard_cfg ca, cb;
    memset(&a, 0x5a, sizeof(a));
    memset(&b, 0xa5, sizeof(b));
    script(&a, &ca);
    script(&b, &cb);
    CHECK_MEM(&a, &b, sizeof(a));
    CHECK_EQ(a.mode, GUARD_EMERG);
    CHECK_EQ(a.hard_entries, 2);
    CHECK(a.transitions > 0);
}

TEST(guard_defaults_are_the_owner_policy)
{
    CHECK_EQ(GUARD_CTRL_C, 106);
    CHECK_EQ(GUARD_EMERG_C, 110);
    CHECK_EQ(GUARD_CRIT_C, 115);
    CHECK_EQ(GUARD_HYST_C, 5);
    CHECK_EQ(GUARD_CTRL_DOWN_MS, 500u);
    CHECK_EQ(GUARD_CTRL_UP_MS, 1000u);
    CHECK_EQ(GUARD_EMERG_DOWN_MS, 200u);
    CHECK_EQ(GUARD_CRIT_MS, 2000u);
    CHECK_EQ(GUARD_CTRL_FLOOR_IDX_M, 8);
    CHECK_EQ(GUARD_CTRL_FLOOR_IDX_P, 8);
    CHECK_EQ(GUARD_I_DT_MAX_MS, 10000u);
}

/* ---- blind fallback (cpu-perf review 2026-11-18, safety item 1): a guard that stays blind for blind_ms steps every cluster
 * down one idx per down_ms to its floor (never below it, never an EMERG, never a latch) and lifts one idx per up_ms on good
 * rounds. ---- */

static void lts_cfg(struct rig *r)
{
    floors(r);
    r->c.cl[2].lts_idx = 11; /* the P cluster only */
    guard_init(&r->s, &r->c);
    r->now = 100000;
}

static void blind_round(struct rig *r, u32 dt)
{
    r->now += dt;
    r->in[0].present = false;
    guard_step(&r->s, &r->c, r->in, r->n, r->now, true);
}

TEST(guard_blind_default_cfg)
{
    struct guard_cfg c;
    guard_cfg_default(&c, 3);
    CHECK_EQ(c.blind_ms, GUARD_BLIND_MS);
    CHECK(c.blind_ms >= 1u);
    CHECK_EQ(c.lts_mc, 102000);
    for (u32 i = 0; i < 3; i++)
        CHECK_EQ(c.cl[i].lts_idx, GUARD_CAP_NONE);
    CHECK(guard_cfg_valid(&c));
    c.blind_ms = 0;
    CHECK(!guard_cfg_valid(&c));
}

TEST(guard_blind_steps_down_to_the_floor_and_holds_there)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    /* blindness shorter than blind_ms: still holding the ceilings */
    blind_round(&r, 500);
    CHECK_EQ(r.s.cap[2], 18);
    CHECK_EQ(r.s.cap[0], 14);
    /* well past blind_ms: one idx per down_ms toward the floor, never below it */
    u8 last2 = 18;
    for (int k = 0; k < 60; k++) {
        blind_round(&r, 500);
        CHECK(r.s.cap[2] <= last2);
        CHECK(last2 - r.s.cap[2] <= 1);
        last2 = r.s.cap[2];
        CHECK(r.s.cap[2] >= 8 && r.s.cap[0] >= 8 && r.s.cap[1] >= 8);
        CHECK_EQ(r.s.mode, GUARD_NORMAL); /* no manufactured emergency */
        CHECK_EQ(r.s.hard_entries, 0u);
        CHECK(!r.s.latched);
    }
    CHECK_EQ(r.s.cap[0], 8);
    CHECK_EQ(r.s.cap[1], 8);
    CHECK_EQ(r.s.cap[2], 8);
    CHECK(guard_blind_active(&r.s));
}

TEST(guard_blind_does_not_start_before_blind_ms)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    blind_round(&r, 400);
    blind_round(&r, 400);
    CHECK_EQ(r.s.cap[2], 18);
    CHECK(!guard_blind_active(&r.s));
    blind_round(&r, 400);
    CHECK(!guard_blind_active(&r.s)); /* 800 ms blind */
    blind_round(&r, 400); /* 1200 ms blind >= GUARD_BLIND_MS */
    CHECK(guard_blind_active(&r.s));
}

TEST(guard_blind_step_rate_is_down_ms)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    blind_round(&r, 100);
    blind_round(&r, GUARD_BLIND_MS); /* active now */
    u8 c0 = r.s.cap[2];
    blind_round(&r, GUARD_CTRL_DOWN_MS - 50u);
    CHECK_EQ(r.s.cap[2], c0); /* too soon for the next step */
    blind_round(&r, 100);
    CHECK_EQ(r.s.cap[2], c0 - 1);
}

TEST(guard_blind_lifts_stepwise_on_good_rounds)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    for (int k = 0; k < 40; k++)
        blind_round(&r, 500);
    CHECK_EQ(r.s.cap[2], 8);
    u8 prev = 8;
    int rounds = 0;
    while (r.s.cap[2] < 18 && rounds < 100) { /* good cool rounds: up one idx per up_ms, never a jump */
        round_all(&r, 80000);
        CHECK(r.s.cap[2] >= prev);
        CHECK(r.s.cap[2] - prev <= 1);
        prev = r.s.cap[2];
        rounds++;
    }
    CHECK_EQ(r.s.cap[2], 18);
    CHECK_EQ(r.s.cap[0], 14);
    CHECK(rounds >= 10); /* 10 idx at 1 s each */
    CHECK(!guard_blind_active(&r.s));
    CHECK_EQ(r.s.mode, GUARD_NORMAL);
}

TEST(guard_blind_good_round_resets_the_blind_clock)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    blind_round(&r, 700);
    round_all(&r, 80000); /* a good round: the blind clock restarts */
    blind_round(&r, 700);
    CHECK(!guard_blind_active(&r.s));
    CHECK_EQ(r.s.cap[2], 18);
}

TEST(guard_blind_in_ctrl_takes_the_lower_of_controller_and_floor)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    round_all(&r, 107000); /* CTRL */
    round_all(&r, 107000);
    u8 cap = r.s.cap[2];
    for (int k = 0; k < 60; k++)
        blind_round(&r, 500);
    CHECK_EQ(r.s.mode, GUARD_CTRL);
    CHECK(r.s.cap[2] <= cap);
    CHECK_EQ(r.s.cap[2], 8);
}

TEST(guard_blind_never_raises_a_cap_below_the_floor)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    round_all(&r, 111000); /* EMERG */
    for (int k = 0; k < 40; k++)
        round_all(&r, 111000);
    u8 low = r.s.cap[2];
    CHECK(low < 8);
    for (int k = 0; k < 40; k++) {
        blind_round(&r, 500);
        CHECK(r.s.cap[2] <= low); /* blindness holds the EMERG cap, it does not lift it to the floor */
    }
}

TEST(guard_blind_disarmed_controls_nothing)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    for (int k = 0; k < 20; k++)
        blind_round(&r, 500);
    CHECK_EQ(r.s.mode, GUARD_DISARMED);
    CHECK_EQ(r.s.cap[2], GUARD_CAP_NONE);
    CHECK(!guard_blind_active(&r.s));
}

TEST(guard_blind_n0_round_counts_as_blind)
{
    struct rig r;
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    for (int k = 0; k < 20; k++) {
        r.now += 500;
        guard_step(&r.s, &r.c, r.in, 0, r.now, true);
    }
    CHECK_EQ(r.s.cap[2], 8);
}

/* ---- LTS voltage cap (ioreg lts-clpc-voltage {978 mV, 102.0 C, PACC}): t_eff >= 102 C caps P at idx 11 ---- */

TEST(guard_lts_caps_p_at_102c_in_normal)
{
    struct rig r;
    rig_init(&r, 1);
    lts_cfg(&r);
    arm(&r);
    round_all(&r, 101999);
    CHECK_EQ(r.s.cap[2], 18);
    round_all(&r, 102000);
    CHECK_EQ(r.s.mode, GUARD_NORMAL);
    CHECK_EQ(r.s.cap[2], 11);
    CHECK_EQ(r.s.cap[0], 14); /* the M clusters carry no LTS cap */
    CHECK_EQ(r.s.cap[1], 14);
}

TEST(guard_lts_hysteresis_and_release)
{
    struct rig r;
    rig_init(&r, 1);
    lts_cfg(&r);
    arm(&r);
    round_all(&r, 103000);
    CHECK_EQ(r.s.cap[2], 11);
    round_all(&r, 100500); /* inside the 2 C band: stays capped */
    CHECK_EQ(r.s.cap[2], 11);
    round_all(&r, 99999);
    CHECK_EQ(r.s.cap[2], 18);
}

TEST(guard_lts_min_with_controller_cap)
{
    struct rig r;
    rig_init(&r, 1);
    lts_cfg(&r);
    arm(&r);
    for (int k = 0; k < 40; k++)
        round_all(&r, 109000); /* CTRL pulls P down to the floor idx 8 */
    CHECK(r.s.cap[2] <= 11);
    CHECK_EQ(r.s.cap[2], r.s.pcap[2] < 11 ? r.s.pcap[2] : 11);
    CHECK(r.s.pcap[2] < 18);
}

TEST(guard_lts_holds_through_blindness)
{
    struct rig r;
    rig_init(&r, 1);
    lts_cfg(&r);
    arm(&r);
    round_all(&r, 103000);
    blind_round(&r, 500);
    CHECK_EQ(r.s.cap[2], 11);
}

TEST(guard_lts_never_below_the_floor_and_never_when_unset)
{
    struct rig r;
    rig_init(&r, 1);
    lts_cfg(&r);
    r.c.cl[2].lts_idx = 3; /* under the floor idx 8: the floor wins */
    guard_init(&r.s, &r.c);
    r.now = 100000;
    arm(&r);
    round_all(&r, 103000);
    CHECK_EQ(r.s.cap[2], 8);
    /* unset: no cap */
    rig_init(&r, 1);
    floors(&r);
    arm(&r);
    round_all(&r, 103000);
    CHECK_EQ(r.s.cap[2], 18);
}

TEST(guard_lts_cfg_validity)
{
    struct guard_cfg c;
    guard_cfg_default(&c, 3);
    c.cl[2].lts_idx = 11;
    CHECK(guard_cfg_valid(&c));
    c.lts_mc = c.emerg_mc; /* the LTS line must lie below the emergency */
    CHECK(!guard_cfg_valid(&c));
    c.lts_mc = 102000;
    c.cl[2].lts_idx = 11; /* above the (default) ceiling 4: valid, simply no effect */
    CHECK(guard_cfg_valid(&c));
}

TEST(guard_lts_disarmed_controls_nothing)
{
    struct rig r;
    rig_init(&r, 1);
    lts_cfg(&r);
    round_all(&r, 103000);
    CHECK_EQ(r.s.mode, GUARD_DISARMED);
    CHECK_EQ(r.s.cap[2], GUARD_CAP_NONE);
}
