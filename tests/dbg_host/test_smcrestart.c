// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* smc_restart_core.c: the platform restart (PMU boot_stage, SMC MBSE rest + phra, watchdog fallback). The one SMC write over the real engine and the scripted fake
 * SMC, and the sequence over recording ops with a model clock: the order, the fallback after one second, every refusal and the off switch. No hardware. */
#include "dbg_test.h"
#include "fake_smc.h"
#include "smc_engine.h"
#include "smc_proto.h"
#include "smc_restart_core.h"
#include <setjmp.h>
#include <stdio.h>
#include <string.h>

#define STEP 10u /* fake microseconds per now_us() call of the fake SMC */

/* ---- the codes: what the maintainer approved, spelled once ---- */

TEST(restart_constants_are_mbse_rest_phra)
{
    char s[5];

    CHECK_EQ(SMC_RESTART_KEY_MBSE, smc_fourcc("MBSE"));
    CHECK_EQ(SMC_RESTART_VAL_REST, smc_fourcc("rest"));
    CHECK_EQ(SMC_RESTART_VAL_PHRA, smc_fourcc("phra"));
    smc_fourcc_str(SMC_RESTART_KEY_MBSE, s);
    CHECK_STR(s, "MBSE");
    CHECK_EQ(SMC_RESTART_OP_WRITE, 0x11u);
    CHECK_EQ(SMC_RESTART_ALIVE_US, 1000000u); /* macOS waits 1 s for the SMC's restart, then panics */
}

/* ---- the one SMC write ---- */

static u32 win_val;
static u32 win_puts;
static u64 win_seen;

static void win_put(void *ctx, u64 win, u32 v)
{
    (void)ctx;
    win_val = v;
    win_puts++;
    win_seen = win;
}

static u64 write_cmd(u32 key)
{
    return (u64)SMC_RESTART_OP_WRITE | 4ULL << 16 | (u64)key << 32;
}

static void rig(struct fake_smc *f, struct smc_engine *e, struct smc_restart_win *w)
{
    fake_smc_init(f, STEP);
    smc_eng_init(e, fake_smc_xport(f), SMC_REQ_TIMEOUT_US, 0);
    win_val = 0;
    win_puts = 0;
    win_seen = 0;
    *w = (struct smc_restart_win){.put = win_put, .ctx = NULL, .win = 0x28de00040ULL};
}

TEST(restart_write_is_a_four_byte_write_key_with_the_value_in_the_window)
{
    struct fake_smc f;
    struct smc_engine e;
    struct smc_restart_win w;

    rig(&f, &e, &w);
    fake_smc_script(&f, write_cmd(SMC_RESTART_KEY_MBSE), 0, 0, 0, 100, -1);
    CHECK_EQ(smc_restart_write(&e, &w, SMC_RESTART_KEY_MBSE, SMC_RESTART_VAL_PHRA), 0);
    CHECK_EQ(win_puts, 1);
    CHECK_EQ(win_val, 0x70687261u);    /* 'phra': stored little endian, the bytes in memory are 61 72 68 70, as the kext stores the tag */
    CHECK_EQ(win_seen, 0x28de00040ULL);
    CHECK_EQ(f.nlog, 1);
    CHECK_EQ(f.log[0] & 0xffU, 0x11);                 /* WRITE_KEY */
    CHECK_EQ((f.log[0] >> 16) & 0xffU, 4);            /* four data bytes */
    CHECK_EQ(f.log[0] >> 32, smc_fourcc("MBSE"));     /* the key */
    CHECK_EQ(f.log[0] & ~0xf000ULL, write_cmd(SMC_RESTART_KEY_MBSE)); /* nothing else in the word */
}

TEST(restart_write_opts_the_write_opcode_into_the_engine_and_only_that_one)
{
    struct fake_smc f;
    struct smc_engine e;
    struct smc_restart_win w;
    u8 id = 0;

    rig(&f, &e, &w);
    CHECK_EQ(smc_eng_submit(&e, write_cmd(SMC_RESTART_KEY_MBSE), &id), SMC_ENG_EPERM); /* an engine nobody opted in refuses the write */
    fake_smc_script(&f, write_cmd(SMC_RESTART_KEY_MBSE), 0, 0, 0, 100, -1);
    CHECK_EQ(smc_restart_write(&e, &w, SMC_RESTART_KEY_MBSE, SMC_RESTART_VAL_REST), 0);
    CHECK_EQ(e.extra_op, 0x11);
    CHECK_EQ(smc_eng_submit(&e, 0x17ULL, &id), SMC_ENG_EPERM); /* RW_KEY and the rest stay refused */
}

TEST(restart_write_reports_a_refusal_a_silence_and_a_dead_engine)
{
    struct fake_smc f;
    struct smc_engine e;
    struct smc_restart_win w;

    rig(&f, &e, &w);
    fake_smc_script(&f, write_cmd(SMC_RESTART_KEY_MBSE), 0x84, 0, 0, 100, -1); /* the SMC says no: RESULT != 0 */
    CHECK_EQ(smc_restart_write(&e, &w, SMC_RESTART_KEY_MBSE, SMC_RESTART_VAL_PHRA), SMC_ENG_EIO);
    rig(&f, &e, &w); /* no script: no reply, the engine's timeout ends the wait */
    CHECK_EQ(smc_restart_write(&e, &w, SMC_RESTART_KEY_MBSE, SMC_RESTART_VAL_PHRA), SMC_ENG_ETIMEDOUT);
    CHECK_EQ(f.nlog, 1); /* it was sent */
    rig(&f, &e, &w);
    e.dead = true;
    CHECK_EQ(smc_restart_write(&e, &w, SMC_RESTART_KEY_MBSE, SMC_RESTART_VAL_PHRA), SMC_ENG_EIO);
    CHECK_EQ(f.nlog, 0); /* never sent */
}

/* ---- the sequence ---- */

enum { E_PMU = 1, E_TAKE, E_REST, E_PHRA, E_GIVE, E_WDT };

static struct {
    int ev[64];
    int n;
    u64 now_us;
    int pmu_rc, pmu_before, pmu_after;
    bool take_ok;
    int rest_rc, phra_rc;
    u64 write_cost_us; /* what a smc_write takes of the model clock */
    u64 die_at_us;     /* the SMC resets the SoC at this time (0: never): the next pause does not return */
    u32 phra_val_seen, rest_val_seen, key_seen[2];
    char lines[16][160];
    int nlines;
    int wdt_calls, pauses;
    u64 wdt_at_us, phra_at_us;
    jmp_buf dead;
} M;

static void ev(int e)
{
    if (M.n < 64)
        M.ev[M.n++] = e;
}

static int m_pmu(void *c, int *before, int *after)
{
    (void)c;
    ev(E_PMU);
    *before = M.pmu_before;
    *after = M.pmu_after;
    return M.pmu_rc;
}

static bool m_take(void *c)
{
    (void)c;
    ev(E_TAKE);
    return M.take_ok;
}

static int m_write(void *c, u32 key, u32 val)
{
    int rc;

    (void)c;
    if (val == SMC_RESTART_VAL_REST) {
        ev(E_REST);
        M.rest_val_seen = val;
        M.key_seen[0] = key;
        rc = M.rest_rc;
    } else {
        ev(E_PHRA);
        M.phra_val_seen = val;
        M.key_seen[1] = key;
        M.phra_at_us = M.now_us;
        rc = M.phra_rc;
    }
    M.now_us += M.write_cost_us;
    return rc;
}

static void m_give(void *c)
{
    (void)c;
    ev(E_GIVE);
}

static u64 m_now(void *c)
{
    (void)c;
    return M.now_us;
}

static void m_pause(void *c)
{
    (void)c;
    M.pauses++; /* not an event of the order: a second of them is a thousand */
    M.now_us += 1000;
    if (M.die_at_us && M.now_us >= M.die_at_us)
        longjmp(M.dead, 1); /* the SoC went down: nothing after this runs */
}

static void m_say(void *c, const char *line)
{
    (void)c;
    if (M.nlines < 16)
        snprintf(M.lines[M.nlines++], sizeof M.lines[0], "%s", line);
}

static void m_wdt(void *c)
{
    (void)c;
    ev(E_WDT);
    M.wdt_calls++;
    M.wdt_at_us = M.now_us;
}

static const struct smc_restart_ops OPS = {.pmu_clear = m_pmu, .smc_take = m_take, .smc_write = m_write, .smc_give = m_give, .now_us = m_now, .pause = m_pause,
                                           .say = m_say, .wdt = m_wdt};

static void reset_model(void)
{
    memset(&M, 0, sizeof M);
    M.now_us = 5000000;
    M.pmu_before = 0x30;
    M.pmu_after = 0;
    M.take_ok = true;
    M.write_cost_us = 2000;
}

static bool said(const char *needle)
{
    for (int i = 0; i < M.nlines; i++)
        if (strstr(M.lines[i], needle))
            return true;
    return false;
}

/* the events, as a string of codes: P pmu, T take, R rest, H phra, G give, W wdt */
static const char *order(void)
{
    static char s[64];
    int k = 0;

    for (int i = 0; i < M.n && k < 62; i++) {
        static const char c[] = " PTRHGW";

        s[k++] = c[M.ev[i]];
    }
    s[k] = 0;
    return s;
}

static enum smc_restart_how run(bool enabled)
{
    struct smc_restart_cfg cfg = {.enabled = enabled};
    struct smc_restart_ops ops = OPS;

    return smc_restart_run(&cfg, &ops);
}

TEST(restart_order_is_pmu_then_rest_then_phra_and_a_dying_soc_never_sees_the_watchdog)
{
    reset_model();
    M.die_at_us = M.now_us + 300000; /* the SMC acts 300 ms after the phra write */
    if (setjmp(M.dead) == 0)
        run(true);
    CHECK_STR(order(), "PTRH");
    CHECK_EQ(M.wdt_calls, 0);
    CHECK_EQ(M.rest_val_seen, SMC_RESTART_VAL_REST);
    CHECK_EQ(M.phra_val_seen, SMC_RESTART_VAL_PHRA);
    CHECK_EQ(M.key_seen[0], SMC_RESTART_KEY_MBSE);
    CHECK_EQ(M.key_seen[1], SMC_RESTART_KEY_MBSE);
    CHECK(said("restart: pmu boot_stage 0x30->0x00 rc=0"));
    CHECK(said("restart: smc MBSE=rest rc=0"));
    CHECK(said("restart: smc MBSE=phra rc=0"));
}

TEST(restart_watchdog_follows_one_second_after_the_phra_write_when_the_soc_lives_on)
{
    enum smc_restart_how how;

    reset_model();
    how = run(true);
    CHECK_EQ(how, SMC_RESTART_ALIVE);
    CHECK_STR(order(), "PTRHGW"); /* the engine is given back before the watchdog */
    CHECK_EQ(M.wdt_calls, 1);
    CHECK(M.wdt_at_us - M.phra_at_us >= SMC_RESTART_ALIVE_US); /* not before the second is out */
    CHECK(M.wdt_at_us - M.phra_at_us < SMC_RESTART_ALIVE_US + 3000); /* and not much after it (one pause slice) */
    CHECK(said("SoC still up 1000 ms after phra"));
}

TEST(restart_a_phra_without_reply_has_the_one_second_measured_from_the_send)
{
    reset_model();
    M.phra_rc = SMC_ENG_ETIMEDOUT; /* sent, the SMC never answered (the SoC is going down) */
    M.write_cost_us = 250000;      /* the engine's own timeout elapsed inside the write */
    CHECK_EQ(run(true), SMC_RESTART_ALIVE);
    CHECK_STR(order(), "PTRHGW");
    CHECK(M.wdt_at_us - M.phra_at_us >= SMC_RESTART_ALIVE_US);
    CHECK(M.wdt_at_us - M.phra_at_us < SMC_RESTART_ALIVE_US + 3000); /* the 250 ms spent in the write count, nothing is added to them */
    CHECK(said("rc=-110 (sent, no reply)"));
}

TEST(restart_a_refused_rest_does_not_stop_the_phra)
{
    reset_model();
    M.rest_rc = SMC_ENG_EIO;
    M.die_at_us = M.now_us + 100000;
    if (setjmp(M.dead) == 0)
        run(true);
    CHECK_STR(order(), "PTRH");
    CHECK_EQ(M.wdt_calls, 0);
    CHECK(said("MBSE=rest rc=-5 (not done)"));
}

TEST(restart_a_refused_or_unsent_phra_goes_to_the_watchdog_at_once)
{
    u64 t0;

    reset_model();
    t0 = M.now_us;
    M.phra_rc = SMC_ENG_EIO; /* RESULT != 0, or a dead engine */
    CHECK_EQ(run(true), SMC_RESTART_REFUSED);
    CHECK_STR(order(), "PTRHGW");
    CHECK(M.wdt_at_us - t0 < 100000); /* no wait for a second that cannot end the way it was asked for */
    CHECK(said("phra not taken"));
    reset_model();
    M.phra_rc = SMC_ENG_EBUSY; /* never sent */
    CHECK_EQ(run(true), SMC_RESTART_REFUSED);
    CHECK_STR(order(), "PTRHGW");
    reset_model();
    M.phra_rc = SMC_ENG_EPERM;
    CHECK_EQ(run(true), SMC_RESTART_REFUSED);
    CHECK_EQ(M.wdt_calls, 1);
}

TEST(restart_without_an_engine_the_pmu_byte_is_written_and_the_watchdog_runs)
{
    reset_model();
    M.take_ok = false;
    CHECK_EQ(run(true), SMC_RESTART_NO_SMC);
    CHECK_STR(order(), "PTW"); /* no SMC write of any kind, no give (nothing was taken) */
    CHECK(said("smc engine not available"));
}

TEST(restart_a_failed_pmu_write_does_not_stop_the_smc_restart)
{
    reset_model();
    M.pmu_rc = -1;
    M.pmu_before = -1;
    M.pmu_after = -1;
    M.die_at_us = M.now_us + 100000;
    if (setjmp(M.dead) == 0)
        run(true);
    CHECK_STR(order(), "PTRH");
    CHECK(said("restart: pmu boot_stage before=-1 after=-1 (-1: not read) rc=-1"));
}

TEST(restart_a_pmu_byte_that_does_not_read_back_zero_is_said_as_it_is)
{
    reset_model();
    M.pmu_rc = -1;
    M.pmu_before = 0x30;
    M.pmu_after = 0x30; /* acknowledged, not changed */
    run(true);
    CHECK(said("restart: pmu boot_stage 0x30->0x30 rc=-1"));
}

TEST(restart_off_switch_is_the_watchdog_alone_with_no_write_of_any_kind)
{
    reset_model();
    CHECK_EQ(run(false), SMC_RESTART_OFF);
    CHECK_STR(order(), "W"); /* no PMU write, no take, no SMC key */
    CHECK(said("SMC restart is off"));
}

TEST(restart_writes_exactly_two_keys_both_to_mbse_and_nothing_else)
{
    reset_model();
    M.die_at_us = M.now_us + 50000;
    if (setjmp(M.dead) == 0)
        run(true);
    int writes = 0;

    for (int i = 0; i < M.n; i++)
        writes += M.ev[i] == E_REST || M.ev[i] == E_PHRA;
    CHECK_EQ(writes, 2);
    CHECK_EQ(M.key_seen[0], M.key_seen[1]);
    CHECK_EQ(M.key_seen[0], smc_fourcc("MBSE"));
}
