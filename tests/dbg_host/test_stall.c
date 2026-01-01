// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The debug core's watchdog items 6 and 7 (DC-17 WDT check, main-core stall detector). */
#include "dbg_test.h"
#include "fake_mem.h"
#include "dbg/dbg_core.h"
#include "dbg/dbg_util.h"

#define MS 1000 /* fake_now ticks per millisecond */

/* The trace lines written since *cur. */
static const char *trace_since(u64 *cur)
{
    static char buf[1024];
    u32 n = dbg_ring_read(dbg_trace_ring(), cur, buf, sizeof buf - 1);

    buf[n] = 0;
    return buf;
}

TEST(stall_detected_after_2s) {
    struct dbg_stall s = {0};
    u64 cur = dbg_trace_ring()->write_off;

    CHECK(!dbg_stall_check(&s, 0, 7, DBG_STAGE_MAINLOOP, false, 2000 * MS));
    CHECK(!dbg_stall_check(&s, 1999 * MS, 7, DBG_STAGE_MAINLOOP, false, 2000 * MS));
    CHECK_STR(trace_since(&cur), "");
    CHECK(dbg_stall_check(&s, 2000 * MS, 7, DBG_STAGE_MAINLOOP, false, 2000 * MS));
    CHECK_STR(trace_since(&cur), "main core stalled (stage MAINLOOP, hb age 2000 ms)\n");
    CHECK(dbg_stall_check(&s, 5000 * MS, 7, DBG_STAGE_MAINLOOP, false, 2000 * MS));
    CHECK_STR(trace_since(&cur), "");
    CHECK(!dbg_stall_check(&s, 5001 * MS, 8, DBG_STAGE_MAINLOOP, false, 2000 * MS));
    CHECK_STR(trace_since(&cur), "main core resumed\n");
}

TEST(stall_ignored_outside_mainloop) {
    struct dbg_stall s = {0};
    u64 cur = dbg_trace_ring()->write_off;

    CHECK(!dbg_stall_check(&s, 0, 7, DBG_STAGE_BOOT, false, 2000 * MS));
    CHECK(!dbg_stall_check(&s, 10000 * MS, 7, DBG_STAGE_BOOT, false, 2000 * MS));
    CHECK(!dbg_stall_check(&s, 20000 * MS, 7, DBG_STAGE_LAUNCHING, false, 2000 * MS));
    CHECK(!dbg_stall_check(&s, 30000 * MS, 7, DBG_STAGE_IN_UEFI, false, 2000 * MS)); /* no EL2 layer ticking */
    CHECK_STR(trace_since(&cur), "");
}

/* With the EL2 layer resident its tick keeps main_hb moving under the guest, so IN_UEFI is watched. */
TEST(stall_watched_in_uefi_when_el2_is_resident) {
    struct dbg_stall s = {0};
    u64 cur = dbg_trace_ring()->write_off;

    CHECK(!dbg_stall_check(&s, 0, 7, DBG_STAGE_IN_UEFI, true, 2000 * MS));
    CHECK(dbg_stall_check(&s, 2000 * MS, 7, DBG_STAGE_IN_UEFI, true, 2000 * MS));
    CHECK_STR(trace_since(&cur), "main core stalled (stage IN_UEFI, hb age 2000 ms)\n");
}

static u32 b0[0x40 / 4], b3[1];

/* Banks 0 and 3 mapped, AON armed and the AP config byte set; the runtime started at t = 0. */
static void wdt_start(u32 version)
{
    volatile struct dbg_cfg *c = &dbg_mbox()->cfg;

    fake_mem_map(0x1000, b0, sizeof b0);
    fake_mem_map(0x3000, b3, sizeof b3);
    c->wdt_bank0 = 0x1000;
    c->wdt_bank2 = 0x2000;
    c->wdt_bank3 = 0x3000;
    c->wdt_version = version;
    b0[0x0c / 4] = 1;
    b0[0x1c / 4] = 4;
    b0[0x2c / 4] = 1;
    b3[0] = 0x12345611;
    dbg_runtime_init(0);
}

TEST(dbg_wdt_check_redisarms_once_per_period) {
    wdt_start(3);
    u64 cur = dbg_trace_ring()->write_off;

    dbg_poll_once(0);
    CHECK_EQ(b0[0x0c / 4], 0);
    CHECK_EQ(b0[0x1c / 4], 0);
    CHECK_EQ(b0[0x2c / 4], 0);
    CHECK_EQ(b3[0], 0x12345600);
    CHECK_STR(trace_since(&cur), "wdt armed, re-disarmed (#1)\n");
    b0[0x2c / 4] = 1;
    dbg_poll_once(999 * MS);
    CHECK_EQ(b0[0x2c / 4], 1);
    dbg_poll_once(1000 * MS);
    CHECK_EQ(b0[0x2c / 4], 0);
    CHECK_STR(trace_since(&cur), "wdt armed, re-disarmed (#2)\n");
}

TEST(dbg_wdt_check_skips_other_versions) {
    wdt_start(2);
    u64 cur = dbg_trace_ring()->write_off;

    dbg_poll_once(0);
    CHECK_EQ(b0[0x2c / 4], 1);
    CHECK_EQ(b3[0], 0x12345611);
    CHECK_STR(trace_since(&cur), "");
}
