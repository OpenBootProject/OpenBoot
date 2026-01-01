// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_gpu_job.h"

/* S10: the DVFS guard verdict classes and the wake reset decisions of core/agx_gpu_job.c, over a bare device: only the power block (T1), the config block (CFG), the
 * GFX1 crashlog buffer and the fake OS' clock are scripted. Every case is one of the guard facts of agx_dvfs.h (hwq4-7c, lq5-e2, gp-q3, gp-p1, the idle-off park). The
 * monitor's own tests (tests/agx_el2_host/test_fwboot.c) check that its printed lines follow from these verdicts. */

static fake_os f;
static struct agx_gpu g;
static uint8_t pbuf[0x12728 + 64] __attribute__((aligned(16)));
static uint8_t cbuf[0x2000] __attribute__((aligned(16)));
static uint8_t crashbuf[AGX_CRASH_BYTES] __attribute__((aligned(16)));
static uint64_t ticks;
static unsigned mapped, unmapped;
static uint64_t tick_step_per_us; /* the fake clock's advance per udelay microsecond */
static uint64_t pb_tick_step;     /* PB+0x12188 advance per udelay (the GFX1 tick running) */
static unsigned resume_after, nud; /* 152: the tick starts moving after this many udelay calls (0 = never scripted) */

static uint64_t clk(agx_os *os) { (void)os; return ticks; }

static void on_udelay(fake_os *ff)
{
    (void)ff;
    if (resume_after && ++nud >= resume_after)
        pb_tick_step = 0x186a;
    ticks += tick_step_per_us * 1000; /* the wake reset steps are 1 ms, the guard's is 2 ms: the test only needs time to pass */
    if (pb_tick_step) {
        uint64_t t = agx_dvfs_get64(pbuf, AGX_DVFS_PB_T_LAST) + pb_tick_step;

        agx_dvfs_put32(pbuf, AGX_DVFS_PB_T_LAST, (uint32_t)t);
        agx_dvfs_put32(pbuf, AGX_DVFS_PB_T_LAST + 4, (uint32_t)(t >> 32));
    }
}

static void *map_crash(agx_os *os, uint64_t pa, size_t bytes)
{
    (void)os;
    (void)bytes;
    mapped++;
    return pa == 0x100025e0000ull ? crashbuf : NULL;
}

static void unmap_crash(agx_os *os, void *va, size_t bytes)
{
    (void)os;
    (void)va;
    (void)bytes;
    unmapped++;
}

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static uint8_t *PB(void) { return pbuf; }

/* a healthy, un-parked controller: quantum 0x186a, every cap 1300, mode 0, target 1300, AFR limiter off, idle-off off, GPU on */
static void setup(void)
{
    fake_os_init(&f);
    f.os.now_ticks = clk;
    f.os.map_phys = map_crash;
    f.os.unmap_phys = unmap_crash;
    f.on_udelay = on_udelay;
    ticks = 1000;
    mapped = unmapped = 0;
    tick_step_per_us = 24;
    resume_after = nud = 0;
    pb_tick_step = 0x186a;
    memset(&g, 0, sizeof g);
    g.dev.os = &f.os;
    g.fw.res[AGX_FWRES_T1].va = pbuf;
    g.fw.t1_off[AGX_FWINIT_T1_HW] = 0;
    g.fw.res[AGX_FWRES_CFG].va = cbuf;
    memset(pbuf, 0, sizeof pbuf);
    memset(cbuf, 0, sizeof cbuf);
    put32(pbuf, AGX_DVFS_PB_QUANTUM);
    put32(PB() + AGX_DVFS_PB_QUANTUM, 0x186a);
    put32(PB() + AGX_DVFS_PB_CUR, 1);
    put32(PB() + AGX_DVFS_PB_TARGET, 1300);
    put32(PB() + AGX_DVFS_PB_PERF_BASE, 100);
    put32(PB() + AGX_DVFS_PB_PERF_REQ, 100);
    put32(PB() + AGX_DVFS_PB_T_LAST, 0x5000);
    {
        static const uint32_t caps[] = {AGX_DVFS_PB_CAP_AVGPWR, AGX_DVFS_PB_CAP_FASTDIE, AGX_DVFS_PB_CAP_PPM, AGX_DVFS_PB_CAP_4, AGX_DVFS_PB_CAP_C, AGX_DVFS_PB_CAP_F};

        for (unsigned i = 0; i < sizeof caps / sizeof caps[0]; i++)
            put32(PB() + caps[i], 1300);
    }
    put32(cbuf + AGX_DVFS_CFG_CAP, 1300);
    put32(cbuf + AGX_DVFS_CFG_PWRIF, 1300);
    put32(cbuf + AGX_DVFS_CFG_LIM0, 1);
    put32(cbuf + AGX_DVFS_CFG_LIM1, 0);
}

static void crash_present(void)
{
    uint8_t *cl = crashbuf;

    memset(cl, 0, sizeof crashbuf);
    put32(cl, 0x434c4845); put32(cl + 4, 0x303); put32(cl + 8, 0x9c0); put32(cl + 12, 0x804);
    put32(cl + 0x20, 0x43766572); put32(cl + 0x28, 0x300); put32(cl + 0x2c, 0x80);
    put32(cl + 0xa0, 0x4374696d); put32(cl + 0xa8, 0x100); put32(cl + 0xac, 0x20);
    put32(cl + 0xc0, 0x43726738); put32(cl + 0xc8, 0x401); put32(cl + 0xcc, 0x360);
    put32(cl + 0x1d8, 0x0001a9c8); put32(cl + 0x1dc, 0xfffffc00);
    put32(cl + 0x400, 0x001030e8); put32(cl + 0x404, 0xfffffc04); put32(cl + 0x410, 0x96000006);
    g.bu.fw1 = (void *)&g.fw1; /* only tested against NULL */
    g.fw1.stage = 1;
    g.fw1.rtkit.crashlog_offer = (struct agx_rtkit_offer){.addr = 0x100025e0000ull, .unit = 1, .count = 8, .seen = 1};
}

TEST(no_power_or_config_block_means_nothing_to_judge_and_the_kick_may_go) {
    struct agx_gpu_verdict v;

    setup();
    g.fw.res[AGX_FWRES_T1].va = NULL;
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_OK);
    CHECK_EQ(v.note, AGX_GUARD_UNJUDGED);
    CHECK_STR(v.reason, "SAFE");
    CHECK(agx_gpu_kick_allowed(&g));
    setup();
    g.fw.res[AGX_FWRES_CFG].va = NULL;
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_OK);
    CHECK_EQ(v.note, AGX_GUARD_UNJUDGED);
    CHECK_EQ(f.udelays, 0);
}

TEST(quantum_zero_with_nothing_special_is_ok_and_reads_no_tick_clock) {
    struct agx_gpu_verdict v;

    setup();
    put32(PB() + AGX_DVFS_PB_QUANTUM, 0);
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_OK);
    CHECK_EQ(v.note, AGX_GUARD_OK);
    CHECK(!v.ticked);
    CHECK(!v.parked);
    CHECK_EQ(v.q, 0);
    CHECK_EQ(f.udelays, 0);
    CHECK_EQ(mapped, 0); /* no quantum: the GFX1 crash buffer is not even looked at */
}

TEST(a_cap_word_below_100_with_the_quantum_set_is_the_freeze_class_and_is_refused) {
    struct agx_gpu_verdict v;

    setup();
    put32(PB() + AGX_DVFS_PB_CAP_PPM, 99);
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_NO_CAP);
    CHECK_EQ(v.v, AGX_DVFS_NO_CAP);
    CHECK_EQ(v.note, AGX_GUARD_REFUSED);
    CHECK_STR(v.reason, "UNSAFE: quantum set and a cap word < 100");
    CHECK(!agx_gpu_kick_allowed(&g));
    /* the force word does not override this class */
    CHECK_EQ(agx_gpu_dvfs_guard(&g, AGX_DVFS_FORCE_WORD, &v), AGX_DVFS_NO_CAP);
}

TEST(a_target_below_100_and_duty_cycle_mode_and_a_bad_mode_are_refused) {
    struct agx_gpu_verdict v;

    setup();
    put32(PB() + AGX_DVFS_PB_TARGET, 50);
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_LOW_TARGET);
    setup();
    put32(PB() + AGX_DVFS_PB_MODE, 2);
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_DUTY);
    setup();
    put32(PB() + AGX_DVFS_PB_MODE, 7);
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_BAD_MODE);
    CHECK_STR(v.reason, "UNSAFE: PB+0xc mode not 0/2");
}

TEST(quantum_with_the_afr_limiter_off_and_the_tick_moving_is_safe_gp_q3) {
    struct agx_gpu_verdict v;

    setup();
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_OK);
    CHECK_EQ(v.note, AGX_GUARD_SAFE_QUANTUM);
    CHECK(v.ticked);
    CHECK_EQ(v.tick, 1);
    CHECK(v.t1 != v.t0);
    CHECK_EQ(v.q, 0x186a);
    CHECK_EQ(f.udelays, 1);
    CHECK_EQ(f.udelay_us, 2000);
    CHECK(agx_gpu_kick_allowed(&g));
}

TEST(a_stopped_tick_clock_is_refused_even_with_the_force_word) {
    struct agx_gpu_verdict v;

    setup();
    pb_tick_step = 0; /* PB+0x12188 does not move */
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_TICK_STOPPED);
    CHECK_EQ(v.tick, 0);
    CHECK_EQ(v.note, AGX_GUARD_REFUSED);
    CHECK_STR(v.reason, "UNSAFE: quantum set and the GFX1 tick clock PB+0x12188 did not move");
    CHECK_EQ(agx_gpu_dvfs_guard(&g, AGX_DVFS_FORCE_WORD, &v), AGX_DVFS_TICK_STOPPED);
    /* a clock too short to judge (less than two quanta passed) is "not measured", not "stopped" */
    tick_step_per_us = 0;
    CHECK(agx_gpu_dvfs_guard(&g, 0, &v) != AGX_DVFS_TICK_STOPPED);
    CHECK_EQ(v.tick, -1);
    pb_tick_step = 0x186a; /* ... and a clock that moved is "moved" however short the wait */
    CHECK(agx_gpu_dvfs_guard(&g, 0, &v) == AGX_DVFS_OK);
    CHECK_EQ(v.tick, 1);
}

TEST(the_lq5_e2_class_quantum_with_the_afr_limiter_on_needs_the_force_word_for_one_job) {
    struct agx_gpu_verdict v;

    setup();
    put32(cbuf + AGX_DVFS_CFG_LIM1, 1);
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_TIMEOUT_CLASS);
    CHECK_EQ(v.note, AGX_GUARD_REFUSED);
    CHECK(strstr(v.reason, "lq5-e2 class") != NULL);
    CHECK_EQ(agx_gpu_dvfs_guard(&g, AGX_DVFS_FORCE_WORD, &v), AGX_DVFS_OK);
    CHECK_EQ(v.note, AGX_GUARD_FORCED);
}

TEST(idle_off_with_quantum_zero_is_the_gp_p1_class) {
    struct agx_gpu_verdict v;

    setup();
    put32(PB() + AGX_DVFS_PB_QUANTUM, 0);
    put32(cbuf + AGX_DVFS_CFG_PWRMGT, 1);
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_IDLEOFF_NOQ);
    CHECK_EQ(v.pwrmgt, 1);
    CHECK_EQ(agx_gpu_dvfs_guard(&g, AGX_DVFS_FORCE_WORD, &v), AGX_DVFS_OK);
    CHECK_EQ(v.note, AGX_GUARD_FORCED);
}

TEST(a_parked_gpu_with_sane_caps_is_the_designed_wake_and_its_tick_is_not_judged) {
    struct agx_gpu_verdict v;

    setup();
    put32(cbuf + AGX_DVFS_CFG_PWRMGT, 1);
    put32(PB() + AGX_DVFS_PB_CUR, 0);
    put32(PB() + AGX_DVFS_PB_DUTY, AGX_DVFS_SUB_OFF);
    put32(PB() + AGX_DVFS_PB_TARGET, 0); /* stale while parked */
    put32(PB() + AGX_DVFS_PB_MODE, 2);
    pb_tick_step = 0;
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_OK);
    CHECK_EQ(v.note, AGX_GUARD_SAFE_PARKED);
    CHECK(v.parked);
    CHECK(!v.ticked);
    CHECK_EQ(f.udelays, 0);
    CHECK_EQ(v.cur, 0);
    CHECK_EQ(v.sub, AGX_DVFS_SUB_OFF);
    put32(PB() + AGX_DVFS_PB_CAP_F, 10); /* a cap word below 100 is refused even when parked */
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_NO_CAP);
}

TEST(a_crashed_gfx1_is_refused_before_anything_else_and_the_force_word_does_not_help) {
    struct agx_gpu_verdict v;

    setup();
    crash_present();
    CHECK_EQ(agx_gpu_dvfs_guard(&g, AGX_DVFS_FORCE_WORD, &v), AGX_DVFS_GFX1_CRASHED);
    CHECK_EQ(v.note, AGX_GUARD_CRASHED);
    CHECK(v.crash_pc == 0xfffffc000001a9c8ull);
    CHECK_STR(v.reason, "UNSAFE: GFX1 has crashed (crashlog written)");
    CHECK_EQ(f.udelays, 0); /* decided before the tick was read */
    CHECK_EQ(mapped, 1);
    CHECK_EQ(unmapped, 1);
    CHECK(!agx_gpu_kick_allowed(&g));
    /* the buffer of a GFX1 that never crashed holds the fill: no refusal */
    memset(crashbuf, 0xef, sizeof crashbuf);
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_OK);
}

TEST(gfx1_crash_reports_each_case_of_its_return_code) {
    struct agx_dvfs_crash o;

    setup();
    CHECK_EQ(agx_gpu_gfx1_crash(&g, &o), -2); /* role 1 not booted */
    crash_present();
    CHECK_EQ(agx_gpu_gfx1_crash(&g, &o), 1);
    CHECK(o.pc == 0xfffffc000001a9c8ull);
    CHECK_EQ(o.esr, 0x96000006u);
    put32(crashbuf + 0xcc, 0x100); /* a register section too short */
    CHECK_EQ(agx_gpu_gfx1_crash(&g, &o), -1);
    memset(crashbuf, 0xef, sizeof crashbuf);
    CHECK_EQ(agx_gpu_gfx1_crash(&g, &o), 0);
    g.fw1.rtkit.crashlog_offer.addr = 0x1000;
    CHECK_EQ(agx_gpu_gfx1_crash(&g, &o), -2); /* not mappable */
    g.fw1.rtkit.crashlog_offer.addr = 0x100025e0000ull;
    g.fw1.rtkit.crashlog_offer.seen = 0;
    CHECK_EQ(agx_gpu_gfx1_crash(&g, &o), -2); /* no offer */
    g.fw1.rtkit.crashlog_offer.seen = 1;
    g.fw1.stage = 0;
    CHECK_EQ(agx_gpu_gfx1_crash(&g, &o), -2);
    g.fw1.stage = 1;
    g.dev.os->map_phys = NULL;
    CHECK_EQ(agx_gpu_gfx1_crash(&g, &o), -2); /* an OS layer without map_phys */
}

/* ---- the wake reset ---- */

struct wr_seen {
    unsigned waits, jobs;
    uint32_t drained;
};

static void wr_wait_begin(void *ctx) { ((struct wr_seen *)ctx)->waits++; }
static void wr_job_waited(void *ctx, const struct agx_gpu_wr_res *r)
{
    (void)r;
    ((struct wr_seen *)ctx)->jobs++;
}

static void wr_state_parked(uint32_t demand)
{
    put32(PB() + AGX_DVFS_PB_CUR, 0);
    put32(PB() + AGX_DVFS_PB_DUTY, AGX_DVFS_SUB_OFF);
    put32(PB() + AGX_DVFS_PB_PERF_REQ, demand);
    put32(cbuf + AGX_DVFS_CFG_PWRMGT, 1);
    g.fw.params.pwr_idle_off = 1;
}

static struct wr_seen seen;
static struct agx_gpu_hooks wait_h;
static struct agx_gpu_wr_hooks wr_h;
static void wr_setup(unsigned mode)
{
    setup();
    memset(&seen, 0, sizeof seen);
    wait_h = (struct agx_gpu_hooks){wr_wait_begin, NULL, &seen.drained, NULL, &seen};
    wr_h = (struct agx_gpu_wr_hooks){&wait_h, wr_job_waited, &seen};
    agx_wake_reset_init(&g.wr, mode);
}

TEST(wake_reset_skips_when_off_or_without_idle_off_or_without_blocks) {
    struct agx_gpu_wr_res r;

    wr_setup(AGX_WAKE_RESET_WORD);
    wr_state_parked(1300);
    g.wr.mode = AGX_WAKE_RESET_OFF;
    agx_gpu_wake_reset_after(&g, &wr_h, &r);
    CHECK_EQ(r.outcome, AGX_WR_SKIP);
    g.wr.mode = AGX_WAKE_RESET_WORD;
    g.fw.params.pwr_idle_off = 0;
    agx_gpu_wake_reset_after(&g, &wr_h, &r);
    CHECK_EQ(r.outcome, AGX_WR_SKIP);
    g.fw.params.pwr_idle_off = 1;
    g.fw.res[AGX_FWRES_CFG].va = NULL;
    agx_gpu_wake_reset_after(&g, &wr_h, &r);
    CHECK_EQ(r.outcome, AGX_WR_SKIP);
    CHECK_EQ(g.wr.issued, 0);
    CHECK_EQ(f.udelays, 0);
}

TEST(wake_reset_word_mode_writes_the_base_once_per_busy_job) {
    struct agx_gpu_wr_res r;

    wr_setup(AGX_WAKE_RESET_WORD);
    wr_state_parked(1300);
    agx_gpu_wake_reset_after(&g, &wr_h, &r);
    CHECK_EQ(r.outcome, AGX_WR_WORD);
    CHECK_EQ(r.waited, 0);
    CHECK_EQ(r.demand, 1300);
    CHECK_EQ(r.base, 100);
    CHECK_EQ(r.readback, 100);
    CHECK_EQ(agx_dvfs_get32(PB(), AGX_DVFS_PB_PERF_REQ), 100);
    CHECK_EQ(g.wr.issued, 1);
    CHECK_EQ(seen.jobs, 0);
    /* a second call for the same busy job does nothing; a new busy job arms it again */
    put32(PB() + AGX_DVFS_PB_PERF_REQ, 1300);
    agx_gpu_wake_reset_after(&g, &wr_h, &r);
    CHECK_EQ(r.outcome, AGX_WR_NOTHING);
    CHECK_EQ(agx_dvfs_get32(PB(), AGX_DVFS_PB_PERF_REQ), 1300);
    agx_wake_reset_busy(&g.wr);
    agx_gpu_wake_reset_after(&g, &wr_h, &r);
    CHECK_EQ(r.outcome, AGX_WR_WORD);
    CHECK_EQ(g.wr.issued, 2);
}

TEST(wake_reset_with_the_demand_at_the_base_has_nothing_to_do) {
    struct agx_gpu_wr_res r;

    wr_setup(AGX_WAKE_RESET_JOB);
    wr_state_parked(100);
    agx_gpu_wake_reset_after(&g, &wr_h, &r);
    CHECK_EQ(r.outcome, AGX_WR_NOTHING);
    CHECK_EQ(r.demand, 100);
    CHECK_EQ(r.base, 100);
    CHECK_EQ(g.wr.issued, 0);
    CHECK_EQ(g.nops, 0);
}

TEST(wake_reset_waits_up_to_the_park_limit_in_one_ms_steps_and_then_does_nothing) {
    struct agx_gpu_wr_res r;

    wr_setup(AGX_WAKE_RESET_WORD);
    wr_state_parked(1300);
    put32(PB() + AGX_DVFS_PB_CUR, 1); /* the GPU never parks */
    agx_gpu_wake_reset_after(&g, &wr_h, &r);
    CHECK_EQ(r.outcome, AGX_WR_NOT_PARKED);
    CHECK_EQ(r.waited, AGX_WAKE_RESET_PARK_MS);
    CHECK_EQ(r.demand, 1300);
    CHECK_EQ(seen.waits, AGX_WAKE_RESET_PARK_MS); /* the wait hook ran before every 1-ms wait */
    CHECK_EQ(f.udelays, AGX_WAKE_RESET_PARK_MS);
    CHECK_EQ(g.wr.issued, 0);
    CHECK_EQ(agx_dvfs_get32(PB(), AGX_DVFS_PB_PERF_REQ), 1300);
}

static unsigned park_after;
static void park_later(fake_os *ff)
{
    on_udelay(ff);
    if (ff->udelays == park_after)
        put32(PB() + AGX_DVFS_PB_CUR, 0);
}

TEST(wake_reset_waits_for_the_park_and_reports_the_time_it_took) {
    struct agx_gpu_wr_res r;

    wr_setup(AGX_WAKE_RESET_WORD);
    wr_state_parked(1300);
    put32(PB() + AGX_DVFS_PB_CUR, 1);
    park_after = 7;
    f.on_udelay = park_later;
    agx_gpu_wake_reset_after(&g, &wr_h, &r);
    CHECK_EQ(r.outcome, AGX_WR_WORD);
    CHECK_EQ(r.waited, 7);
    CHECK_EQ(seen.waits, 7);
}

TEST(wake_reset_a_latched_fault_ends_the_wait_at_once) {
    struct agx_gpu_wr_res r;

    wr_setup(AGX_WAKE_RESET_WORD);
    wr_state_parked(1300);
    put32(PB() + AGX_DVFS_PB_CUR, 1);
    g.dev.sapt_fatal = 1;
    agx_gpu_wake_reset_after(&g, &wr_h, &r);
    CHECK_EQ(r.outcome, AGX_WR_NOT_PARKED);
    CHECK_EQ(r.waited, 0);
    CHECK_EQ(f.udelays, 0);
}

TEST(wake_reset_job_mode_with_a_refused_send_leaves_the_latch_set_and_names_the_kernel) {
    struct agx_gpu_wr_res r;

    wr_setup(AGX_WAKE_RESET_JOB);
    wr_state_parked(1300);
    /* no KSM on this bare device: the send of the short kernel is refused */
    agx_gpu_wake_reset_after(&g, &wr_h, &r);
    CHECK(r.outcome == AGX_WR_JOB_NOT_SENT || r.outcome == AGX_WR_NO_KERN);
    if (r.outcome == AGX_WR_JOB_NOT_SENT) {
        CHECK(r.st != AGX_OK);
        CHECK(r.kidx == AGX_WAKE_RESET_KERN || r.kidx == AGX_WAKE_RESET_KERN_FALLBACK);
    }
    CHECK_EQ(g.wr.issued, r.outcome == AGX_WR_JOB_NOT_SENT ? 1 : 0); /* issued is counted before the send, as the monitor did */
    CHECK_EQ(seen.jobs, 0);
}

/* ---- CompletionMode 1: the guard reuses a recent proof that GFX1's tick runs (COMPLETION-IRQ.md section 5) ---- */

static void bump_tlast(uint64_t by)
{
    uint64_t t = agx_dvfs_get64(pbuf, AGX_DVFS_PB_T_LAST) + by;

    agx_dvfs_put32(pbuf, AGX_DVFS_PB_T_LAST, (uint32_t)t);
    agx_dvfs_put32(pbuf, AGX_DVFS_PB_T_LAST + 4, (uint32_t)(t >> 32));
}

TEST(guard_mode_one_skips_the_spin_when_the_clock_word_moved_since_a_young_proof) {
    struct agx_gpu_verdict v;
    unsigned d1;

    setup();
    g.compl_mode = 1;
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_OK); /* no proof yet: the old spin */
    CHECK_EQ(g.cstat.guard_spins, 1);
    CHECK_EQ(g.cstat.guard_skips, 0);
    d1 = f.udelays;
    CHECK(d1 > 0);
    ticks += 24000ull * 5; /* 5 ms later, the tick ran in between: the word is newer */
    bump_tlast(0x186a * 19);
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_OK);
    CHECK_EQ(g.cstat.guard_skips, 1);
    CHECK_EQ(f.udelays, d1);  /* no delay at all */
    CHECK_EQ(v.tick, 1);
    CHECK(v.ticked);
    CHECK(v.t1 != v.t0);
    CHECK_EQ(v.note, AGX_GUARD_SAFE_QUANTUM);
}

TEST(guard_mode_one_spins_again_when_the_proof_is_old_or_the_clock_word_did_not_move) {
    struct agx_gpu_verdict v;

    setup();
    g.compl_mode = 1;
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_OK);
    ticks += 24000ull * (AGX_GUARD_REUSE_MS + 5); /* older than the reuse window */
    bump_tlast(0x186a * 100);
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_OK);
    CHECK_EQ(g.cstat.guard_skips, 0);
    CHECK_EQ(g.cstat.guard_spins, 2);
    /* a clock word that did not move since the proof is not a proof: the spin runs, finds the tick stopped and refuses */
    ticks += 24000ull * 2;
    pb_tick_step = 0;
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_TICK_STOPPED);
    CHECK_EQ(g.cstat.guard_skips, 0);
    CHECK_EQ(g.cstat.guard_spins, 3);
    /* the refusal cleared the proof: even a moved word costs a spin next time */
    pb_tick_step = 0x186a;
    bump_tlast(0x186a * 3);
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_OK);
    CHECK_EQ(g.cstat.guard_skips, 0);
    CHECK_EQ(g.cstat.guard_spins, 4);
}

TEST(guard_mode_zero_never_skips) {
    struct agx_gpu_verdict v;

    setup();
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_OK);
    ticks += 24000ull * 5;
    bump_tlast(0x186a * 19);
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_OK);
    CHECK_EQ(g.cstat.guard_skips, 0);
    CHECK_EQ(g.cstat.guard_spins, 2);
}

TEST(guard_mode_one_still_refuses_a_crashed_gfx1_without_looking_at_the_cache) {
    struct agx_gpu_verdict v;

    setup();
    g.compl_mode = 1;
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_OK);
    crash_present();
    ticks += 24000ull * 2;
    bump_tlast(0x186a * 7);
    CHECK_EQ(agx_gpu_dvfs_guard(&g, 0, &v), AGX_DVFS_GFX1_CRASHED);
    CHECK_EQ(g.cstat.guard_skips, 0);
}

/* 152 (run 151: 35 of DWM's kicks were refused once with "tick clock did not move" and the work was lost): the submit paths judge again, a few ms later, and kick when the tick runs by then */
TEST(a_refused_kick_is_judged_again_and_goes_when_the_tick_starts_moving) {
    struct agx_gpu_verdict v, first;
    unsigned tries = 0;

    setup();
    pb_tick_step = 0;
    resume_after = 250; /* the first judgement spins 100 x 20 us, then 5 ms, the second the same: the third finds the tick moving */
    CHECK_EQ(agx_gpu_dvfs_guard_retry(&g, 0, &v, &first, &tries), AGX_DVFS_OK);
    CHECK_EQ(tries, 3);
    CHECK_EQ(first.v, AGX_DVFS_TICK_STOPPED);
    CHECK_EQ(first.tick, 0);
    CHECK_EQ(first.q, 0x186a);
    CHECK_EQ(first.mode, 0);
    CHECK_EQ(first.target, 1300);
    CHECK_EQ(first.min_cap, 1300);
    CHECK_EQ(v.v, AGX_DVFS_OK);
}

TEST(a_tick_that_never_moves_is_refused_after_the_bounded_retries) {
    struct agx_gpu_verdict v, first;
    unsigned tries = 0;

    setup();
    pb_tick_step = 0;
    CHECK_EQ(agx_gpu_dvfs_guard_retry(&g, 0, &v, &first, &tries), AGX_DVFS_TICK_STOPPED);
    CHECK_EQ(tries, AGX_GUARD_RETRIES);
    CHECK_EQ(v.note, AGX_GUARD_REFUSED);
    agx_gpu_guard_log(&g, "test", &v);              /* one line with every input */
}

TEST(a_crashed_gfx1_is_final_the_guard_is_not_retried) {
    struct agx_gpu_verdict v, first;
    unsigned tries = 0;

    setup();
    crash_present();
    CHECK_EQ(agx_gpu_dvfs_guard_retry(&g, 0, &v, &first, &tries), AGX_DVFS_GFX1_CRASHED);
    CHECK_EQ(tries, 1);
}

TEST(a_healthy_kick_costs_one_judgement) {
    struct agx_gpu_verdict v, first;
    unsigned tries = 0;

    setup();
    CHECK_EQ(agx_gpu_dvfs_guard_retry(&g, 0, &v, &first, &tries), AGX_DVFS_OK);
    CHECK_EQ(tries, 1);
}
