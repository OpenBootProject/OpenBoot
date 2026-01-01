// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* INPUT_SVC=tick: the guest CPU list in both modes, the last-run gate, the trylock, the per-run work bound and the accounting of the
 * tick-hosted service run (input_svc_tick.c); built twice, with and without -DINPUT_SVC_TICK (test_svctick_on.c). */
#include <pthread.h>
#include <string.h>
#include <time.h>
#include "dbg_test.h"
#include "el2_obhid.h"
#include "input_ring.h"
#include "input_svc_tick.h"
#include "smp_cfg.h"

#define PERIOD 48000u /* 2 ms at 24 MHz */

/* ---- the fake clock and work ---- */
static u64 g_now, g_step;
static u32 g_backlog, g_rounds, g_late, g_nested_calls;
static struct input_svc_tick g_t;
static struct input_status g_s;

static u64 f_now(void)
{
    u64 v = g_now;

    g_now += g_step;
    return v;
}

static u32 f_round(void *ctx)
{
    (void)ctx;
    g_rounds++;
    if (!g_backlog)
        return 0;
    g_backlog--;
    return 1;
}

static void f_late(void *ctx)
{
    (void)ctx;
    g_late++;
}

static const struct input_svc_ops g_ops = {f_now, f_round, f_late, 0};

static void reset(void)
{
    memset(&g_t, 0, sizeof g_t);
    memset(&g_s, 0, sizeof g_s);
    g_now = 1000;
    g_step = 0;
    g_backlog = g_rounds = g_late = g_nested_calls = 0;
}

static u32 run(void)
{
    return input_svc_tick_run(&g_t, &g_s, &g_ops, PERIOD);
}

/* ---- guest CPU list and service core, both modes ---- */
TEST(core_mode_guest_list_is_sixteen_with_service_cpu16) {
    bool a[18];
    int svc, n;

    for (int i = 0; i < 18; i++)
        a[i] = true;
    svc = input_svc_pick_cpu(false, 18, 0, 17, a);
    n = smp_guest_cpus(18, 0, 17, svc, a, 0);
    CHECK_EQ(svc, 16);
    CHECK_EQ(n, 16);
    CHECK_EQ(svc, input_pick_cpu(18, 0, 17, a)); /* the `core` mode is input_pick_cpu itself */
    /* every alive pattern: the core mode returns what input_pick_cpu returns */
    for (int dead = -1; dead < 18; dead++) {
        for (int i = 0; i < 18; i++)
            a[i] = i != dead;
        CHECK_EQ(input_svc_pick_cpu(false, 18, 0, 17, a), input_pick_cpu(18, 0, 17, a));
        CHECK_EQ(input_svc_pick_cpu(false, 18, 0, -1, a), input_pick_cpu(18, 0, -1, a));
    }
}

TEST(tick_mode_guest_list_is_seventeen_and_service_index_is_minus_one) {
    bool a[18];
    int svc, n;

    for (int i = 0; i < 18; i++)
        a[i] = true;
    svc = input_svc_pick_cpu(true, 18, 0, 17, a);
    n = smp_guest_cpus(18, 0, 17, svc, a, 0);
    CHECK_EQ(svc, -1); /* ServiceCpuIndex of the handoff */
    CHECK_EQ(n, 17);   /* every core below the debug core; the handoff producer takes it (uefi/tests/test_handoff_producer.c) */
    CHECK_EQ(smp_guest_cpus(18, 0, 17, svc, a, 4), 4); /* EL2_GUEST_CPUS=N still caps */
    CHECK_EQ(smp_guest_cpus(18, 0, 17, svc, a, 17), 17);
    a[9] = false;
    CHECK_EQ(smp_guest_cpus(18, 0, 17, input_svc_pick_cpu(true, 18, 0, 17, a), a, 0), 9); /* the alive prefix still has no holes */
    a[9] = true;
    a[16] = false; /* the 17th core did not start: the guest is the 16 that did */
    CHECK_EQ(smp_guest_cpus(18, 0, 17, input_svc_pick_cpu(true, 18, 0, 17, a), a, 0), 16);
    for (int i = 0; i < 18; i++)
        a[i] = i == 0;
    CHECK_EQ(smp_guest_cpus(18, 0, 17, input_svc_pick_cpu(true, 18, 0, 17, a), a, 0), 1);
}

TEST(build_mode_constant) {
#ifdef INPUT_SVC_TICK
    CHECK(INPUT_SVC_IS_TICK);
#else
    CHECK(!INPUT_SVC_IS_TICK);
#endif
}

/* ---- the last-run gate ---- */
TEST(gate_two_vcpus_one_runs_one_skips_and_it_reopens) {
    reset();
    CHECK_EQ(run(), INPUT_SVC_TICK_RAN); /* vCPU A ticks */
    CHECK_EQ(g_rounds, 1);
    g_now += 100; /* vCPU B ticks 100 clock ticks later: inside the period */
    CHECK_EQ(run(), INPUT_SVC_TICK_GATED);
    CHECK_EQ(g_rounds, 1);
    CHECK_EQ(g_s.ext.tick.gated, 1);
    CHECK_EQ(g_s.ext.tick.runs, 1);
    g_now = 1000 + PERIOD - 1; /* one tick short */
    CHECK_EQ(run(), INPUT_SVC_TICK_GATED);
    g_now = 1000 + PERIOD; /* the gate reopens */
    CHECK_EQ(run(), INPUT_SVC_TICK_RAN);
    CHECK_EQ(g_rounds, 2);
    CHECK_EQ(g_s.ext.tick.runs, 2);
    CHECK_EQ(g_s.ext.tick.gated, 2);
    CHECK_EQ(g_late, 2);
}

TEST(gate_stays_closed_when_a_later_run_is_already_stamped) {
    reset();
    g_t.last = 5000; /* another vCPU stamped a run after this one read its clock (now 1000) */
    CHECK_EQ(run(), INPUT_SVC_TICK_GATED);
    CHECK_EQ(g_rounds, 0);
}

static u64 g_race_calls;
static struct input_svc_tick *g_race_t;

static u64 race_now(void)
{
    if (++g_race_calls == 2) /* between the first look and the lock another vCPU completes a run */
        g_race_t->last = 100000;
    return 100000;
}

TEST(gate_is_looked_at_again_under_the_lock) {
    struct input_svc_ops ops = {race_now, f_round, f_late, 0};

    reset();
    g_race_calls = 0;
    g_race_t = &g_t;
    CHECK_EQ(input_svc_tick_run(&g_t, &g_s, &ops, PERIOD), INPUT_SVC_TICK_GATED);
    CHECK_EQ(g_rounds, 0);
    CHECK_EQ(g_t.lock, 0); /* the lock is let go again */
    CHECK_EQ(g_s.ext.tick.gated, 1);
}

static volatile int g_inside, g_overlap;
static u64 real_now(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 24000000u + (u64)ts.tv_nsec * 24u / 1000u; /* 24 MHz */
}

static u32 overlap_round(void *ctx)
{
    (void)ctx;
    if (__atomic_fetch_add(&g_inside, 1, __ATOMIC_ACQ_REL))
        g_overlap = 1;
    for (volatile int i = 0; i < 200; i++)
        ;
    __atomic_fetch_sub(&g_inside, 1, __ATOMIC_ACQ_REL);
    return 0;
}

static struct input_svc_ops g_real_ops = {real_now, overlap_round, f_late, 0};

static void *worker(void *arg)
{
    u32 *runs = arg;

    for (u32 k = 0; k < 200000; k++)
        if (input_svc_tick_run(&g_t, &g_s, &g_real_ops, PERIOD) == INPUT_SVC_TICK_RAN)
            (*runs)++;
    return 0;
}

TEST(four_threads_never_run_inside_together_and_runs_follow_the_period) {
    pthread_t th[4];
    u32 runs[4] = {0}, total = 0;
    u64 t0, t1;

    reset();
    g_inside = g_overlap = 0;
    t0 = real_now();
    for (int i = 0; i < 4; i++)
        pthread_create(&th[i], 0, worker, &runs[i]);
    for (int i = 0; i < 4; i++) {
        pthread_join(th[i], 0);
        total += runs[i];
    }
    t1 = real_now();
    CHECK(!g_overlap);
    CHECK_EQ(g_s.ext.tick.runs, total);
    CHECK(total >= 1);
    CHECK(total <= (t1 - t0) / PERIOD + 1); /* never more than one per period, whatever the thread count */
    CHECK_EQ(g_s.ext.tick.gated + g_s.ext.tick.busy + total, 4u * 200000u); /* every call is one of the three outcomes */
}

/* ---- the trylock ---- */
TEST(trylock_held_elsewhere_is_counted_and_never_waited_for) {
    reset();
    g_t.lock = 1; /* another vCPU is inside; the gate is open (no run yet) */
    CHECK_EQ(run(), INPUT_SVC_TICK_BUSY); /* returns: a spin here would hang the test */
    CHECK_EQ(g_s.ext.tick.busy, 1);
    CHECK_EQ(g_rounds, 0);
    CHECK_EQ(g_late, 0);
    CHECK_EQ(g_t.lock, 1); /* not ours: left held */
    CHECK_EQ(run(), INPUT_SVC_TICK_BUSY);
    CHECK_EQ(g_s.ext.tick.busy, 2);
    g_t.lock = 0; /* the holder is done: the next tick runs */
    CHECK_EQ(run(), INPUT_SVC_TICK_RAN);
    CHECK_EQ(g_s.ext.tick.busy, 2);
}

static u32 nested_round(void *ctx)
{
    (void)ctx;
    g_nested_calls++;
    g_now += 10 * PERIOD; /* another vCPU ticks while this one is inside, long after the gate would be open */
    CHECK_EQ(input_svc_tick_run(&g_t, &g_s, &g_ops, PERIOD), INPUT_SVC_TICK_BUSY);
    return 0;
}

TEST(a_tick_during_a_run_is_busy_not_nested) {
    struct input_svc_ops ops = {f_now, nested_round, f_late, 0};

    reset();
    CHECK_EQ(input_svc_tick_run(&g_t, &g_s, &ops, PERIOD), INPUT_SVC_TICK_RAN);
    CHECK_EQ(g_nested_calls, 1);
    CHECK_EQ(g_s.ext.tick.busy, 1);
    CHECK_EQ(g_t.lock, 0); /* released after the run */
}

/* ---- the work bound ---- */
TEST(a_run_takes_at_most_the_round_bound_of_a_long_backlog) {
    reset();
    g_backlog = 100;
    CHECK_EQ(run(), INPUT_SVC_TICK_RAN);
    CHECK_EQ(g_rounds, INPUT_SVC_TICK_ROUNDS); /* then back to the guest */
    CHECK_EQ(g_backlog, 100 - INPUT_SVC_TICK_ROUNDS);
    CHECK_EQ(g_s.ext.tick.bound, 1);
    CHECK_EQ(g_late, 1); /* the PHY-kick poll still runs once */
    g_now += PERIOD;
    CHECK_EQ(run(), INPUT_SVC_TICK_RAN); /* the rest waits for the next run, which takes its share */
    CHECK_EQ(g_backlog, 100 - 2 * INPUT_SVC_TICK_ROUNDS);
    CHECK_EQ(g_s.ext.tick.bound, 2);
}

TEST(an_idle_run_is_one_round_and_a_short_backlog_is_no_bound_hit) {
    reset();
    CHECK_EQ(run(), INPUT_SVC_TICK_RAN);
    CHECK_EQ(g_rounds, 1); /* nothing arrived: one look, no more */
    CHECK_EQ(g_s.ext.tick.bound, 0);
    g_now += PERIOD;
    g_backlog = 1;
    g_rounds = 0;
    CHECK_EQ(run(), INPUT_SVC_TICK_RAN);
    CHECK_EQ(g_rounds, 2); /* one with work, one that found none */
    CHECK_EQ(g_backlog, 0);
    CHECK_EQ(g_s.ext.tick.bound, 0);
}

TEST(round_bound_keeps_a_frame_rate_the_fifo_needs) {
    /* each round takes at most 2 frames (the old loop); touch is ~125 frames/s: even a lone vCPU0 tick (10 ms) takes 6 per run = 600/s,
     * and the gate allows at most 1e6/PERIOD_US runs per second in total */
    CHECK(INPUT_SVC_TICK_ROUNDS * 2 * (1000000u / 10000u) >= 4 * 125);
    CHECK(INPUT_SVC_TICK_PERIOD_US <= 5000u);
    CHECK(INPUT_SVC_TICK_ROUNDS >= 1 && INPUT_SVC_TICK_ROUNDS <= 4);
}

/* ---- accounting ---- */
TEST(accounting_counts_time_gap_and_heartbeat) {
    reset();
    g_step = 7; /* every clock read advances 7 ticks: the run reads it at start, before the gate re-look, after the rounds and at the end */
    CHECK_EQ(run(), INPUT_SVC_TICK_RAN);
    CHECK_EQ(g_s.ext.tick.runs, 1);
    CHECK(g_s.ext.tick.ticks_max > 0);
    CHECK_EQ(g_s.ext.tick.ticks_sum, g_s.ext.tick.ticks_max);
    CHECK_EQ(g_s.ext.core.svc_calls, 1);
    CHECK(g_s.ext.core.svc_ticks_max > 0);
    CHECK(g_s.ext.core.svc_ticks_max <= g_s.ext.tick.ticks_max); /* the service rounds are part of the whole run */
    CHECK_EQ(g_s.core_hb, 1);
    CHECK(g_s.core_hb_t != 0);
    CHECK_EQ(g_s.ext.core.gap_ticks_max, 0); /* the first run has no predecessor */
    g_now += 3 * PERIOD;
    CHECK_EQ(run(), INPUT_SVC_TICK_RAN);
    CHECK(g_s.ext.core.gap_ticks_max >= 3 * PERIOD); /* the gap between two run starts: the figure the FIFO slack is read against */
    CHECK_EQ(g_s.core_hb, 2);
    CHECK_EQ(g_s.ext.tick.ticks_sum >= g_s.ext.tick.ticks_max, 1);
    /* nothing else of the page is touched: the command ring is not polled in the tick path */
    CHECK_EQ(g_s.cmd_tail, 0);
}

/* ---- the obhid claim taken inline on the claimant's hvc ---- */
#define CLAIM_BOUND 10u

static u32 g_claim_rounds;
static u64 g_release_at; /* the clock value at which a running round on another vCPU lets the lock go; 0: never */

/* the round of el2_input_svc.c: the claim check first, MTP only without one */
static u32 claim_round(void *ctx)
{
    struct input_status *s = ctx;

    if (el2_obhid_claim_take(s))
        return 0;
    g_claim_rounds++;
    return 0;
}

static u64 claim_now(void)
{
    u64 v = g_now++;

    if (g_release_at && v >= g_release_at)
        g_t.lock = 0;
    return v;
}

static void claim_reset(void)
{
    reset();
    g_claim_rounds = 0;
    g_release_at = 0;
    g_s.state = INPUT_STATE_SERVICED;
    g_s.claim_req = OBHID_REQ_RAISED; /* the claimant raised it before calling */
}

TEST(claim_inline_takes_when_free) {
    struct input_svc_ops ops = {f_now, claim_round, f_late, &g_s};

    claim_reset();
    CHECK_EQ(input_svc_claim_inline(&g_t, &g_s, claim_now, CLAIM_BOUND), 0);
    CHECK_EQ(g_s.claim_req, OBHID_REQ_TAKEN);
    CHECK_EQ(g_s.state, INPUT_STATE_HANDED);
    CHECK_EQ(g_t.lock, 0); /* let go again */
    g_now += PERIOD; /* the gate is open: a following run happens, and does no MTP round */
    CHECK_EQ(input_svc_tick_run(&g_t, &g_s, &ops, PERIOD), INPUT_SVC_TICK_RAN);
    CHECK_EQ(g_claim_rounds, 0);
}

TEST(claim_inline_waits_for_running_round) {
    claim_reset();
    g_t.lock = 1; /* a round on another vCPU is running */
    g_release_at = 1000 + 3; /* it ends at tick 3 of 10 */
    CHECK_EQ(input_svc_claim_inline(&g_t, &g_s, claim_now, CLAIM_BOUND), 0);
    CHECK_EQ(g_s.state, INPUT_STATE_HANDED);
    CHECK_EQ(g_t.lock, 0);
    CHECK(g_now < 1000 + CLAIM_BOUND); /* it did not wait out the bound */
}

TEST(claim_inline_a_run_took_it_meanwhile_counts) {
    claim_reset();
    g_t.lock = 1;
    g_s.claim_req = OBHID_REQ_TAKEN; /* the running round took the claim between two rounds */
    g_s.state = INPUT_STATE_HANDED;
    CHECK_EQ(input_svc_claim_inline(&g_t, &g_s, claim_now, CLAIM_BOUND), 0); /* withdrawal loses to TAKEN: the claim stands */
    CHECK_EQ(g_s.claim_req, OBHID_REQ_TAKEN);
}

TEST(claim_inline_busy_only_after_bound) {
    struct input_svc_ops ops = {f_now, claim_round, f_late, &g_s};
    u64 start;

    claim_reset();
    g_t.lock = 1; /* never released */
    start = g_now;
    CHECK_EQ(input_svc_claim_inline(&g_t, &g_s, claim_now, CLAIM_BOUND), OBHID_CLAIM_BUSY);
    CHECK_EQ(g_now, start + CLAIM_BOUND + 1); /* the call read the clock at the start, then once per spin, and stopped at exactly the bound */
    CHECK_EQ(g_s.claim_req, OBHID_REQ_NONE); /* withdrawn */
    CHECK_EQ(g_s.state, INPUT_STATE_SERVICED);
    CHECK_EQ(g_t.lock, 1); /* not ours to let go */
    g_t.lock = 0; /* the stuck round ends: the runs go on servicing MTP */
    g_now += PERIOD;
    CHECK_EQ(input_svc_tick_run(&g_t, &g_s, &ops, PERIOD), INPUT_SVC_TICK_RAN);
    CHECK_EQ(g_claim_rounds, 1);
}

TEST(claim_inline_other_claimant_withdrew_is_busy) {
    claim_reset();
    g_s.claim_req = OBHID_REQ_NONE; /* another claimant withdrew the shared request while this one waited */
    CHECK_EQ(input_svc_claim_inline(&g_t, &g_s, claim_now, CLAIM_BOUND), OBHID_CLAIM_BUSY);
    CHECK_EQ(g_s.state, INPUT_STATE_SERVICED); /* nothing handed */
    CHECK_EQ(g_t.lock, 0);
}
