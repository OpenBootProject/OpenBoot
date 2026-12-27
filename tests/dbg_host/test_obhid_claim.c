// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The obhid claim hypercall (EL2_HVC_FID_OBHID_CLAIM) and the end of EL2's MTP service after it, with both service hosts:
 *   - the dedicated service core (INPUT_SVC=core, input_loop.c): a fake core whose round is input_core_main's round order, the claim
 *     check first, then the MTP work; a taken claim parks it (it keeps only the PHY-kick poll between its wfi waits);
 *   - the vCPU-tick service run (INPUT_SVC=tick, a development stream 8774620, not in this tree): a model of its run contract
 *     (input_svc_tick.c: gate, one trylock, at most INPUT_SVC_TICK_ROUNDS rounds, then the PHY-kick poll) whose MTP round makes the
 *     claim check first (the one-line hook el2_obhid.h names for svc_round; check_mtp_quiet.sh requires it once el2_input_svc.c exists).
 * The claim spins on a fake clock (el2_obhid_clock below); the fake host runs between two of its state reads, as another core would.
 * The race_* tests run the same hosts on real threads against the claim on a real clock. */
#include <pthread.h>
#include <string.h>
#include <time.h>
#include "dbg_test.h"
#include "el2_guest_cfg.h"
#include "edk2_usbpt.h"
#include "el2_obhid.h"
#include "input_ring.h"
#include "input_status.h"
#include "mtfw_load.h"

#define HZ 24000000ULL /* any counter frequency; ms below are HZ / 1000 ticks */
#define MS (HZ / 1000)

static struct input_status st;
static u64 fake_t, fake_step;
static u32 nclock;
static void (*between)(u32 n); /* the other core: runs at every clock read of the spin, n = 1, 2, ... */
static bool real_clock;        /* the race tests: CLOCK_MONOTONIC in ns, the host runs on its own threads */

u64 el2_obhid_clock(void)
{
    if (real_clock) {
        struct timespec t;

        clock_gettime(CLOCK_MONOTONIC, &t);
        return (u64)t.tv_sec * 1000000000ULL + (u64)t.tv_nsec;
    }
    fake_t += fake_step;
    nclock++;
    if (between)
        between(nclock);
    return fake_t;
}

static void page(u32 state, s32 cpu)
{
    memset(&st, 0, sizeof st);
    st.magic = INPUT_STATUS_MAGIC;
    st.version = INPUT_STATUS_VERSION;
    st.state = state;
    st.cpu = cpu;
    fake_t = 1000 * MS;
    fake_step = MS / 10;
    nclock = 0;
    between = 0;
}

/* ---- the dedicated service core ---- */

static u32 core_rounds, core_mtp, core_kick, core_mtp_after_handed;
static bool core_parked;

/* One wake of the fake service core: the order of input_core_main's loop (claim check, then the MTP round), and the parked loop
 * (wait, PHY-kick poll) once it is parked. */
static void core_round(void)
{
    core_rounds++;
    if (core_parked || el2_obhid_claim_take(&st)) {
        core_parked = true;
        core_kick++;
        return;
    }
    if (st.state == INPUT_STATE_HANDED)
        core_mtp_after_handed++;
    core_mtp++;
}

static void core_reset(void)
{
    core_rounds = core_mtp = core_kick = core_mtp_after_handed = 0;
    core_parked = false;
}

static void core_on_third_read(u32 n)
{
    if (n == 2) /* between the 2nd and the 3rd state read */
        core_round();
}

static void core_every_read(u32 n)
{
    (void)n;
    core_round();
}

TEST(claim_serviced_hands_over) {
    page(INPUT_STATE_SERVICED, 16);
    core_reset();
    core_round(); /* serviced before the claim */
    CHECK_EQ(core_mtp, 1);
    between = core_on_third_read;
    CHECK_EQ(el2_obhid_claim(&st, fake_t, HZ), 0);
    CHECK_EQ(st.claim_req, 2);
    CHECK_EQ(st.state, INPUT_STATE_HANDED);
    CHECK_EQ(nclock, 2); /* the 3rd read saw HANDED: no clock read after it */
    CHECK(core_parked);
    CHECK_EQ(st.claim_rc, 0);
    CHECK_EQ(st.claimed, 1);
    CHECK_EQ(st.claim_ms, 1000);
}

TEST(claim_core_never_answers) {
    u64 t0;

    page(INPUT_STATE_SERVICED, 16);
    t0 = fake_t;
    CHECK_EQ(el2_obhid_claim(&st, t0, HZ), OBHID_CLAIM_BUSY);
    CHECK_EQ(fake_t - t0, 5 * MS); /* exactly 5 ms of counter time (plan P:T10: OBHID_CLAIM_SPIN_MS 5) */
    CHECK_EQ(st.claim_req, 0); /* withdrawn: the host keeps servicing as before */
    CHECK_EQ(st.state, INPUT_STATE_SERVICED);
    CHECK_EQ((s32)st.claim_rc, OBHID_CLAIM_BUSY);
}

TEST(claim_core_parks_and_never_services_again) {
    page(INPUT_STATE_SERVICED, 16);
    core_reset();
    between = core_every_read;
    CHECK_EQ(el2_obhid_claim(&st, fake_t, HZ), 0);
    for (int i = 0; i < 100; i++)
        core_round();
    CHECK_EQ(core_mtp, 0);
    CHECK_EQ(core_mtp_after_handed, 0);
    CHECK(core_parked);
    CHECK_EQ(core_kick, core_rounds); /* parked: only the wait and the PHY-kick poll */
    CHECK_EQ(st.state, INPUT_STATE_HANDED);
}

/* The core answers at the clock read that crosses the deadline (5 ms in 0.1 ms steps: the 50th read): the last look counts it. */
static void core_at_deadline(u32 n)
{
    if (n == 50)
        core_round();
}

TEST(claim_answer_at_the_deadline_counts) {
    page(INPUT_STATE_SERVICED, 16);
    core_reset();
    between = core_at_deadline;
    CHECK_EQ(el2_obhid_claim(&st, fake_t, HZ), 0);
    CHECK_EQ(nclock, 50);
    CHECK(core_parked);
}

/* A core that answers late: the claim returned BUSY and withdrew the request, so the core keeps servicing MTP (no park); a second claim
 * raises it again and returns 0 once the core takes it. */
TEST(claim_busy_then_core_answers) {
    u32 ms, mtp;

    page(INPUT_STATE_SERVICED, 16);
    core_reset();
    CHECK_EQ(el2_obhid_claim(&st, fake_t, HZ), OBHID_CLAIM_BUSY);
    ms = st.claim_ms;
    CHECK_EQ(st.claim_req, 0);
    core_round();
    core_round();
    CHECK(!core_parked);
    CHECK_EQ(core_mtp, 2); /* still servicing */
    CHECK_EQ(st.state, INPUT_STATE_SERVICED);
    mtp = core_mtp;
    fake_t += 50 * MS;
    between = core_on_third_read; /* the core answers the second claim */
    nclock = 0;
    CHECK_EQ(el2_obhid_claim(&st, fake_t, HZ), 0);
    CHECK(core_parked);
    CHECK_EQ(core_mtp, mtp); /* the round that answered took the claim and did no MTP */
    CHECK_EQ(st.state, INPUT_STATE_HANDED);
    CHECK_EQ(st.claim_ms, ms);                    /* first call only */
    CHECK_EQ((s32)st.claim_rc, OBHID_CLAIM_BUSY); /* first call only */
}

/* The host takes the claim at the read that crosses the deadline but writes HANDED only at its next read (it is between the swap and
 * the store): the withdrawal loses, the claim waits for HANDED and returns 0, never BUSY. */
static bool taken_pending;
static void core_takes_late(u32 n)
{
    u8 req = OBHID_REQ_RAISED;

    if (n == 50) { /* the deadline read: the host's swap RAISED -> TAKEN, its HANDED store comes later */
        if (__atomic_compare_exchange_n(&st.claim_req, &req, OBHID_REQ_TAKEN, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            taken_pending = true;
    } else if (n == 51 && taken_pending) {
        st.state = INPUT_STATE_HANDED;
        core_parked = true;
    }
}

TEST(claim_withdraw_loses_to_take) {
    page(INPUT_STATE_SERVICED, 16);
    core_reset();
    taken_pending = false;
    between = core_takes_late;
    CHECK_EQ(el2_obhid_claim(&st, fake_t, HZ), 0);
    CHECK(taken_pending);
    CHECK_EQ(st.state, INPUT_STATE_HANDED);
    CHECK_EQ(st.claim_req, OBHID_REQ_TAKEN);
    CHECK_EQ(st.claim_rc, 0);
}

/* Two overlapping claimants, no host answering: another claimant withdraws the shared request just before this one's own withdrawal.
 * The lost swap reads NONE, so no host took anything: BUSY, state unchanged, a bounded number of clock reads (no wait for a HANDED
 * that nobody writes). */
static void other_claimant_withdraws(u32 n)
{
    u8 req = OBHID_REQ_RAISED;

    if (n == 49) /* before the deadline read */
        __atomic_compare_exchange_n(&st.claim_req, &req, OBHID_REQ_NONE, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

TEST(claim_overlapping_claimant_withdraws) {
    page(INPUT_STATE_SERVICED, 16);
    between = other_claimant_withdraws;
    CHECK_EQ(el2_obhid_claim(&st, fake_t, HZ), OBHID_CLAIM_BUSY);
    CHECK_EQ(st.state, INPUT_STATE_SERVICED);
    CHECK_EQ(st.claim_req, 0);
    CHECK(nclock < 100);
    CHECK_EQ((s32)st.claim_rc, OBHID_CLAIM_BUSY);
}

/* The take's compare-and-swap: a claimant withdraws between the host's load and its swap. The take must lose: false, state SERVICED,
 * and the next core round does MTP. (A plain store of TAKEN would hand the device after the claimant was told BUSY.) */
static void hook_withdraw(struct input_status *s)
{
    __atomic_store_n(&s->claim_req, OBHID_REQ_NONE, __ATOMIC_RELEASE);
}

TEST(claim_take_loses_to_withdraw) {
    page(INPUT_STATE_SERVICED, 16);
    core_reset();
    st.claim_req = OBHID_REQ_RAISED;
    el2_obhid_take_hook = hook_withdraw;
    CHECK(!el2_obhid_claim_take(&st));
    el2_obhid_take_hook = 0;
    CHECK_EQ(st.state, INPUT_STATE_SERVICED);
    CHECK_EQ(st.claim_req, OBHID_REQ_NONE);
    core_round();
    CHECK_EQ(core_mtp, 1);
    CHECK(!core_parked);
}

/* STARTING: input_handover gave up waiting for the core (input_core.c, smp_call4_bounded), but the core may still start. It has done
 * no MTP round yet (input_core_main's first round follows its start), so the claim hands the device at once (compare-and-swap
 * STARTING -> HANDED, after claim_req is raised) and does not spin; a core that starts later finds HANDED in el2_obhid_core_start
 * and parks before any round. */
TEST(claim_starting_core_never_starts) {
    page(INPUT_STATE_STARTING, 16);
    CHECK_EQ(el2_obhid_claim(&st, fake_t, HZ), 0);
    CHECK_EQ(st.state, INPUT_STATE_HANDED);
    CHECK_EQ(st.claim_req, 1);
    CHECK_EQ(nclock, 0); /* no spin: nothing to wait for */
    CHECK_EQ(st.claim_rc, 0);
}

TEST(claim_starting_core_starts_late_and_parks) {
    page(INPUT_STATE_STARTING, 16);
    core_reset();
    CHECK_EQ(el2_obhid_claim(&st, fake_t, HZ), 0);
    CHECK(!el2_obhid_core_start(&st)); /* input_core_main parks here, before its first round */
    CHECK_EQ(st.state, INPUT_STATE_HANDED);
    CHECK_EQ(core_mtp, 0);
}

/* No claim: the core's start is today's `state = SERVICED`, and its rounds service MTP. */
TEST(core_start_without_a_claim_services) {
    page(INPUT_STATE_STARTING, 16);
    core_reset();
    CHECK(el2_obhid_core_start(&st));
    CHECK_EQ(st.state, INPUT_STATE_SERVICED);
    core_round();
    CHECK_EQ(core_mtp, 1);
    CHECK(!core_parked);
}

/* The core won the race (SERVICED before the claim's compare-and-swap): the claim waits for its next round like any SERVICED claim. */
TEST(claim_after_the_core_started_waits_for_its_round) {
    page(INPUT_STATE_STARTING, 16);
    core_reset();
    CHECK(el2_obhid_core_start(&st));
    between = core_on_third_read;
    CHECK_EQ(el2_obhid_claim(&st, fake_t, HZ), 0);
    CHECK_EQ(nclock, 2);
    CHECK(core_parked);
    CHECK_EQ(core_mtp, 0);
}

/* The service core faults while the claim waits: input_vectors.S parks it in wfe for good, so the claim hands the device itself. */
static void core_faults(u32 n)
{
    if (n == 2)
        st.state = INPUT_STATE_FAULTED; /* input_fault_record */
}

TEST(claim_core_faults_during_the_wait) {
    page(INPUT_STATE_SERVICED, 16);
    between = core_faults;
    CHECK_EQ(el2_obhid_claim(&st, fake_t, HZ), 0);
    CHECK_EQ(st.state, INPUT_STATE_HANDED);
    CHECK_EQ(nclock, 2);
}

TEST(claim_unserviced) {
    static const u32 none[] = {INPUT_STATE_UNSERVICED, INPUT_STATE_OFF, INPUT_STATE_SETTLING, INPUT_STATE_FAULTED};

    for (u32 i = 0; i < sizeof none / sizeof none[0]; i++) {
        page(none[i], -1);
        CHECK_EQ(el2_obhid_claim(&st, fake_t, HZ), 0);
        CHECK_EQ(st.state, INPUT_STATE_HANDED);
        CHECK_EQ(nclock, 0); /* no spin */
        CHECK_EQ(st.claim_rc, 0);
        CHECK_EQ(st.claimed, 1);
    }
}

TEST(claim_twice) {
    u32 ms;

    page(INPUT_STATE_UNSERVICED, -1);
    CHECK_EQ(el2_obhid_claim(&st, fake_t, HZ), 0);
    ms = st.claim_ms;
    fake_t += 3000 * MS;
    CHECK_EQ(el2_obhid_claim(&st, fake_t, HZ), 0);
    CHECK_EQ(st.claim_ms, ms);
    CHECK_EQ(st.state, INPUT_STATE_HANDED);
    CHECK_EQ(nclock, 0);
}

TEST(claim_no_page) {
    CHECK_EQ(el2_obhid_claim(0, 0, HZ), OBHID_CLAIM_NO_MTP);
    page(INPUT_STATE_SERVICED, 16);
    st.magic = 0;
    CHECK_EQ(el2_obhid_claim(&st, fake_t, HZ), OBHID_CLAIM_NO_MTP);
    CHECK_EQ(st.claimed, 0);
    CHECK_EQ(st.claim_req, 0);
    CHECK_EQ(st.state, INPUT_STATE_SERVICED);
}

TEST(claim_take_without_a_claim_services_on) {
    page(INPUT_STATE_SERVICED, 16);
    CHECK(!el2_obhid_claim_take(&st));
    CHECK_EQ(st.state, INPUT_STATE_SERVICED);
    st.claim_req = 1;
    CHECK(el2_obhid_claim_take(&st));
    CHECK_EQ(st.claim_req, 2); /* taken */
    CHECK_EQ(st.state, INPUT_STATE_HANDED);
    CHECK(el2_obhid_claim_take(&st)); /* stays taken */
}

/* ---- the vCPU-tick service run (model of a development stream input_svc_tick_run) ---- */

#define TICK_ROUNDS 3 /* INPUT_SVC_TICK_ROUNDS there */

static u32 tick_lock, tick_runs, tick_mtp, tick_kick, tick_mtp_after_handed, tick_work;

/* svc_round with the hook: the claim check first, then one MTP round. Returns nonzero while there is work left. */
static u32 tick_svc_round(void)
{
    if (el2_obhid_claim_take(&st))
        return 0;
    if (st.state == INPUT_STATE_HANDED)
        tick_mtp_after_handed++;
    tick_mtp++;
    return tick_work ? (tick_work--, 1) : 0;
}

/* One vCPU's tick: trylock (a held lock leaves at once), bounded rounds, then the late PHY-kick poll, unlock. The gate is left out:
 * it only decides whether a run happens, not what a run does. */
static void tick_run(void)
{
    u32 rounds = 0, more;

    if (__atomic_exchange_n(&tick_lock, 1, __ATOMIC_ACQUIRE))
        return;
    do {
        more = tick_svc_round();
        rounds++;
    } while (more && rounds < TICK_ROUNDS);
    tick_kick++;
    tick_runs++;
    __atomic_store_n(&tick_lock, 0, __ATOMIC_RELEASE);
}

static void tick_reset(void)
{
    tick_lock = tick_runs = tick_mtp = tick_kick = tick_mtp_after_handed = tick_work = 0;
}

static void tick_every_read(u32 n)
{
    (void)n;
    tick_run();
}

TEST(claim_tick_world_hands_over) {
    page(INPUT_STATE_SERVICED, -1); /* INPUT_SVC=tick: SERVICED with no core (input_handover there writes cpu -1) */
    tick_reset();
    tick_run();
    CHECK_EQ(tick_mtp, 1);
    between = tick_every_read;
    CHECK_EQ(el2_obhid_claim(&st, fake_t, HZ), 0);
    CHECK_EQ(st.state, INPUT_STATE_HANDED);
    CHECK_EQ(tick_mtp, 1); /* the run that answered did no MTP round */
    between = 0;
    for (int i = 0; i < 100; i++)
        tick_run();
    CHECK_EQ(tick_mtp, 1);
    CHECK_EQ(tick_mtp_after_handed, 0);
    CHECK_EQ(tick_kick, tick_runs); /* the PHY-kick poll and the run itself go on */
    CHECK_EQ(tick_runs, 102);
}

/* A run is inside its MTP rounds when the claim is raised: it finishes them (it checked before), the claimant does not see HANDED until
 * the next run, and no MTP round ever runs once HANDED is visible. */
static void tick_in_flight(u32 n)
{
    if (n == 1) {
        /* the in-flight run: it holds the lock and is between two of its rounds; another vCPU's tick finds the lock held */
        tick_lock = 1;
        tick_mtp++;
        tick_run(); /* busy: leaves without a round */
        CHECK_EQ(st.state, INPUT_STATE_SERVICED);
        tick_lock = 0; /* the in-flight run ends */
        return;
    }
    tick_run();
}

TEST(claim_tick_world_run_in_flight) {
    page(INPUT_STATE_SERVICED, -1);
    tick_reset();
    between = tick_in_flight;
    CHECK_EQ(el2_obhid_claim(&st, fake_t, HZ), 0);
    CHECK_EQ(nclock, 2); /* HANDED after the run that started after the in-flight one ended */
    CHECK_EQ(tick_mtp, 1);
    CHECK_EQ(tick_mtp_after_handed, 0);
    CHECK_EQ(st.state, INPUT_STATE_HANDED);
}

/* No vCPU ticks within the bound: BUSY, the request is withdrawn, so the next runs still service MTP; a second claim returns 0. */
TEST(claim_tick_world_no_run_in_time) {
    page(INPUT_STATE_SERVICED, -1);
    tick_reset();
    tick_work = 5;
    CHECK_EQ(el2_obhid_claim(&st, fake_t, HZ), OBHID_CLAIM_BUSY);
    CHECK_EQ(st.claim_req, 0);
    tick_run();
    CHECK(tick_mtp > 0); /* still servicing */
    CHECK_EQ(st.state, INPUT_STATE_SERVICED);
    tick_mtp_after_handed = 0;
    between = tick_every_read;
    CHECK_EQ(el2_obhid_claim(&st, fake_t, HZ), 0);
    CHECK_EQ(st.state, INPUT_STATE_HANDED);
    CHECK_EQ(tick_mtp_after_handed, 0);
}

/* ---- real threads: the claim on the main thread against hosts that run on their own threads ----
 * The rule under test: once el2_obhid_claim returned 0, no MTP round is in flight and none starts. Each MTP round raises race_in_round and
 * then looks at race_done; the claimant sets race_done and then looks at race_in_round (both seq_cst, so at least one of the two sees the
 * other): a round that overlaps or follows the 0 counts in race_bad. A BUSY return (the host thread was not scheduled within 5 ms) is
 * allowed and counted; the host then takes the raised claim later, and a second claim returns 0. The host is x86 here: this checks the
 * protocol, not the ARM memory model (that rests on the C11 atomics, which compile to ldar/stlr/dmb ish on aarch64). */
#define RACE_HZ 1000000000ULL
#define RACE_RUNS 300
#define RACE_TICKS 3 /* tick-world hosts: vCPUs whose ticks contend for the run's trylock */

static u32 race_rounds, race_in_round, race_done, race_bad, race_ok, race_busy, race_lock, race_stop;

static void race_mtp_round(void)
{
    __atomic_fetch_add(&race_rounds, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&race_in_round, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&race_done, __ATOMIC_SEQ_CST))
        __atomic_fetch_add(&race_bad, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&race_in_round, 0, __ATOMIC_SEQ_CST);
}

static bool race_stopped(void)
{
    return __atomic_load_n(&race_stop, __ATOMIC_ACQUIRE);
}

/* input_core_main: the start, then rounds until the claim parks it (race_stop only ends a host that would never stop, so that a broken
 * claim fails the checks instead of hanging the test). */
static void *race_core(void *arg)
{
    (void)arg;
    if (!el2_obhid_core_start(&st))
        return 0;
    while (!race_stopped() && !el2_obhid_claim_take(&st))
        race_mtp_round();
    return 0;
}

/* A vCPU's ticks: the trylock, the hooked svc_round, unlock. The thread ends once it saw the claim taken (a real tick run goes on
 * with its PHY-kick poll; only its MTP round stops). */
static void *race_tick(void *arg)
{
    bool taken;

    (void)arg;
    while (!race_stopped()) {
        if (__atomic_exchange_n(&race_lock, 1, __ATOMIC_ACQUIRE))
            continue; /* busy: the next tick retries */
        taken = el2_obhid_claim_take(&st);
        if (!taken)
            race_mtp_round();
        __atomic_store_n(&race_lock, 0, __ATOMIC_RELEASE);
        if (taken)
            break;
    }
    return 0;
}

/* Real-clock wait: until the state is HANDED (want_handed) or ns have passed. */
static void race_wait(u64 ns, bool want_handed)
{
    u64 end = el2_obhid_clock() + ns;

    while (el2_obhid_clock() < end)
        if (want_handed && __atomic_load_n(&st.state, __ATOMIC_ACQUIRE) == INPUT_STATE_HANDED)
            return;
}

static void race_runs(u32 state, void *(*host)(void *), u32 nhosts)
{
    pthread_t t[RACE_TICKS];
    s64 rc;

    race_bad = race_ok = race_busy = 0;
    for (u32 run = 0; run < RACE_RUNS; run++) {
        page(state, nhosts == 1 ? 16 : -1);
        race_in_round = race_done = race_lock = race_stop = race_rounds = 0;
        real_clock = true;
        for (u32 i = 0; i < nhosts; i++)
            pthread_create(&t[i], 0, host, 0);
        rc = el2_obhid_claim(&st, el2_obhid_clock(), RACE_HZ);
        if (rc == 0) {
            __atomic_store_n(&race_done, 1, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&race_in_round, __ATOMIC_SEQ_CST))
                race_bad++;
            race_ok++;
            race_wait(20000, false); /* 20 us in which a host that did not stop would start a round */
        } else {
            u32 mtp0, mtp1;
            u64 end = el2_obhid_clock() + 500000000ULL;

            race_busy += rc == OBHID_CLAIM_BUSY;
            CHECK_EQ(rc, OBHID_CLAIM_BUSY);
            /* BUSY: the request was withdrawn, so the host keeps running MTP rounds and the state is not HANDED (the host thread may
             * be late to be scheduled: up to 500 ms for one more round) */
            mtp0 = __atomic_load_n(&race_rounds, __ATOMIC_SEQ_CST);
            do
                mtp1 = __atomic_load_n(&race_rounds, __ATOMIC_SEQ_CST);
            while (mtp1 == mtp0 && el2_obhid_clock() < end);
            CHECK(mtp1 > mtp0);
            CHECK(__atomic_load_n(&st.state, __ATOMIC_ACQUIRE) != INPUT_STATE_HANDED);
            /* a later claim raises the request again; the host is running, so it returns 0 (a late-scheduled host may need a retry) */
            for (u32 k = 0; k < 100 && (rc = el2_obhid_claim(&st, el2_obhid_clock(), RACE_HZ)) != 0; k++)
                ;
            CHECK_EQ(rc, 0);
            __atomic_store_n(&race_done, 1, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&race_in_round, __ATOMIC_SEQ_CST))
                race_bad++;
            race_wait(20000, false);
        }
        __atomic_store_n(&race_stop, 1, __ATOMIC_RELEASE);
        for (u32 i = 0; i < nhosts; i++)
            pthread_join(t[i], 0);
        CHECK_EQ(st.state, INPUT_STATE_HANDED);
        real_clock = false;
    }
    CHECK_EQ(race_bad, 0);
    CHECK_EQ(race_ok + race_busy, RACE_RUNS);
    CHECK(race_ok > 0);
}

TEST(race_core_serviced) {
    race_runs(INPUT_STATE_SERVICED, race_core, 1);
}

/* The claim's compare-and-swap against the core's start: either the claim hands at once and the core parks before a round, or the
 * core is SERVICED first and the claim waits for its next round. */
TEST(race_core_starting) {
    race_runs(INPUT_STATE_STARTING, race_core, 1);
}

TEST(race_tick_world) {
    race_runs(INPUT_STATE_SERVICED, race_tick, RACE_TICKS);
}

/* ---- the hypercall id ---- */

TEST(hvc_classify_claim) {
    CHECK_EQ(EL2_HVC_FID_OBHID_CLAIM, 0xC6000002U);
    CHECK_EQ(el2_hvc_classify(0xC6000002, 16), EL2_HVC_OB_OBHID_CLAIM);
    CHECK_EQ(el2_hvc_classify(0xC6000002, 1), EL2_HVC_OB_OBHID_CLAIM);
    CHECK_EQ(el2_hvc_classify(0xC6000003, 16), EL2_HVC_OB_OBHID_TEST); /* the test-input registration (P:T16), not the claim */
    CHECK_EQ(el2_hvc_classify(0x86000002, 16), EL2_HVC_UNKNOWN); /* the SMC32 form of the same number */
}

TEST(status_page_claim_fields) {
    CHECK_EQ(offsetof(struct input_status, claim_req), 116);
    CHECK_EQ(offsetof(struct input_status, claimed), 117);
    CHECK_EQ(offsetof(struct input_status, claim_ms), 120);
    CHECK_EQ(offsetof(struct input_status, claim_rc), 124);
    CHECK_EQ(INPUT_STATE_HANDED, 6);
    CHECK_STR(input_state_name(INPUT_STATE_HANDED), "handed");
}

/* ---- P:T13: the record Flags come back in x1 ---- */

/* The producer's Port 0 flags for a settle that left the keyboard ready and the trackpad load OK, then the claim on an unserviced page:
 * x0 0 and x1 the flags, so obhid's tp_loaded can only come from the record. */
static void settle_snapshot(struct mtp_snapshot *m, u32 kbd_ready, u32 load)
{
    memset(m, 0, sizeof *m);
    m->dstate = MTP_D_RUN;
    m->kbd_ready = (u8)kbd_ready;
    m->load = load;
}

TEST(claim_returns_flags_in_x1) {
    struct mtp_snapshot m;
    OPENBOOT_USBPT_EXTENSION port0;
    u64 x0 = 99, x1 = 99;

    settle_snapshot(&m, 1, INPUT_LOAD_OK);
    edk2_usbpt_mtp_fill(&port0, 0, 0x294608000ULL, 0x4000, 0, el2_obhid_mtp_flags(&m, false));
    CHECK_EQ(port0.Flags, OPENBOOT_USBPT_MTP_KBD_READY | OPENBOOT_USBPT_MTP_TP_LOADED);
    el2_obhid_set_rec_flags(port0.Flags);
    page(INPUT_STATE_UNSERVICED, -1);
    el2_obhid_claim_regs(&st, fake_t, HZ, &x0, &x1);
    CHECK_EQ(x0, 0);
    CHECK_EQ(x1, 0x3);
    CHECK_EQ(st.state, INPUT_STATE_HANDED);
    el2_obhid_set_rec_flags(0);
}

/* A page whose core never answers: BUSY in x0 and nothing in x1, whatever the record says. */
TEST(claim_regs_busy_returns_no_flags) {
    u64 x0 = 99, x1 = 99;

    el2_obhid_set_rec_flags(0x3);
    page(INPUT_STATE_SERVICED, 16);
    core_reset();
    el2_obhid_claim_regs(&st, fake_t, HZ, &x0, &x1);
    CHECK_EQ(x0, (u64)(s64)OBHID_CLAIM_BUSY);
    CHECK_EQ(x1, 0);
    el2_obhid_set_rec_flags(0);
}

/* No MTP page: -1 and no flags. */
TEST(claim_regs_no_page_returns_no_flags) {
    u64 x0 = 99, x1 = 99;

    el2_obhid_set_rec_flags(0x7);
    el2_obhid_claim_regs(NULL, fake_t, HZ, &x0, &x1);
    CHECK_EQ(x0, (u64)(s64)OBHID_CLAIM_NO_MTP);
    CHECK_EQ(x1, 0);
    el2_obhid_set_rec_flags(0);
}

/* C8-S1: without a set_rec_flags call (no record was produced) the claim is refused: NOT_READY, x1 0, and the page is not handed. */
TEST(claim_regs_without_record_flags) {
    u64 x0 = 99, x1 = 99;

    page(INPUT_STATE_UNSERVICED, -1);
    el2_obhid_claim_regs(&st, fake_t, HZ, &x0, &x1);
    CHECK_EQ(x0, (u64)(s64)OBHID_CLAIM_NOT_READY);
    CHECK_EQ(x1, 0);
    CHECK_EQ(st.state, INPUT_STATE_UNSERVICED);
}

/* A second claim after success returns the flags again (HANDED returns 0). */
TEST(claim_regs_twice) {
    u64 x0 = 99, x1 = 99;

    el2_obhid_set_rec_flags(0x5);
    page(INPUT_STATE_UNSERVICED, -1);
    el2_obhid_claim_regs(&st, fake_t, HZ, &x0, &x1);
    CHECK_EQ(x1, 0x5);
    el2_obhid_claim_regs(&st, fake_t, HZ, &x0, &x1);
    CHECK_EQ(x0, 0);
    CHECK_EQ(x1, 0x5);
    el2_obhid_set_rec_flags(0);
}

/* TP_LOADED is mtfw_tp_loaded_flag(load) of C1 (mtfw_load.h) for every load verdict: only INPUT_LOAD_OK sets it. */
TEST(mtp_flags_tp_loaded_is_mtfw_tp_loaded_flag) {
    struct mtp_snapshot m;

    for (u32 load = 0; load <= INPUT_LOAD_DRIVER_FAILED + 1; load++) {
        settle_snapshot(&m, 0, load);
        CHECK_EQ(el2_obhid_mtp_flags(&m, false), mtfw_tp_loaded_flag(load) ? OPENBOOT_USBPT_MTP_TP_LOADED : 0);
        CHECK_EQ((el2_obhid_mtp_flags(&m, false) & OPENBOOT_USBPT_MTP_TP_LOADED) != 0, load == INPUT_LOAD_OK);
    }
    settle_snapshot(&m, 1, INPUT_LOAD_NO_REPORTS);
    CHECK_EQ(el2_obhid_mtp_flags(&m, true), OPENBOOT_USBPT_MTP_KBD_READY | OPENBOOT_USBPT_MTP_DEBUG_LINK);
    settle_snapshot(&m, 1, INPUT_LOAD_OK);
    CHECK_EQ(el2_obhid_mtp_flags(&m, true), 7);
}

/* ---- C8-S1 (final-review-4 S1): the built-in keyboard is never worse than today's virtual keyboard ----
 * The records go only when the settle brought the keyboard up (input_mtp_up: D_RUN, RTKit boot complete, keyboard ready), and the
 * claim is refused (OBHID_CLAIM_NOT_READY) unless the stored record Flags hold KBD_READY. A refused claim raises nothing, so the service
 * host (core or tick) keeps servicing MTP, which also feeds the virtual keyboard. */

static void snap(struct mtp_snapshot *m, u8 dstate, u8 booted, u8 kbd, u8 tp, u32 load)
{
    memset(m, 0, sizeof *m);
    m->dstate = dstate;
    m->booted = booted;
    m->kbd_ready = kbd;
    m->tp = tp;
    m->load = load;
}

/* Every combination: records iff D_RUN, booted 2 and the keyboard ready; then the flags are el2_obhid_mtp_flags and hold KBD_READY; no
 * records means flags 0. The trackpad load verdict never decides it (a loaded trackpad without a keyboard gets no records). */
TEST(records_only_when_the_keyboard_is_up) {
    static const u8 ds[] = {MTP_D_OFF, MTP_D_HOLD, MTP_D_MAP, MTP_D_DART, MTP_D_POOL, MTP_D_START, MTP_D_RUN, MTP_D_FAIL};
    static const u32 loads[] = {INPUT_LOAD_OK, INPUT_LOAD_NOT_AT_LAUNCH, INPUT_LOAD_NO_REPORTS};
    struct mtp_snapshot m;
    u32 flags;
    unsigned n_up = 0;

    for (unsigned d = 0; d < sizeof ds; d++)
        for (u8 booted = 0; booted <= 2; booted++)
            for (u8 kbd = 0; kbd <= 1; kbd++)
                for (unsigned l = 0; l < sizeof loads / sizeof loads[0]; l++)
                    for (int dbg = 0; dbg <= 1; dbg++) {
                        bool up = ds[d] == MTP_D_RUN && booted == 2 && kbd;

                        snap(&m, ds[d], booted, kbd, MTP_TP_DONE, loads[l]);
                        flags = 0xEE;
                        CHECK_EQ(el2_obhid_mtp_records(&m, dbg, &flags), up);
                        CHECK_EQ(input_mtp_up(&m), up);
                        if (up) {
                            n_up++;
                            CHECK_EQ(flags, el2_obhid_mtp_flags(&m, dbg));
                            CHECK(flags & OPENBOOT_USBPT_MTP_KBD_READY);
                        } else {
                            CHECK_EQ(flags, 0);
                        }
                    }
    CHECK_EQ(n_up, 6); /* 3 loads x 2 debug links */
}

/* The settle that ends without the keyboard: D_RUN, RTKit booted, the trackpad loaded, the keyboard never ready. The settle waits to its
 * limit and ends DONE (D_RUN); the producer makes no records; the glue stores flags 0. */
static bool settle_to_the_end(struct mtp_snapshot *m, u32 *elapsed)
{
    for (*elapsed = 0; *elapsed <= INPUT_SETTLE_MS; *elapsed += 500) {
        u32 v = input_settle_verdict(m, *elapsed, INPUT_SETTLE_MS);

        if (v != INPUT_SETTLE_WAIT)
            return v == INPUT_SETTLE_DONE;
    }
    return false;
}

TEST(settle_without_keyboard_makes_no_records) {
    struct mtp_snapshot m;
    u32 flags = 0xEE, el;

    snap(&m, MTP_D_RUN, 2, 0, MTP_TP_DONE, INPUT_LOAD_OK);
    CHECK(settle_to_the_end(&m, &el));
    CHECK_EQ(el, INPUT_SETTLE_MS); /* only the limit ends it */
    CHECK(!el2_obhid_mtp_records(&m, false, &flags));
    CHECK_EQ(flags, 0);
    CHECK_EQ(m.load, INPUT_LOAD_OK); /* the trackpad load verdict is untouched ("mtfw: load ok" was printed by tp_finish) */
    /* RTKit never finished its boot (booted 1): the same */
    snap(&m, MTP_D_RUN, 1, 0, MTP_TP_OFF, INPUT_LOAD_NOT_AT_LAUNCH);
    CHECK(settle_to_the_end(&m, &el));
    CHECK(!el2_obhid_mtp_records(&m, false, &flags));
    /* the keyboard came up: the settle ends early and the records go with KBD_READY */
    snap(&m, MTP_D_RUN, 2, 1, MTP_TP_DONE, INPUT_LOAD_OK);
    CHECK(settle_to_the_end(&m, &el));
    CHECK_EQ(el, 0);
    CHECK(el2_obhid_mtp_records(&m, false, &flags));
    CHECK_EQ(flags, OPENBOOT_USBPT_MTP_KBD_READY | OPENBOOT_USBPT_MTP_TP_LOADED);
}

/* Dedicated service core: a claim without KBD_READY in the stored flags is refused before anything is raised; the core keeps servicing
 * MTP round after round and never parks; the first refused call is recorded (claimed 1, claim_rc NOT_READY). */
TEST(claim_refused_without_kbd_ready_core_services_on) {
    static const u32 no_kbd[] = {0, OPENBOOT_USBPT_MTP_TP_LOADED, OPENBOOT_USBPT_MTP_TP_LOADED | OPENBOOT_USBPT_MTP_DEBUG_LINK};
    u64 x0, x1;

    for (unsigned i = 0; i < 3; i++) {
        el2_obhid_set_rec_flags(no_kbd[i]);
        page(INPUT_STATE_SERVICED, 16);
        core_reset();
        between = core_every_read;
        x0 = x1 = 99;
        el2_obhid_claim_regs(&st, fake_t, HZ, &x0, &x1);
        CHECK_EQ(x0, (u64)(s64)OBHID_CLAIM_NOT_READY);
        CHECK_EQ(x1, 0);
        CHECK_EQ(nclock, 0); /* no spin */
        CHECK_EQ(st.claim_req, OBHID_REQ_NONE);
        CHECK_EQ(st.state, INPUT_STATE_SERVICED);
        CHECK_EQ(st.claimed, 1);
        CHECK_EQ(st.claim_rc, OBHID_CLAIM_NOT_READY);
        CHECK_EQ(st.claim_ms, 1000);
        for (int r = 0; r < 10; r++)
            core_round();
        CHECK_EQ(core_mtp, 10);
        CHECK(!core_parked);
        /* a second call is refused again and changes nothing recorded */
        el2_obhid_claim_regs(&st, fake_t + 7 * MS, HZ, &x0, &x1);
        CHECK_EQ(x0, (u64)(s64)OBHID_CLAIM_NOT_READY);
        CHECK_EQ(st.claim_ms, 1000);
        CHECK_EQ(st.state, INPUT_STATE_SERVICED);
    }
    el2_obhid_set_rec_flags(0);
}

/* A core started but not begun (STARTING): the refused claim does not hand it over, so the core starts and services. Nothing services
 * (UNSERVICED): the page stays UNSERVICED, not HANDED. */
TEST(claim_refused_without_kbd_ready_starting_and_unserviced) {
    u64 x0 = 99, x1 = 99;

    el2_obhid_set_rec_flags(OPENBOOT_USBPT_MTP_TP_LOADED);
    page(INPUT_STATE_STARTING, 16);
    core_reset();
    el2_obhid_claim_regs(&st, fake_t, HZ, &x0, &x1);
    CHECK_EQ(x0, (u64)(s64)OBHID_CLAIM_NOT_READY);
    CHECK_EQ(st.claim_req, OBHID_REQ_NONE);
    CHECK(el2_obhid_core_start(&st));
    core_round();
    CHECK_EQ(core_mtp, 1);
    CHECK(!core_parked);
    page(INPUT_STATE_UNSERVICED, -1);
    el2_obhid_claim_regs(&st, fake_t, HZ, &x0, &x1);
    CHECK_EQ(x0, (u64)(s64)OBHID_CLAIM_NOT_READY);
    CHECK_EQ(st.state, INPUT_STATE_UNSERVICED);
    /* no page beats no keyboard: NO_MTP, nothing recorded */
    el2_obhid_claim_regs(NULL, fake_t, HZ, &x0, &x1);
    CHECK_EQ(x0, (u64)(s64)OBHID_CLAIM_NO_MTP);
    el2_obhid_set_rec_flags(0);
}

/* vCPU-tick service run: the refused claim raises nothing, so every later run still makes its MTP round and its PHY-kick poll. */
TEST(claim_refused_without_kbd_ready_tick_world_services_on) {
    u64 x0 = 99, x1 = 99;

    el2_obhid_set_rec_flags(0);
    page(INPUT_STATE_SERVICED, -1);
    tick_reset();
    between = tick_every_read;
    el2_obhid_claim_regs(&st, fake_t, HZ, &x0, &x1);
    CHECK_EQ(x0, (u64)(s64)OBHID_CLAIM_NOT_READY);
    CHECK_EQ(x1, 0);
    CHECK_EQ(tick_runs, 0); /* no spin, so no run happened inside the claim */
    between = 0;
    for (int i = 0; i < 20; i++)
        tick_run();
    CHECK_EQ(tick_mtp, 20);
    CHECK_EQ(tick_kick, 20);
    CHECK_EQ(tick_mtp_after_handed, 0);
    CHECK_EQ(st.state, INPUT_STATE_SERVICED);
    CHECK_EQ(st.claim_req, OBHID_REQ_NONE);
}

/* End to end: settle without the keyboard -> no records -> the glue's flags 0 -> obhid's claim (if a guest called it anyway) refused
 * in both worlds; settle with the keyboard -> records with KBD_READY -> the claim hands over in both worlds. */
TEST(settle_to_claim_both_worlds) {
    struct mtp_snapshot m;
    u32 flags, el;
    u64 x0, x1;

    for (int kbd = 0; kbd <= 1; kbd++) {
        snap(&m, MTP_D_RUN, 2, (u8)kbd, MTP_TP_DONE, INPUT_LOAD_OK);
        CHECK(settle_to_the_end(&m, &el));
        el2_obhid_set_rec_flags(el2_obhid_mtp_records(&m, false, &flags) ? flags : 0);
        /* the dedicated core */
        page(INPUT_STATE_SERVICED, 16);
        core_reset();
        between = core_on_third_read;
        el2_obhid_claim_regs(&st, fake_t, HZ, &x0, &x1);
        CHECK_EQ(x0, kbd ? 0 : (u64)(s64)OBHID_CLAIM_NOT_READY);
        CHECK_EQ(x1, kbd ? (u64)(OPENBOOT_USBPT_MTP_KBD_READY | OPENBOOT_USBPT_MTP_TP_LOADED) : 0);
        CHECK_EQ(core_parked, kbd != 0);
        CHECK_EQ(st.state, kbd ? INPUT_STATE_HANDED : INPUT_STATE_SERVICED);
        /* the tick-hosted run */
        page(INPUT_STATE_SERVICED, -1);
        tick_reset();
        between = tick_every_read;
        el2_obhid_claim_regs(&st, fake_t, HZ, &x0, &x1);
        CHECK_EQ(x0, kbd ? 0 : (u64)(s64)OBHID_CLAIM_NOT_READY);
        between = 0;
        tick_mtp = 0;
        tick_run();
        CHECK_EQ(tick_mtp, kbd ? 0 : 1);
        CHECK_EQ(st.state, kbd ? INPUT_STATE_HANDED : INPUT_STATE_SERVICED);
    }
    el2_obhid_set_rec_flags(0);
}

/* The board flags reach x1 of a successful claim only, on top of the record's flags. */
TEST(test_obhid_claim_board_flags)
{
    u64 x0, x1;

    memset(&st, 0, sizeof(st));
    st.magic = INPUT_STATUS_MAGIC;
    st.state = INPUT_STATE_OFF;
    el2_obhid_set_board_flags(0x100);
    el2_obhid_set_rec_flags(0);
    el2_obhid_claim_regs(&st, 0, HZ, &x0, &x1);
    CHECK_EQ(x0, (u64)(s64)OBHID_CLAIM_NOT_READY);
    CHECK_EQ(x1, 0);
    el2_obhid_set_rec_flags(OPENBOOT_USBPT_MTP_KBD_READY);
    el2_obhid_claim_regs(&st, 0, HZ, &x0, &x1);
    CHECK_EQ(x0, 0);
    CHECK_EQ(x1, OPENBOOT_USBPT_MTP_KBD_READY | 0x100);
    el2_obhid_set_board_flags(0);
    el2_obhid_set_rec_flags(0);
}
