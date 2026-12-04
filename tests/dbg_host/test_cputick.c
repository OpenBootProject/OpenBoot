// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* test_cputick.c: the guard, policy runtime and PSC sequencer hosted on the per-vCPU tick (design.md section 26, task B8-TICK),
 * and the dead-man redefined as 'no completed guard round for CPUPERF_DEADMAN_MS', judged by whichever vCPU ticks, in both hosts.
 * Built three times: cputick (svc host, no switch), cputick_on (-DCPUPERF_TICK_HOST, this stream's switch) and cputick_isvc
 * (-DINPUT_SVC_TICK, the svc-tick branch's switch). The real SMC engine runs over the scripted fake SMC, the real policy over the
 * fake PSC words behind a hook io (interleavings: another vCPU enters from inside a PSC access), the clock is a test variable.
 * No hardware. The fake PSC starts at [4:0] = 6, 2, 2 (cluster 0 at idx 4, clusters 1 and 2 at idx 0). */
#define CPUPERF_GUARD 1 /* the hook declarations of a guard image (cpuperf_hooks.h); nothing here calls a non-inline hook */
#include "dbg_test.h"
#include "cpuperf_boot.h"
#include "cpuperf_guard.h"
#include "cpuperf_hooks.h"
#include "cpuperf_policy.h"
#include "cpuperf_status.h"
#include "cpuperf_svc.h"
#include "soc/t6050/cpuperf_t6050.h"
#include "cpuperf_tick.h"
#include "fake_psc.h"
#include "fake_smc.h"
#include "smc_engine.h"
#include "smc_proto.h"
#include "smc_value.h"
#include "tsens_gts.h"
#include <pthread.h>
#include <string.h>
#include <stdio.h> /* snprintf is not needed; strlen/strstr are */

#if defined(CPUPERF_TICK_HOST) || defined(INPUT_SVC_TICK)
#define WANT_TICK 1
#else
#define WANT_TICK 0
#endif

#define PA0 0x210e20020ULL
#define PA1 0x211e20020ULL
#define PA2 0x212e20020ULL

struct key {
    u32 key;
    u32 value;
    bool mute;
};

struct rig {
    struct fake_smc fs;
    struct smc_engine eng;
    struct fake_psc fp;
    struct psc_io hk; /* hook io in front of the fake */
    struct cpuperf_policy pol;
    struct guard_cfg gc;
    struct guard_state gs;
    struct cpuperf_sensor sens[2];
    struct cpuperf_sensor slow[1];
    struct key keys[3];
    struct cpuperf_svc s;
    struct cpuperf_status page;
    struct cpuperf_tick t;
};

static struct rig R;

/* ---- hook io: counts concurrent holders, and runs one callback from inside the next PSC read ---- */
static u32 inside, inside_max;
static void (*hook_fn)(void);

static void enter(void)
{
    u32 n = __atomic_add_fetch(&inside, 1, __ATOMIC_SEQ_CST);
    u32 m = __atomic_load_n(&inside_max, __ATOMIC_SEQ_CST);
    while (n > m && !__atomic_compare_exchange_n(&inside_max, &m, n, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
        ;
}

static void leave(void)
{
    __atomic_sub_fetch(&inside, 1, __ATOMIC_SEQ_CST);
}

static u64 hk_rd64(void *ctx, u64 pa)
{
    const struct psc_io *in = fake_psc_io(ctx);
    enter();
    void (*f)(void) = hook_fn;
    if (f) {
        hook_fn = NULL;
        f(); /* "another vCPU" runs now, while this one is inside its access */
    }
    u64 v = in->rd64(in->ctx, pa);
    leave();
    return v;
}

static int hk_wr64(void *ctx, u64 pa, u64 v)
{
    const struct psc_io *in = fake_psc_io(ctx);
    enter();
    int rc = in->wr64(in->ctx, pa, v);
    leave();
    return rc;
}

static u32 flt_bits(float f)
{
    union {
        float f;
        u32 u;
    } c = {.f = f};
    return c.u;
}

static u8 low5(u64 v) { return (u8)(v & 0x1f); }

static void responder(struct fake_smc *f, u64 msg, void *ctx)
{
    struct rig *r = ctx;
    if ((msg & 0xff) != SMC_OP_READ_KEY)
        return;
    u32 key = (u32)(msg >> 32);
    for (u32 i = 0; i < 3; i++) {
        if (r->keys[i].key != key || r->keys[i].mute)
            continue;
        u64 id = (msg >> 12) & 0xf;
        fake_smc_inject(f, f->now + 100, id << 12 | 4ull << 16 | (u64)r->keys[i].value << 32);
        return;
    }
}

static u64 clk_us;
static u64 fclk_now(void *ctx)
{
    (void)ctx;
    return clk_us++;
}

/* Guard armed (NORMAL) and launch step L1 done: cluster 1 raised to idx 4 (the dead-man mask is 0x2). Owner BOOT. */
static void rig(void)
{
    memset(&R, 0, sizeof(R));
    inside = inside_max = 0;
    hook_fn = NULL;
    fake_smc_init(&R.fs, 0);
    fake_smc_set_time(&R.fs, 0);
    R.fs.on_send = responder;
    R.fs.on_send_ctx = &R;
    smc_eng_init(&R.eng, fake_smc_xport(&R.fs), 0, 1);

    fake_psc_init(&R.fp);
    fake_psc_word_at(&R.fp, PA1)->val = 2;
    fake_psc_word_at(&R.fp, PA2)->val = 2;
    R.hk = (struct psc_io){hk_rd64, hk_wr64, &R.fp};
    cpuperf_policy_init(&R.pol, cpuperf_t6050, CPUPERF_NCLUSTERS, &R.hk);
    R.pol.write_build = true;
    R.pol.convention_ok = true;
    R.pol.svc_present = true;
    R.pol.p_raise_allowed = true;
    R.pol.launch_step = 1;

    cpuperf_guard_cfg_t6050(&R.gc);
    struct guard_sample in[2] = {{true, 45000, 0}, {true, 45000, 0}};
    guard_init(&R.gs, &R.gc);
    for (u32 i = 0; i < 3; i++) {
        in[0].t_ms = in[1].t_ms = i;
        guard_step(&R.gs, &R.gc, in, 2, i, true);
    }
    CHECK_EQ(R.gs.mode, GUARD_NORMAL);
    clk_us = 0;
    CHECK_EQ(cpuperf_launch_apply(&R.pol, &R.gs, fclk_now, NULL), CPF_OK);
    CHECK_EQ(cpuperf_deadman_mask(&R.pol), 0x2);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 6);

    R.sens[0] = (struct cpuperf_sensor){smc_fourcc("TC0P"), SMC_T_FLT, 4, false};
    R.sens[1] = (struct cpuperf_sensor){smc_fourcc("TC1P"), SMC_T_FLT, 4, false};
    R.slow[0] = (struct cpuperf_sensor){smc_fourcc("F0Ac"), SMC_T_FLT, 4, false};
    R.keys[0] = (struct key){smc_fourcc("TC0P"), flt_bits(45.5f), false};
    R.keys[1] = (struct key){smc_fourcc("TC1P"), flt_bits(41.0f), false};
    R.keys[2] = (struct key){smc_fourcc("F0Ac"), flt_bits(1200.0f), false};
    cpuperf_svc_init(&R.s, &R.eng, &R.pol, &R.gs, &R.gc, R.sens, 2, R.slow, 1, &R.page);
    cpuperf_tick_init(&R.t);
}

/* One vCPU tick at now_us in the tick host (judge, then step); returns the step result, *dropped the judge's. */
static u32 vtick(u64 now_us, bool *dropped)
{
    bool d = false;
    fake_smc_set_time(&R.fs, now_us);
    u32 rc = cpuperf_tick_run(&R.t, &R.s, true, now_us, &d);
    if (dropped)
        *dropped = d;
    return rc;
}

static u64 round_ok(void)
{
    return __atomic_load_n(&R.s.round_ok_ms, __ATOMIC_RELAXED);
}

/* ---- the switch ---- */

TEST(tick_switch_selects_host)
{
    CHECK_EQ(CPUPERF_TICK_HOSTED, WANT_TICK);
#if WANT_TICK
    cpuperf_svc_hook(); /* links only because the tick host makes it the empty inline: the service core never steps */
#endif
}

TEST(tick_host_running_rule)
{
    CHECK(cpuperf_host_running(false, true, 0));   /* svc host: a running service core */
    CHECK(!cpuperf_host_running(false, true, -1)); /* svc host: input_handover failed */
    CHECK(!cpuperf_host_running(false, false, 0)); /* svc host: legacy EL2 launch */
    CHECK(cpuperf_host_running(true, true, -1));   /* tick host: an EL1 launch has vCPU ticks, a service core is not needed */
    CHECK(!cpuperf_host_running(true, false, 0));  /* tick host: no EL1 guest, no tick */
}

TEST(tick_handover_stamps_round_ok)
{
    rig();
    cpuperf_svc_handover(&R.s, 1234);
    CHECK_EQ(R.s.owner, CPUPERF_OWNER_SVC);
    CHECK_EQ(round_ok(), 1234);
    rig();
    CHECK(!cpuperf_svc_handover_if(&R.s, false, 77));
    CHECK_EQ(R.s.owner, CPUPERF_OWNER_BOOT);
    CHECK_EQ(round_ok(), 0);
    CHECK(cpuperf_svc_handover_if(&R.s, true, 77));
    CHECK_EQ(round_ok(), 77);
}

/* ---- the step: gate, try-lock, one poll per call ---- */

TEST(tick_off_before_handover)
{
    rig();
    u32 nr = R.fp.nr, nw = R.fp.nw;
    for (u64 k = 1; k <= 1000; k++)
        CHECK_EQ(vtick(k * 10000, NULL), CPUPERF_TICK_OFF);
    CHECK_EQ(R.fs.nlog, 0);
    CHECK_EQ(R.fp.nr, nr);
    CHECK_EQ(R.fp.nw, nw);
    CHECK_EQ(R.s.rounds, 0);
    CHECK_EQ(R.t.lock, 0);
    CHECK_EQ(R.t.last_us, 0);
    CHECK_EQ(R.page.seq, 0);
}

TEST(tick_gate_and_counters)
{
    rig();
    cpuperf_svc_handover(&R.s, 0);
    CHECK_EQ(vtick(10000, NULL), CPUPERF_TICK_RAN);
    CHECK_EQ(vtick(10000, NULL), CPUPERF_TICK_GATED);  /* a second vCPU in the same instant */
    CHECK_EQ(vtick(11999, NULL), CPUPERF_TICK_GATED);
    CHECK_EQ(vtick(12000, NULL), CPUPERF_TICK_RAN);
    CHECK_EQ(vtick(11000, NULL), CPUPERF_TICK_GATED);  /* a vCPU whose clock read is older than the last start: still closed */
    CHECK_EQ(R.t.runs, 2);
    CHECK_EQ(R.t.gated, 3);
    CHECK_EQ(R.t.busy, 0);
    CHECK_EQ(R.t.last_us, 12000);
    CHECK_EQ(R.t.lock, 0);
}

TEST(tick_busy_when_lock_held)
{
    rig();
    cpuperf_svc_handover(&R.s, 0);
    R.t.lock = 1; /* another vCPU is inside the step */
    u32 nr = R.fp.nr, seq = R.page.seq;
    CHECK_EQ(vtick(10000, NULL), CPUPERF_TICK_BUSY);
    CHECK_EQ(vtick(20000, NULL), CPUPERF_TICK_BUSY);
    CHECK_EQ(R.t.busy, 2);
    CHECK_EQ(R.t.runs, 0);
    CHECK_EQ(R.t.last_us, 0); /* the gate is not stamped by a vCPU that did not run */
    CHECK_EQ(R.fs.nlog, 0);
    CHECK_EQ(R.fp.nr, nr);
    CHECK_EQ(R.page.seq, seq);
    CHECK_EQ(R.t.lock, 1); /* never released by a vCPU that did not take it */
}

TEST(tick_one_poll_per_step)
{
    rig();
    R.keys[0].value = flt_bits(109.0f); /* PASSIVE (3 C above the 106 C target): the stepped cap lowers the raised clusters one idx per round */
    cpuperf_svc_handover(&R.s, 0);
    u32 max_s = 0, max_r = 0, max_w = 0, max_g = 0, ran = 0;
    for (u64 k = 1; k <= 300; k++) { /* one vCPU, 10 ms ticks, 3 s */
        u32 s0 = R.fs.nlog, r0 = R.fp.nr, w0 = R.fp.nw, g0 = R.s.rounds;
        ran += vtick(k * 10000, NULL) == CPUPERF_TICK_RAN;
        if (R.fs.nlog - s0 > max_s)
            max_s = R.fs.nlog - s0;
        if (R.fp.nr - r0 > max_r)
            max_r = R.fp.nr - r0;
        if (R.fp.nw - w0 > max_w)
            max_w = R.fp.nw - w0;
        if (R.s.rounds - g0 > max_g)
            max_g = R.s.rounds - g0;
    }
    CHECK_EQ(ran, 300);
    CHECK_EQ(max_s, 1); /* at most one SMC send per step */
    CHECK_EQ(max_r, 1); /* at most one PSC read (one psc_begin or one psc_check) */
    CHECK_EQ(max_w, 1); /* at most one PSC write */
    CHECK_EQ(max_g, 1); /* at most one guard_step */
    CHECK_EQ(R.s.gs.mode, GUARD_CTRL);
    CHECK(R.s.gs.cap[0] < 4 && R.s.gs.cap[1] < 4); /* the stepped PASSIVE cap came down from the raised idx 4 */
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA0)->val), R.s.gs.cap[0] + 2u);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), R.s.gs.cap[1] + 2u);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA2)->val), 2);
}

/* One vCPU at 10 ms (every other vCPU powered off): rounds still complete about once a second, the dead-man never fires. */
TEST(tick_one_vcpu_keeps_rounds)
{
    rig();
    cpuperf_svc_handover(&R.s, 0);
    u64 last = 0, gap = 0;
    u32 drops = 0;
    for (u64 k = 1; k <= 3000; k++) { /* 30 s */
        bool d = false;
        vtick(k * 10000, &d);
        drops += d;
        u64 ok = round_ok();
        if (ok != last) {
            if (ok - last > gap)
                gap = ok - last;
            last = ok;
        }
    }
    CHECK(R.s.rounds >= 29);
    CHECK(gap <= 2 * CPUPERF_SAMPLE_MS + 30); /* design 26.3: 2 * CPUPERF_SAMPLE_MS + 3P */
    CHECK_EQ(drops, 0);
    CHECK(!R.pol.deadman);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 6); /* the raise stays */
}

/* The launch helper has handed over: one vCPU ticks every 10 ms for a minute and a guard round completes whenever the step runs. The step runs on
 * every tick (the 2000 us gate is open each time), the judge never sees a 5 s hole and never drops. */
TEST(deadman_quiet_with_one_ticking_vcpu)
{
    rig();
    cpuperf_svc_handover(&R.s, 0);
    u32 runs = 0, drops = 0;
    for (u64 k = 1; k <= 6000; k++) { /* 60 s */
        bool d = false;
        runs += vtick(k * 10000, &d) == CPUPERF_TICK_RAN;
        drops += d;
    }
    CHECK(runs >= 5000);
    CHECK_EQ(drops, 0);
    CHECK(!R.pol.deadman);
    CHECK(round_ok() >= 59000); /* the last completed round is from the last seconds */
}

/* 17 vCPUs, staggered 10 ms ticks: at most one step per 2000 us over all of them. */
TEST(tick_17_vcpus_rate)
{
    rig();
    cpuperf_svc_handover(&R.s, 0);
    u64 prev = 0, mingap = ~0ull;
    u32 ran = 0, calls = 0;
    for (u64 t = 10000; t < 2010000; t += 10000) {
        for (u32 v = 0; v < 17; v++) {
            u64 now = t + v * 10000 / 17;
            calls++;
            if (vtick(now, NULL) == CPUPERF_TICK_RAN) {
                if (prev && now - prev < mingap)
                    mingap = now - prev;
                prev = now;
                ran++;
            }
        }
    }
    CHECK(mingap >= CPUPERF_TICK_GATE_US);
    CHECK(ran <= 2000000 / CPUPERF_TICK_GATE_US + 1);
    CHECK(ran >= 2000000 / (CPUPERF_TICK_GATE_US + 1000));
    CHECK_EQ(R.t.runs + R.t.gated + R.t.busy, calls);
    CHECK(R.s.rounds >= 2);
}

/* ---- the dead-man: no completed guard round for CPUPERF_DEADMAN_MS, judged by whichever vCPU ticks ---- */

/* A vCPU stuck inside the step holds the lock: no round completes, every other vCPU's step is BUSY, and the first tick more
 * than 5000 ms after the last completed round (here the hand-over) drops the raised cluster and latches; raises stay refused. */
TEST(tick_deadman_lock_held_by_stuck_vcpu)
{
    rig();
    cpuperf_svc_handover(&R.s, 0);
    R.t.lock = 1;
    bool d = false;
    for (u64 k = 1; k <= 500; k++) { /* through 5000 ms: fresh */
        CHECK_EQ(vtick(k * 10000, &d), CPUPERF_TICK_BUSY);
        CHECK(!d);
    }
    CHECK(!R.pol.deadman);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 6);
    CHECK_EQ(vtick(5010000, &d), CPUPERF_TICK_BUSY);
    CHECK(d);
    CHECK(R.pol.deadman);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 2); /* index 0 */
    CHECK_EQ(R.t.judged, 1);
    u32 w_drop = R.fp.nw; /* writes from here on: none may raise cluster 1 */
    /* the stuck vCPU comes back: steps run, rounds complete, the guard is NORMAL, and still nothing raises cluster 1 again */
    R.t.lock = 0;
    u64 last_drop = 0;
    for (u64 k = 502; k <= 1500; k++) {
        vtick(k * 10000, &d);
        if (d)
            last_drop = k; /* the judge runs before the step: it drops again until the first round completes */
    }
    CHECK(last_drop < 520); /* rounds complete again: no judgement drops after the first one */
    CHECK(R.s.rounds >= 9);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL);
    CHECK(R.pol.deadman);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 2);
    for (u32 i = w_drop; i < R.fp.nw && i < FAKE_PSC_WLOG_MAX; i++)
        if (R.fp.wlog[i].pa == PA1)
            CHECK_EQ(low5(R.fp.wlog[i].v), 2);
}

/* The lock is free but no step runs (every tick finds the gate closed by a stamp far ahead): the dead-man looks at completed
 * rounds, not at ticks or calls. */
TEST(tick_deadman_gate_stuck)
{
    rig();
    cpuperf_svc_handover(&R.s, 0);
    R.t.last_us = 100000000; /* a stamp 100 s ahead: the signed gate stays closed for every tick below */
    bool d = false;
    u32 gated = 0;
    for (u64 k = 1; k <= 501; k++) {
        gated += vtick(k * 10000, &d) == CPUPERF_TICK_GATED;
        if (k < 501)
            CHECK(!d);
    }
    CHECK_EQ(gated, 501);
    CHECK(d);
    CHECK(R.pol.deadman);
    CHECK_EQ(R.s.rounds, 0);
}

/* At most one judging vCPU per CPUPERF_TICK_JUDGE_MS: the claim is one compare-and-swap. */
TEST(tick_deadman_one_claim_per_period)
{
    rig();
    cpuperf_svc_handover(&R.s, 0);
    fake_psc_word_at(&R.fp, PA1)->busy_reads = 1000; /* the drop's store makes the word BUSY: later drops store nothing, but they read */
    CHECK(cpuperf_tick_deadman(&R.t, &R.s, 6000));
    u32 nw = R.fp.nw, nr = R.fp.nr;
    CHECK(!cpuperf_tick_deadman(&R.t, &R.s, 6000)); /* a second vCPU in the same instant */
    CHECK(!cpuperf_tick_deadman(&R.t, &R.s, 6009));
    CHECK(!cpuperf_tick_deadman(&R.t, &R.s, 5990)); /* an older clock read: the period is claimed */
    CHECK_EQ(R.fp.nr, nr);
    CHECK_EQ(R.fp.nw, nw);
    CHECK(cpuperf_tick_deadman(&R.t, &R.s, 6010)); /* the next period: judged again, the BUSY word is retried */
    CHECK(R.fp.nr > nr);
    CHECK_EQ(R.t.judged, 2);
}

TEST(tick_deadman_needs_owner_and_mask)
{
    rig();
    CHECK(!cpuperf_tick_deadman(&R.t, &R.s, 100000)); /* owner BOOT */
    cpuperf_svc_handover(&R.s, 0);
    __atomic_store_n(&R.pol.st[1].raised, (u8)0, __ATOMIC_RELAXED);
    __atomic_store_n(&R.pol.st[1].raise_issued, (u8)0, __ATOMIC_RELAXED);
    u32 nr = R.fp.nr;
    CHECK(!cpuperf_tick_deadman(&R.t, &R.s, 100000)); /* nothing raised: one look at the mask, no PSC access */
    CHECK_EQ(R.fp.nr, nr);
    CHECK_EQ(R.t.judge_ms, 0);
    CHECK(!R.pol.deadman);
}

TEST(tick_deadman_fresh_and_future_round)
{
    rig();
    cpuperf_svc_handover(&R.s, 1000);
    CHECK(!cpuperf_tick_deadman(&R.t, &R.s, 1000 + CPUPERF_DEADMAN_MS)); /* exactly 5000 ms: fresh */
    CHECK(!cpuperf_tick_deadman(&R.t, &R.s, 500));                       /* a round stamped after this vCPU's clock read */
    CHECK_EQ(R.t.judge_ms, 0);                                           /* nothing claimed while fresh */
    CHECK(cpuperf_tick_deadman(&R.t, &R.s, 1001 + CPUPERF_DEADMAN_MS));
}

/* Bad rounds are rounds: a dead SMC engine still completes a (bad) round every second; a blind guard holds
 * everything (owner review 2026-11-15: no manufactured emergency, no cap movement, no timer advance); the dead-man
 * latch is not needed (rounds still complete) and stays clear. */
/* Owner review 2026-11-15: the production cpuperf_tick_hook drains the deferred console notes after a RAN step
 * (cpuperf_tick_after, outside the step lock, try-locked). cpuperf_boot.c is EL2 glue, so this stub stands in for its
 * cpuperf_notes_drain and records WHEN the tick path drains; it runs the real guard-notes formatter so the test proves
 * real mode exits are drained (formatted, exactly once), not merely that records exist. */
static u32 g_drains, g_drain_in_step_lock, g_drain_ran;
static char g_note_buf[65536];
static size_t g_note_len;

static void note_say(void *ctx, const char *line)
{
    size_t l = strlen(line);
    (void)ctx;
    if (g_note_len + l < sizeof g_note_buf) {
        memcpy(g_note_buf + g_note_len, line, l);
        g_note_len += l;
        g_note_buf[g_note_len] = 0;
    }
}

static bool g_console_busy; /* the console-admission stub (iodev_console_trylock on hardware) */
static u32 g_admits, g_releases;

bool cpuperf_notes_admit(void) /* test stand-in for iodev_console_trylock: one attempt, never a wait */
{
    g_admits++;
    return !g_console_busy;
}

void cpuperf_notes_release(void)
{
    g_releases++;
}

void cpuperf_notes_drain(void) /* test stand-in for the boot-side drain */
{
    static u32 trans_said, step_said;
    g_drains++;
    if (__atomic_load_n(&R.t.lock, __ATOMIC_RELAXED))
        g_drain_in_step_lock++; /* must never happen: the drain runs after the step lock is released */
    cpuperf_guard_notes(&R.s, &trans_said, &step_said, note_say, NULL);
}

/* one production-hook-shaped tick: judge+step, then the deferred-notes drain, exactly what cpuperf_tick_hook does */
static u32 hook_tick(u64 now_us)
{
    u32 rc = vtick(now_us, NULL);
    cpuperf_tick_after(&R.t, rc);
    if (rc == CPUPERF_TICK_RAN)
        g_drain_ran++;
    return rc;
}

TEST(tick_drain_after_ran_step_formats_real_mode_exits)
{
    rig();
    cpuperf_svc_handover(&R.s, 0);
    g_drains = g_drain_in_step_lock = g_drain_ran = 0;
    g_note_len = 0;
    g_note_buf[0] = 0;
    R.keys[0].value = flt_bits(108.0f); /* heat: CTRL entry, the controller walks the caps down */
    R.keys[1].value = flt_bits(108.0f);
    for (u64 us = 10000; us <= 3000000; us += 10000)
        hook_tick(us);
    CHECK_EQ(R.s.gs.mode, GUARD_CTRL);
    R.keys[0].value = flt_bits(60.0f); /* cool: the caps climb back, CTRL exits to NORMAL */
    R.keys[1].value = flt_bits(60.0f);
    for (u64 us = 3100000; us <= 9000000; us += 10000)
        hook_tick(us);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL);
    /* the production contract: every RAN step drained exactly once, never inside the step lock,
     * and the console admission is taken and released in pairs */
    CHECK_EQ(g_drains, g_drain_ran);
    CHECK(g_drains > 10);
    CHECK_EQ(g_drain_in_step_lock, 0);
    CHECK_EQ(g_admits, g_releases);
    CHECK_EQ(g_admits, g_drains);
    /* the drained lines carry the real transitions, including the EXIT - not merely that records exist */
    CHECK(strstr(g_note_buf, "guard mode NORMAL -> CTRL") != NULL);
    CHECK(strstr(g_note_buf, "guard mode CTRL -> NORMAL") != NULL);
    CHECK(strstr(g_note_buf, "CTRL step t_eff=108") != NULL);
    /* exactly-once: later RAN steps with no new records print nothing more */
    u32 n0 = g_drains;
    size_t l0 = g_note_len;
    for (u64 us = 9010000; us <= 10000000; us += 10000)
        hook_tick(us);
    CHECK(g_drains > n0);
    CHECK_EQ(g_note_len, l0);
}

TEST(tick_after_refuses_a_busy_console_and_keeps_the_records)
{
    struct cpuperf_tick t = {0};
    g_drains = g_admits = g_releases = 0;
    g_console_busy = true;
    CHECK(!cpuperf_tick_after(&t, CPUPERF_TICK_RAN)); /* busy console: refuse, no wait, no sleep */
    CHECK_EQ(g_drains, 0u);                           /* nothing drained ... */
    CHECK_EQ(g_releases, 0u);                         /* ... and the console admission not taken */
    CHECK_EQ(t.notes_lock, 0u);                       /* notes_lock released on the refusal */
    g_console_busy = false;
    CHECK(cpuperf_tick_after(&t, CPUPERF_TICK_RAN)); /* a later RAN step drains the retained records */
    CHECK_EQ(g_drains, 1u);
    CHECK_EQ(g_admits, 2u); /* one refused attempt on the busy console, one successful admission */
    CHECK_EQ(g_releases, 1u);
    CHECK_EQ(t.notes_lock, 0u);
}

TEST(tick_after_drains_ran_only_and_the_try_lock_serializes)
{
    struct cpuperf_tick t = {0};
    g_drains = 0;
    g_console_busy = false;
    __atomic_store_n(&t.notes_lock, 1u, __ATOMIC_RELAXED); /* a drainer runs */
    cpuperf_tick_after(&t, CPUPERF_TICK_RAN);
    CHECK_EQ(g_drains, 0); /* no wait, no sleep: the records keep until the next RAN step */
    __atomic_store_n(&t.notes_lock, 0u, __ATOMIC_RELAXED);
    cpuperf_tick_after(&t, CPUPERF_TICK_GATED);
    cpuperf_tick_after(&t, CPUPERF_TICK_BUSY);
    cpuperf_tick_after(&t, CPUPERF_TICK_OFF);
    CHECK_EQ(g_drains, 0); /* only a RAN step drains */
    cpuperf_tick_after(&t, CPUPERF_TICK_RAN);
    CHECK_EQ(g_drains, 1);
    CHECK_EQ(t.notes_lock, 0); /* released for the next drainer */
    cpuperf_tick_after(&t, CPUPERF_TICK_RAN);
    CHECK_EQ(g_drains, 2);
}

/* a dead SMC engine answers all-missing rounds: no heartbeat, so the dead-man fires (review 2026-11-18); no manufactured guard emergency */
TEST(tick_dead_sensor_path_fires_deadman)
{
    rig();
    cpuperf_svc_handover(&R.s, 0);
    R.fs.crash = true;
    bool d = false;
    u32 drops = 0;
    for (u64 k = 1; k <= 1500; k++) {
        vtick(k * 10000, &d);
        drops += d;
    }
    CHECK(R.eng.dead);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL); /* blind: no EMERG, no latch */
    CHECK(R.s.rounds >= 14);
    CHECK(drops >= 1);
    CHECK(R.pol.deadman);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 2); /* the raised cluster dropped to idx 0 */
}

/* ---- the svc host: the service core steps, every vCPU tick only judges ---- */

static void svc_poll_at(u64 us)
{
    fake_smc_set_time(&R.fs, us);
    cpuperf_svc_poll(&R.s, us / 1000);
}

TEST(svc_host_tick_only_judges)
{
    rig();
    cpuperf_svc_handover(&R.s, 0);
    bool d = false;
    u32 sends = R.fs.nlog, rounds = R.s.rounds, nr = R.fp.nr;
    for (u64 k = 1; k <= 100; k++)
        CHECK_EQ(cpuperf_tick_run(&R.t, &R.s, false, k * 10000, &d), CPUPERF_TICK_OFF);
    CHECK_EQ(R.fs.nlog, sends);
    CHECK_EQ(R.s.rounds, rounds);
    CHECK_EQ(R.fp.nr, nr);
    CHECK_EQ(R.t.runs + R.t.gated + R.t.busy, 0);
    CHECK_EQ(R.t.last_us, 0);
}

/* The service core polls every 0.5 ms for 3 s and then hangs; the vCPU ticks judge: no drop while rounds complete, the drop at
 * the first tick more than 5000 ms after the last completed round. */
TEST(svc_host_deadman_after_service_core_hangs)
{
    rig();
    cpuperf_svc_handover(&R.s, 0);
    bool d = false;
    u32 drops = 0;
    u64 us = 0;
    for (; us < 3000000; us += 500) {
        svc_poll_at(us);
        if (us % 10000 == 0) {
            cpuperf_tick_run(&R.t, &R.s, false, us, &d);
            drops += d;
        }
    }
    CHECK_EQ(drops, 0);
    CHECK(R.s.rounds >= 3);
    u64 ok = round_ok();
    CHECK(ok >= 2000 && ok < 3000);
    for (u64 t = us; t <= (ok + CPUPERF_DEADMAN_MS) * 1000; t += 10000) {
        cpuperf_tick_run(&R.t, &R.s, false, t, &d);
        CHECK(!d);
    }
    cpuperf_tick_run(&R.t, &R.s, false, (ok + CPUPERF_DEADMAN_MS) * 1000 + 10000, &d);
    CHECK(d);
    CHECK(R.pol.deadman);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 2);
}

/* The service core's own heartbeat (svc_hb_ms, every poll) is no longer the dead-man's input: polls that never complete a
 * round (the round is stalled by a clock that the svc sees frozen) do not keep the raise alive. */
TEST(svc_host_heartbeat_alone_is_not_enough)
{
    rig();
    cpuperf_svc_handover(&R.s, 0);
    svc_poll_at(0); /* round 0 opens at 0 ms */
    for (u64 k = 1; k <= 600; k++) {
        fake_smc_set_time(&R.fs, k * 10000);
        R.fs.full = true;           /* the mailbox never takes a word */
        cpuperf_svc_poll(&R.s, 0); /* the service core's clock reads 0: the round deadline never passes */
        __atomic_store_n(&R.page.svc_hb_ms, k * 10, __ATOMIC_RELAXED); /* a heartbeat as fresh as it gets */
    }
    CHECK_EQ(R.s.rounds, 0);
    bool d = false;
    cpuperf_tick_run(&R.t, &R.s, false, 6000000, &d);
    CHECK(d);
    CHECK(R.pol.deadman);
}

/* ---- interleavings: two vCPUs enter at once ---- */

static u32 nested_rc;
static bool nested_drop;
static u64 nested_now_us;
static u32 nested_sends, nested_rounds;

static void nested_tick(void)
{
    nested_sends = R.fs.nlog;
    nested_rounds = R.s.rounds;
    nested_rc = cpuperf_tick_run(&R.t, &R.s, true, nested_now_us, &nested_drop);
    nested_sends = R.fs.nlog - nested_sends;
    nested_rounds = R.s.rounds - nested_rounds;
}

/* vCPU B ticks while vCPU A is inside its step (A is in the PSC read of the runtime action): B's step is BUSY and touches
 * nothing, A finishes and releases the lock. */
TEST(interleave_second_vcpu_in_step_is_busy)
{
    rig();
    cpuperf_svc_handover(&R.s, 0);
    nested_now_us = 10000 + CPUPERF_TICK_GATE_US; /* B's gate would be open: only the lock keeps it out */
    hook_fn = nested_tick;
    CHECK_EQ(vtick(10000, NULL), CPUPERF_TICK_RAN);
    CHECK(hook_fn == NULL); /* the hook ran inside A's step */
    CHECK_EQ(nested_rc, CPUPERF_TICK_BUSY);
    CHECK(!nested_drop);
    CHECK_EQ(nested_sends, 0);
    CHECK_EQ(nested_rounds, 0);
    CHECK_EQ(R.t.busy, 1);
    CHECK_EQ(R.t.runs, 1);
    CHECK_EQ(R.t.lock, 0);
    CHECK_EQ(inside_max, 1); /* B never reached the PSC */
    CHECK_EQ(vtick(10000 + CPUPERF_TICK_GATE_US, NULL), CPUPERF_TICK_RAN); /* the next tick of any vCPU runs */
}

/* vCPU B ticks while vCPU A is stuck inside its step and the last round is stale: B's judgement is not held up by A's lock (the
 * drop happens from inside A's access), and B's step is BUSY. */
TEST(interleave_judge_not_blocked_by_step)
{
    rig();
    cpuperf_svc_handover(&R.s, 0);
    nested_now_us = 6000000;
    hook_fn = nested_tick;
    CHECK_EQ(vtick(5000, NULL), CPUPERF_TICK_RAN);
    CHECK_EQ(nested_rc, CPUPERF_TICK_BUSY);
    CHECK(nested_drop);
    CHECK(R.pol.deadman);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 2);
    CHECK_EQ(inside_max, 2); /* the judge's drop ran while A was inside its PSC read (the cross-core window of section 22) */
}

static void nested_judge(void)
{
    nested_drop = cpuperf_tick_deadman(&R.t, &R.s, nested_now_us / 1000);
}

/* Two vCPUs judge at once: B enters while A is inside its drop; the period is A's, B does nothing. */
TEST(interleave_two_judges_one_drop)
{
    rig();
    cpuperf_svc_handover(&R.s, 0);
    nested_now_us = 6000000;
    hook_fn = nested_judge;
    u32 w0 = fake_psc_writes_of(&R.fp, PA1); /* the launch's raise */
    CHECK(cpuperf_tick_deadman(&R.t, &R.s, 6000));
    CHECK(!nested_drop);
    CHECK_EQ(inside_max, 1);
    CHECK_EQ(R.t.judged, 1);
    CHECK_EQ(fake_psc_writes_of(&R.fp, PA1), w0 + 1);
}

/* Real threads: two vCPUs hammer the step with a shared clock that always opens the gate; the hook io sees at most one holder. */
static u64 thr_clock;
static u32 thr_ran, thr_busy, thr_gated;

static void *thr_step(void *arg)
{
    (void)arg;
    for (u32 i = 0; i < 20000; i++) {
        u64 now = __atomic_add_fetch(&thr_clock, CPUPERF_TICK_GATE_US, __ATOMIC_SEQ_CST);
        u32 rc = cpuperf_tick_step(&R.t, &R.s, now);
        __atomic_fetch_add(rc == CPUPERF_TICK_RAN ? &thr_ran : rc == CPUPERF_TICK_BUSY ? &thr_busy : &thr_gated, 1,
                           __ATOMIC_SEQ_CST);
    }
    return NULL;
}

TEST(interleave_threads_step_exclusive)
{
    rig();
    cpuperf_svc_handover(&R.s, 0);
    thr_clock = 0;
    thr_ran = thr_busy = thr_gated = 0;
    pthread_t a, b;
    CHECK_EQ(pthread_create(&a, NULL, thr_step, NULL), 0);
    CHECK_EQ(pthread_create(&b, NULL, thr_step, NULL), 0);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    CHECK_EQ(thr_ran + thr_busy + thr_gated, 40000);
    CHECK(thr_ran > 0);
    CHECK_EQ(R.t.runs, thr_ran);
    CHECK_EQ(R.t.busy, thr_busy);
    CHECK_EQ(R.t.gated, thr_gated);
    CHECK(inside_max <= 1);
    CHECK_EQ(R.t.lock, 0);
}

static u32 thr_drops;

static void *thr_judge(void *arg)
{
    (void)arg;
    if (cpuperf_tick_deadman(&R.t, &R.s, 6000))
        __atomic_fetch_add(&thr_drops, 1, __ATOMIC_SEQ_CST);
    return NULL;
}

TEST(interleave_threads_judge_one_claim)
{
    for (u32 rep = 0; rep < 50; rep++) {
        rig();
        cpuperf_svc_handover(&R.s, 0);
        thr_drops = 0;
        u32 w0 = fake_psc_writes_of(&R.fp, PA1);
        pthread_t th[4];
        for (u32 i = 0; i < 4; i++)
            CHECK_EQ(pthread_create(&th[i], NULL, thr_judge, NULL), 0);
        for (u32 i = 0; i < 4; i++)
            pthread_join(th[i], NULL);
        CHECK_EQ(thr_drops, 1);
        CHECK_EQ(R.t.judged, 1);
        CHECK_EQ(fake_psc_writes_of(&R.fp, PA1), w0 + 1);
        CHECK(R.pol.deadman);
    }
}

/* ---- the park paths: after the hand-over no vCPU ticks again (el2_fatal, NVMe S1 dead, nvme_s1_halt; design.md 26.4 correction) ---- */

/* Tick host: hand-over, then no tick ever again. The park hook drops the raised cluster at once and latches. */
TEST(park_tick_host_no_tick_ever_drops_and_latches)
{
    rig();
    cpuperf_svc_handover(&R.s, 0);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 6);
    CHECK(!R.pol.deadman);
    u32 w0 = fake_psc_writes_of(&R.fp, PA1);
    CHECK(cpuperf_tick_park(&R.s, true));
    CHECK(R.pol.deadman);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 2);
    CHECK_EQ(fake_psc_writes_of(&R.fp, PA1), w0 + 1);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA2)->val), 2); /* a cluster that was not raised is not written */
    /* parking cores call it again and again: no second store while the word is at idx 0, the latch stays */
    for (u32 i = 0; i < 20; i++)
        cpuperf_tick_park(&R.s, true);
    CHECK_EQ(fake_psc_writes_of(&R.fp, PA1), w0 + 1);
    CHECK(R.pol.deadman);
    CHECK_EQ(R.t.lock, 0); /* no lock taken */
}

/* The same raise with a vCPU stuck inside the step (lock held, never released): the park drop does not wait for it. */
TEST(park_does_not_wait_for_the_step_lock)
{
    rig();
    cpuperf_svc_handover(&R.s, 0);
    R.t.lock = 1;
    CHECK(cpuperf_tick_park(&R.s, true));
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 2);
    CHECK(R.pol.deadman);
    CHECK_EQ(R.t.lock, 1);
}

/* Control, svc host: the service core keeps judging, so the park hook does nothing there. Before the hand-over (owner BOOT)
 * it does nothing either. */
TEST(park_svc_host_and_boot_owner_do_nothing)
{
    rig();
    CHECK(!cpuperf_tick_park(&R.s, true)); /* owner BOOT */
    CHECK(!R.pol.deadman);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 6);
    cpuperf_svc_handover(&R.s, 0);
    u32 w0 = fake_psc_writes_of(&R.fp, PA1);
    CHECK(!cpuperf_tick_park(&R.s, false)); /* svc host */
    CHECK(!R.pol.deadman);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 6);
    CHECK_EQ(fake_psc_writes_of(&R.fp, PA1), w0);
    /* and the svc host's own fail-safe is unchanged: the service core hangs, a vCPU tick judges after 5000 ms */
    bool d = false;
    cpuperf_tick_run(&R.t, &R.s, false, (CPUPERF_DEADMAN_MS + 10) * 1000, &d);
    CHECK(d);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 2);
}

/* Without a raised cluster the park hook writes nothing and does not latch. */
TEST(park_without_a_raise_is_silent)
{
    rig();
    cpuperf_svc_handover(&R.s, 0);
    R.pol.st[1].raised = false;
    R.pol.st[1].raise_issued = false;
    u32 nr = R.fp.nr;
    CHECK(!cpuperf_tick_park(&R.s, true));
    CHECK(!R.pol.deadman);
    CHECK_EQ(R.fp.nr, nr);
}

/* ---- plan BU4-3 (task B8-GUARD): the G-TS consumer in both hosts ---- */

static struct tsens_gts_pub GP;
static struct tsens_gts GG;

static void gts_pub(u64 ms, s32 mc, bool present)
{
    struct guard_sample out[GTS_NCLUSTER];
    for (u32 c = 0; c < GTS_NCLUSTER; c++) {
        out[c].present = present;
        out[c].mc = mc;
        out[c].t_ms = ms;
    }
    GG.fresh_mask = present ? 0x7u : 0u;
    tsens_gts_publish(&GP, &GG, out);
}

static void gts_rig(void)
{
    rig();
    memset(&GP, 0, sizeof GP);
    tsens_gts_init(&GG);
    R.s.gts = &GP;
}

/* tick host: each published round is one guard round, taken by whichever vCPU's step runs next; hot rounds lower through the step */
TEST(gts_tick_step_consumes_rounds)
{
    gts_rig();
    cpuperf_svc_handover(&R.s, 0);
    for (u32 r = 0; r < 5; r++) {
        gts_pub(1000u * r, 58000, true);
        for (u64 us = 1000000u * r; us < 1000000u * (r + 1); us += 10000)
            (void)vtick(us, NULL);
        CHECK_EQ(R.s.rounds, r + 1);
        CHECK_EQ(R.s.gts_round, r + 1);
    }
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL);
    gts_pub(5000, 109999, true); /* CTRL engages (just below EMERG): no step on the entry round */
    for (u64 us = 5000000; us < 5200000; us += 10000)
        (void)vtick(us, NULL);
    CHECK_EQ(R.s.gs.mode, GUARD_CTRL);
    CHECK_EQ(R.s.gs.cap[1], 4); /* the entry round only initializes */
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 6); /* unchanged */
    gts_pub(6000, 109999, true); /* the next round steps the controller down one idx */
    for (u64 us = 6000000; us < 6200000; us += 10000)
        (void)vtick(us, NULL);
    CHECK_EQ(R.s.gs.cap[1], 3);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 5); /* idx 3, not a jump */
    CHECK_EQ(R.page.gts_rounds, 7);
}

/* svc host: the service core's poll consumes; the vCPU ticks only judge and never consume */
TEST(gts_svc_host_consumes_ticks_do_not)
{
    gts_rig();
    cpuperf_svc_handover(&R.s, 0);
    gts_pub(0, 58000, true);
    for (u64 k = 1; k <= 50; k++)
        CHECK_EQ(cpuperf_tick_run(&R.t, &R.s, false, k * 10000, NULL), CPUPERF_TICK_OFF);
    CHECK_EQ(R.s.gts_round, 0);
    CHECK_EQ(R.s.rounds, 0);
    svc_poll_at(500000);
    CHECK_EQ(R.s.gts_round, 1);
    CHECK_EQ(R.s.rounds, 1);
}

/* dead-man, tick host (cpu-perf review 2026-11-18, safety item 1): a silent reading core produces completed all-missing rounds, but they do
 * NOT refresh the heartbeat; no LIVE round for more than 5000 ms is the dead-man drop, even while the host keeps stepping */
TEST(gts_tick_deadman)
{
    gts_rig();
    cpuperf_svc_handover(&R.s, 0);
    gts_pub(0, 58000, true);
    (void)vtick(10000, NULL);
    CHECK_EQ(round_ok(), 10);
    /* nothing published: silent rounds at ~3011, 6012, ... count as rounds but leave the heartbeat at 10 ms */
    bool d = false;
    u64 dropped_us = 0;
    for (u64 us = 20000; us < 7000000; us += 10000) {
        (void)vtick(us, &d);
        if (d && !dropped_us)
            dropped_us = us;
        if (us <= 5010000)
            CHECK(!d); /* up to 5000 ms after the last live round */
    }
    CHECK(dropped_us > 5010000 && dropped_us <= 5030000);
    CHECK(R.s.gts_silent >= 2);
    CHECK_EQ(round_ok(), 10); /* a silent round is no heartbeat */
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL); /* no manufactured emergency */
    CHECK(R.pol.deadman);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 2); /* the raised cluster went to idx 0 */
}

/* dead-man, svc host: the service core consumes G-TS rounds, then hangs; a vCPU tick judges the drop */
TEST(gts_svc_host_deadman)
{
    gts_rig();
    cpuperf_svc_handover(&R.s, 0);
    bool d = false;
    for (u32 r = 0; r < 3; r++) {
        gts_pub(1000u * r, 58000, true);
        svc_poll_at(1000000u * r + 500);
        CHECK_EQ(cpuperf_tick_run(&R.t, &R.s, false, 1000000u * r + 1000, &d), CPUPERF_TICK_OFF);
        CHECK(!d);
    }
    CHECK_EQ(round_ok(), 2000);
    for (u64 us = 2010000; us <= 7000000; us += 10000) {
        (void)cpuperf_tick_run(&R.t, &R.s, false, us, &d);
        CHECK(!d); /* up to 5000 ms after the last round */
    }
    (void)cpuperf_tick_run(&R.t, &R.s, false, 7010000, &d);
    CHECK(d);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 2);
}

/* two vCPUs enter the step at once: B ticks while A is inside its step (in the PSC read of the runtime action, after A consumed the
 * round): B is BUSY, the round is consumed exactly once */
static void gts_nested(void)
{
    nested_rounds = R.s.rounds;
    nested_rc = cpuperf_tick_run(&R.t, &R.s, true, nested_now_us, &nested_drop);
    nested_rounds = R.s.rounds - nested_rounds;
}

TEST(gts_interleave_round_consumed_once)
{
    gts_rig();
    cpuperf_svc_handover(&R.s, 0);
    gts_pub(10, 58000, true);
    nested_now_us = 10000 + CPUPERF_TICK_GATE_US;
    hook_fn = gts_nested;
    CHECK_EQ(vtick(10000, NULL), CPUPERF_TICK_RAN);
    CHECK(hook_fn == NULL);
    CHECK_EQ(nested_rc, CPUPERF_TICK_BUSY);
    CHECK_EQ(nested_rounds, 0);
    CHECK_EQ(R.s.rounds, 1);
    CHECK_EQ(R.s.gts_round, 1);
    CHECK_EQ(vtick(10000 + CPUPERF_TICK_GATE_US, NULL), CPUPERF_TICK_RAN); /* nothing new: no second guard round */
    CHECK_EQ(R.s.rounds, 1);
}

/* threads: a reading core publishes while four vCPU threads tick; every guard round is a distinct published round or a silent one */
static u64 gthr_clock;
static volatile int gthr_stop;

static void *gthr_vcpu(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&gthr_stop, __ATOMIC_ACQUIRE)) {
        u64 us = __atomic_add_fetch(&gthr_clock, 700, __ATOMIC_RELAXED);
        (void)cpuperf_tick_run(&R.t, &R.s, true, us, NULL);
    }
    return NULL;
}

TEST(gts_interleave_threads)
{
    pthread_t t[4];
    u32 pubs = 0;

    gts_rig();
    cpuperf_svc_handover(&R.s, 0);
    gthr_clock = 0;
    gthr_stop = 0;
    for (u32 i = 0; i < 4; i++)
        CHECK_EQ(pthread_create(&t[i], NULL, gthr_vcpu, NULL), 0);
    for (u32 r = 0; r < 2000; r++) {
        u64 ms = __atomic_load_n(&gthr_clock, __ATOMIC_RELAXED) / 1000u;
        gts_pub(ms, 58000, true);
        pubs++;
    }
    __atomic_store_n(&gthr_stop, 1, __ATOMIC_RELEASE);
    for (u32 i = 0; i < 4; i++)
        pthread_join(t[i], NULL);
    CHECK(R.s.rounds <= pubs + R.s.gts_silent);
    CHECK(R.s.gts_round <= pubs);
    CHECK_EQ(R.t.lock, 0);
    CHECK_EQ(inside_max <= 1, 1); /* never two vCPUs inside the PSC io */
}
