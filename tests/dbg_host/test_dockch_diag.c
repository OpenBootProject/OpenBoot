// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dockch_diag_core.c: the `dockch:` line and the RX count the debug core takes bytes by. */
#include <string.h>
#include "dbg_test.h"
#include "dockch_diag_core.h"
#include "log_verbose.h"

TEST(dockch_diag_avail_prefers_the_402c_count_and_falls_back_to_the_4018_status) {
    struct dockch_diag d = {.reg402c = 0x30005, .reg4018 = 0x1f};
    CHECK_EQ(dockch_diag_avail(&d), 5);
    d.reg402c = 0x30000;
    CHECK_EQ(dockch_diag_avail(&d), 0x1f);
    d.reg4018 = 0xff80; /* the bits above 0x7f are not a count */
    CHECK_EQ(dockch_diag_avail(&d), 0);
}

TEST(dockch_diag_line_names_both_registers_the_counters_and_the_last_bytes) {
    char l[200];
    struct dockch_diag d = {.reg4018 = 0x3, .reg402c = 0, .tx_free = 0xf7ff, .passes = 7, .rx = 14, .tx = 52, .busy = 1, .lost = 0, .lock = 0, .last = 0x2423716f6d657473ULL};

    dockch_diag_format(l, sizeof l, &d);
    CHECK_STR(l, "dockch: rx avail=3 (0x4018=0x3 0x402c=0x0) bytes=14 tx=52 free=0x7ff passes=7 busy=1 lost=0 lock=0 last=2423716f6d657473");
}

TEST(dockch_diag_pkt_line_shows_the_command_a_qrcmd_carries_and_the_checksum_verdict) {
    char l[200];

    dockch_diag_format_pkt(l, sizeof l, 14, true, "qRcmd,696e666f");
    CHECK_STR(l, "dockch: rsp got 14 bytes, checksum ok, cmd=info");
    dockch_diag_format_pkt(l, sizeof l, 14, false, "qRcmd,6d73");
    CHECK_STR(l, "dockch: rsp got 14 bytes, checksum bad, cmd=ms");
    dockch_diag_format_pkt(l, sizeof l, 31, true, "qRcmd,696e66"); /* cut at 31 bytes or in the middle of a byte: what is whole is shown */
    CHECK_STR(l, "dockch: rsp got 31 bytes, checksum ok, cmd=inf");
    dockch_diag_format_pkt(l, sizeof l, 10, true, "qSupported");
    CHECK_STR(l, "dockch: rsp got 10 bytes, checksum ok, cmd=qSupported");
    dockch_diag_format_pkt(l, sizeof l, 3, true, "q\x01z");
    CHECK_STR(l, "dockch: rsp got 3 bytes, checksum ok, cmd=q.z");
}

TEST(dockch_diag_trace_line_lists_raw_words_and_counts_oldest_first_from_a_ring) {
    char l[300];
    u32 raw[4] = {0x2400, 0x7100, 0x6f00, 0x6d00};
    u16 cnt[4] = {3, 2, 1, 4};

    dockch_diag_format_trace(l, sizeof l, raw, cnt, 4, 2, 6); /* entries 2..5 of a ring of four: raw[2] raw[3] raw[0] raw[1] */
    CHECK_STR(l, "dockch: rxtrace #2..#5: 6f00/1 6d00/4 2400/3 7100/2");
}

static u32 g_free;
static u64 g_now;
static u32 g_free_after; /* the FIFO gets a slot once g_now reaches this (0: never) */

static u32 fake_free(void)
{
    return g_free || (g_free_after && g_now >= g_free_after);
}

static u64 fake_ticks(void)
{
    return g_now += 100; /* every look at the timer is 100 ticks */
}

TEST(dockch_tx_admit_writes_at_once_when_a_slot_is_free_and_counts_nothing) {
    struct dockch_tx t = {0};

    g_free = 1;
    g_now = 0;
    g_free_after = 0;
    CHECK(dockch_tx_admit(&t, fake_free, fake_ticks, 1000));
    CHECK_EQ(t.drops, 0);
    CHECK_EQ(g_now, 0); /* no timer read on the fast path */
}

TEST(dockch_tx_admit_waits_for_a_slot_inside_the_budget) {
    struct dockch_tx t = {0};

    g_free = 0;
    g_now = 0;
    g_free_after = 500;
    CHECK(dockch_tx_admit(&t, fake_free, fake_ticks, 1000));
    CHECK_EQ(t.drops, 0);
    CHECK(!t.stuck);
}

TEST(dockch_tx_admit_drops_after_the_budget_with_a_reader_that_is_gone_and_does_not_wait_again) {
    struct dockch_tx t = {0};

    g_free = 0;
    g_now = 0;
    g_free_after = 0;
    CHECK(!dockch_tx_admit(&t, fake_free, fake_ticks, 1000));
    CHECK_EQ(t.drops, 1);
    CHECK(t.stuck);
    CHECK(g_now >= 1000 && g_now < 1400); /* it did wait, by the timer, and gave up at the deadline */
    u64 after_first = g_now;

    for (int i = 0; i < 99; i++)
        CHECK(!dockch_tx_admit(&t, fake_free, fake_ticks, 1000));
    CHECK_EQ(t.drops, 100);
    CHECK_EQ(g_now, after_first); /* stuck: one look at the free count, no timer, no wait */
}

TEST(dockch_tx_admit_resumes_when_the_reader_returns_and_keeps_the_count) {
    struct dockch_tx t = {0};

    g_free = 0;
    g_now = 0;
    g_free_after = 0;
    CHECK(!dockch_tx_admit(&t, fake_free, fake_ticks, 1000));
    CHECK(!dockch_tx_admit(&t, fake_free, fake_ticks, 1000));
    g_free = 1; /* the host reads again */
    CHECK(dockch_tx_admit(&t, fake_free, fake_ticks, 1000));
    CHECK(!t.stuck);
    CHECK_EQ(t.drops, 2);
    g_free = 0;
    g_now = 0;
    CHECK(!dockch_tx_admit(&t, fake_free, fake_ticks, 1000)); /* a new stall waits its budget again */
    CHECK(g_now >= 1000);
    CHECK_EQ(t.drops, 3);
}

TEST(dockch_diag_due_idle_is_quiet) {
    struct dockch_diag prev = {.passes = 7, .rx = 14, .tx = 52}, cur = prev;

    cur.passes = 9; /* only the debug core's pass counter moved */
    CHECK(!dockch_diag_due(&prev, &cur, false));
}

TEST(dockch_diag_due_rx_and_tx_progress_with_an_empty_fifo_is_quiet) {
    struct dockch_diag prev = {.rx = 14, .tx = 52, .busy = 1, .lost = 2}, cur = prev;

    cur.rx += 20;
    cur.tx += 300;
    CHECK(!dockch_diag_due(&prev, &cur, false));
}

TEST(dockch_diag_due_lost_changed) {
    struct dockch_diag prev = {.rx = 14}, cur = prev;

    cur.lost = 1;
    CHECK(dockch_diag_due(&prev, &cur, false));
}

TEST(dockch_diag_due_busy_changed) {
    struct dockch_diag prev = {.rx = 14}, cur = prev;

    cur.busy = 3;
    CHECK(dockch_diag_due(&prev, &cur, false));
}

TEST(dockch_diag_due_rx_stuck_bytes_waiting_and_none_taken) {
    struct dockch_diag prev = {.reg402c = 5, .rx = 14}, cur = prev;

    CHECK(dockch_diag_due(&prev, &cur, false)); /* avail 5 in both, rx unchanged */
    cur.rx = 19;
    CHECK(!dockch_diag_due(&prev, &cur, false)); /* the debug core took bytes: not stuck */
    prev.reg402c = 0;
    cur.rx = prev.rx;
    CHECK(!dockch_diag_due(&prev, &cur, false)); /* nothing waited before: the bytes just arrived */
}

TEST(dockch_diag_due_verbose_is_always) {
    struct dockch_diag prev = {.rx = 14}, cur = prev;

    CHECK(dockch_diag_due(&prev, &cur, true));
}

TEST(log_verbose_dockch_is_its_own_bit_inside_all_and_the_others_are_unchanged) {
    CHECK_EQ(lv_bits("dockch"), LV_DOCKCH);
    CHECK_EQ(LV_DOCKCH, 4);
    CHECK(LV_ALL & LV_DOCKCH);
    CHECK_EQ(lv_bits("mtp"), LV_MTP);
    CHECK_EQ(lv_bits("usb"), LV_USB);
    CHECK_EQ(lv_bits("all"), LV_ALL);
    CHECK_EQ(lv_bits("dock"), 0);
}
