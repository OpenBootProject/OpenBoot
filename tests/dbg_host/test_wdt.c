// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* wdt_recipe.h against a register file that logs every write. */
#include <string.h>
#include "dbg_test.h"
#include "wdt_recipe.h"

static u32 reg[0x4000 / 4];
static u64 rec_a[8];
static u32 rec_v[8];
static int rec_n;

static void rec_reset(void)
{
    memset(reg, 0, sizeof reg);
    rec_n = 0;
}

static void rec_mem(u64 a, u32 v)
{
    reg[a / 4] = v;
}

static u32 rec_rd(u64 a)
{
    return reg[a / 4];
}

static void rec_wr(u64 a, u32 v)
{
    rec_a[rec_n] = a;
    rec_v[rec_n++] = v;
    reg[a / 4] = v;
}

TEST(wdt_disarm_sequence) {
    struct wdt_banks b = {0x1000, 0x2000, 0x3000};

    rec_reset();
    rec_mem(0x3000, 0x12345611);
    wdt_v3_disarm_ap(&b, rec_rd, rec_wr);
    CHECK_EQ(rec_n, 2);
    CHECK_EQ(rec_a[0], 0x3000);
    CHECK_EQ(rec_v[0], 0x12345600);
    CHECK_EQ(rec_a[1], 0x102c);
    CHECK_EQ(rec_v[1], 0);
    rec_reset();
    wdt_v3_disarm_ctrl(&b, rec_wr);
    CHECK_EQ(rec_n, 1);
    CHECK_EQ(rec_a[0], 0x100c);
    CHECK_EQ(rec_v[0], 0);
}

TEST(wdt_reboot_sequence) {
    struct wdt_banks b = {0x1000, 0x2000, 0x3000};

    rec_reset();
    wdt_reboot_seq(&b, rec_wr);
    CHECK_EQ(rec_n, 3);
    CHECK_EQ(rec_a[0], 0x1014);
    CHECK_EQ(rec_v[0], 0x100000);
    CHECK_EQ(rec_a[1], 0x1010);
    CHECK_EQ(rec_v[1], 0);
    CHECK_EQ(rec_a[2], 0x101c);
    CHECK_EQ(rec_v[2], 4);
}

TEST(wdt_armed_detection) {
    struct wdt_banks b = {0x1000, 0x2000, 0x3000};

    rec_reset();
    CHECK(!wdt_v3_armed(&b, rec_rd));
    rec_mem(0x100c, 1);
    CHECK(wdt_v3_armed(&b, rec_rd));
    rec_mem(0x100c, 2); /* only the ack bit */
    CHECK(!wdt_v3_armed(&b, rec_rd));
    rec_mem(0x100c, 0);
    rec_mem(0x102c, 1);
    CHECK(wdt_v3_armed(&b, rec_rd));
    rec_mem(0x102c, 0);
    rec_mem(0x3000, 0x10);
    CHECK(wdt_v3_armed(&b, rec_rd));
    rec_mem(0x3000, 0x12345600); /* only the kept upper bits */
    CHECK(!wdt_v3_armed(&b, rec_rd));
}

TEST(wdt_recheck_leaves_a_disarmed_watchdog_alone) {
    struct wdt_banks b = {0x1000, 0x2000, 0x3000};

    rec_reset();
    CHECK(!wdt_v3_recheck(&b, rec_rd, rec_wr));
    CHECK_EQ(rec_n, 0);
}

TEST(wdt_recheck_disarms_a_watchdog_that_reads_armed) {
    struct wdt_banks b = {0x1000, 0x2000, 0x3000};

    rec_reset();
    rec_mem(0x100c, 1); /* CTRL enable */
    rec_mem(0x102c, 1); /* AON_EN */
    rec_mem(0x3000, 0x12345611);
    CHECK(wdt_v3_recheck(&b, rec_rd, rec_wr));
    CHECK(!wdt_v3_armed(&b, rec_rd));
    CHECK_EQ(rec_a[rec_n - 1], 0x101c); /* GO := 0 last, the same as the debug core */
    CHECK_EQ(rec_v[rec_n - 1], 0);
    CHECK(!wdt_v3_recheck(&b, rec_rd, rec_wr)); /* once armed state is gone it does nothing more */
}

TEST(wdt_recheck_without_banks_does_nothing) {
    struct wdt_banks b = {0, 0, 0};

    rec_reset();
    CHECK(!wdt_v3_recheck(&b, rec_rd, rec_wr));
    CHECK_EQ(rec_n, 0);
}
