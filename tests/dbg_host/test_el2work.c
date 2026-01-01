// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The one EL2 work entry of the tick (el2_work.c): the order of its parts, the live marker of the G-TS host word, and the 1 Hz WDT re-disarm
 * gate and recheck (wdt_recipe.h wdt_tick_run, the pure part of wdt_tick_check). Built as a tick-host image is: -DCPUPERF_GUARD -DINPUT_SVC_TICK.
 * Recording fakes stand in for the three parts. No hardware. */
#include <string.h>
#include "dbg_test.h"
#include "dbg/dbg_mbox.h"
#include "el2_work.h"
#include "wdt_recipe.h"

void el2_work_reset(void);

static char g_log[16];
static u32 g_n, g_marker, g_wdt_ms;
static bool g_marker_probe;

static void note(char c)
{
    if (g_n < sizeof g_log - 1)
        g_log[g_n++] = c;
}

void cpuperf_tick_hook(void)
{
    note('C');
    if (g_marker_probe)
        g_marker = el2_work_gts_host(true); /* what cpuperf_gts_hw_round publishes when a round completes in the sweep this hook calls */
}

void el2_input_svc_tick(void)
{
    note('I');
}

void wdt_tick_check(u64 now_ms)
{
    note('W');
    g_wdt_ms = (u32)now_ms;
}

static void reset(void)
{
    memset(g_log, 0, sizeof g_log);
    g_n = g_marker = g_wdt_ms = 0;
    g_marker_probe = false;
    el2_work_reset();
}

TEST(work_order_is_cpuperf_input_wdt) {
    reset();
    el2_work_tick(5000000);
    CHECK_STR(g_log, "CIW");
    el2_work_tick(5010000);
    CHECK_STR(g_log, "CIWCIW");
}

TEST(work_passes_milliseconds_to_the_wdt) {
    reset();
    el2_work_tick(2500999);
    CHECK_EQ(g_wdt_ms, 2500);
}

TEST(gts_host_marker_tick) {
    reset();
    CHECK_EQ(el2_work_gts_host(true), DBG_GTS_HOST_MAIN); /* before any tick: the boot core's UI loop (hold, menu, probe) */
    CHECK_EQ(el2_work_gts_host(false), DBG_GTS_HOST_SVC);
    g_marker_probe = true;
    el2_work_tick(1000);
    CHECK_EQ(g_marker, DBG_GTS_HOST_TICK); /* a round published from inside el2_work_tick, even on the boot vCPU */
    CHECK_EQ(el2_work_gts_host(false), DBG_GTS_HOST_TICK);
}

/* ---- the WDT gate and recheck ---- */
static u32 g_ctrl_reads, g_writes, g_ctrl;

static u32 rd(u64 addr)
{
    if (addr == 0x1000 + WDT_B0_CTRL) {
        g_ctrl_reads++;
        return g_ctrl;
    }
    return 0;
}

static void wr(u64 addr, u32 val)
{
    (void)addr;
    (void)val;
    g_writes++;
}

static const struct wdt_banks BANKS = {0x1000, 0x2000, 0x3000};

TEST(wdt_check_gated_1000ms) {
    struct wdt_tick t = {0};
    static const u32 at[] = {0, 500, 1000, 1999, 2000};

    g_ctrl_reads = g_writes = 0;
    g_ctrl = 0;
    for (u32 i = 0; i < sizeof at / sizeof at[0]; i++) {
        u32 before = g_ctrl_reads;

        (void)wdt_tick_run(&t, &BANKS, at[i], rd, wr);
        /* a look reads CTRL once (wdt_v3_armed short-circuits on a set bit, else reads on) */
        CHECK_EQ(g_ctrl_reads - before, at[i] == 0 || at[i] == 1000 || at[i] == 2000 ? 1 : 0);
    }
    CHECK_EQ(g_writes, 0); /* disarmed: nothing written */
}

TEST(wdt_check_redisarms_a_still_armed_wdt_once_per_period) {
    struct wdt_tick t = {0};

    g_ctrl_reads = g_writes = 0;
    g_ctrl = 1; /* armed */
    CHECK(wdt_tick_run(&t, &BANKS, 10, rd, wr));
    CHECK_EQ(g_writes, 4); /* disarm_ap (1), AON_EN (1), CTRL (1), GO (1) */
    CHECK(!wdt_tick_run(&t, &BANKS, 10, rd, wr)); /* a second vCPU in the same instant: the period is claimed */
    CHECK(!wdt_tick_run(&t, &BANKS, 1009, rd, wr));
    CHECK_EQ(g_writes, 4);
    CHECK(wdt_tick_run(&t, &BANKS, 1010, rd, wr));
    CHECK_EQ(g_writes, 8);
}

TEST(wdt_check_without_banks_touches_nothing) {
    struct wdt_tick t = {0};
    static const struct wdt_banks none = {0, 0, 0};

    g_ctrl_reads = g_writes = 0;
    CHECK(!wdt_tick_run(&t, &none, 0, rd, wr));
    CHECK_EQ(g_ctrl_reads + g_writes, 0);
}
