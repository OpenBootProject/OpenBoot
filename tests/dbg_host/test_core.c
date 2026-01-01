// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host build of dbg_core.c's portable part: dbg_poll_once, dbg_crash_record. */
#include <string.h>
#include "dbg_test.h"
#include "fake_mem.h"
#include "dbg/dbg_core.h"
#include "dbg/dbg_guard.h"

TEST(poll_once_bumps_heartbeat) {
    u64 h = dbg_mbox()->dbg_hb;
    dbg_poll_once(0);
    CHECK_EQ(dbg_mbox()->dbg_hb, h + 1);
}

TEST(crash_backoff_doubles_capped) {
    struct dbg_crash_rec f = {0};
    CHECK_EQ(dbg_crash_record(&f, 0), 100);
    CHECK_EQ(dbg_crash_record(&f, 0), 200);
    for (int i = 0; i < 10; i++)
        dbg_crash_record(&f, 0);
    CHECK_EQ(dbg_crash_record(&f, 0), 10000);
}

TEST(blink_follows_republished_fb) {
    static u32 fb_a[16 * 16], fb_b[32 * 16];
    volatile struct dbg_cfg *c = &dbg_mbox()->cfg;

    fake_mem_map(0x100000, fb_a, sizeof fb_a);
    fake_mem_map(0x200000, fb_b, sizeof fb_b);
    memset(fb_b, 0x11, sizeof fb_b);
    c->fb_base = 0x100000;
    c->fb_stride = 16 * 4;
    c->fb_width = 16;
    dbg_runtime_init(0);
    dbg_poll_once(0);
    CHECK_EQ(fb_a[0], 0xffffffff);
    CHECK_EQ(fb_a[16 * 16 - 1], 0xffffffff);
    /* dbg_republish_fb's order: base 0, the new geometry, the new base */
    c->fb_base = 0;
    c->fb_stride = 32 * 4;
    c->fb_width = 32;
    c->fb_base = 0x200000;
    dbg_poll_once(500 * 1000);
    CHECK_EQ(fb_b[16], 0);           /* row 0, first column of the block */
    CHECK_EQ(fb_b[15 * 32 + 31], 0); /* row 15, last column */
    CHECK_EQ(fb_b[15], 0x11111111);  /* left of the block */
    CHECK_EQ(fb_a[0], 0xffffffff);   /* the old FB is no longer written */
}

TEST(guard_fault_returns_efault) {
    static u64 word = 0x1122334455667788ULL;
    u64 v = 0;
    fake_mem_map(0x8, &word, sizeof word);
    CHECK_EQ(dbg_mem_read(0x8, &v, 8), DBG_OK);
    CHECK_EQ(v, word);
    fake_mem_fault(0x8, 8);
    CHECK_EQ(dbg_mem_read(0x8, &v, 8), DBG_EFAULT);
}
