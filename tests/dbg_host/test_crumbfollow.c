// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The crumb follower's pure walk (el2_crumb_core.c): sequence order, no repeats, gaps after a ring drop, a restarted ring, hostile records. */
#include <string.h>
#include "dbg_test.h"
#include "el2_crumb_core.h"

static u8 page[CRUMB_PAGE_SIZE];

static void put64(u8 *p, u64 v)
{
    memcpy(p, &v, 8);
}

static void init_page(u64 next_seq, u32 count)
{
    memset(page, 0, sizeof page);
    put64(page, CRUMB_MAGIC);
    put64(page + 8, next_seq);
    memcpy(page + 0x10, &count, 4);
}

static void rec(u32 i, u32 seq, const char *text)
{
    u8 *r = page + CRUMB_DATA + (u64)i * CRUMB_REC;
    u16 len = (u16)strlen(text);

    memcpy(r, &seq, 4);
    memcpy(r + 4, &len, 2);
    memcpy(r + 8, text, len + 1u);
}

TEST(crumb_in_order_no_repeat) {
    struct crumb_follow f = {0};
    char line[256];

    init_page(3, 3);
    rec(0, 0, "ck 1 DriverEntry");
    rec(1, 1, "ck 2 AddDevice");
    rec(2, 2, "ck 3 StartDevice");
    CHECK(crumb_follow_next(&f, page, line, sizeof line) > 0);
    CHECK_STR(line, "crumb seq=0 ck 1 DriverEntry\n");
    CHECK(crumb_follow_next(&f, page, line, sizeof line) > 0);
    CHECK_STR(line, "crumb seq=1 ck 2 AddDevice\n");
    CHECK(crumb_follow_next(&f, page, line, sizeof line) > 0);
    CHECK_STR(line, "crumb seq=2 ck 3 StartDevice\n");
    CHECK_EQ(crumb_follow_next(&f, page, line, sizeof line), 0);
    CHECK_EQ(f.printed, 3);
    CHECK_EQ(f.gaps, 0);
    init_page(4, 4);
    rec(0, 0, "ck 1 DriverEntry");
    rec(1, 1, "ck 2 AddDevice");
    rec(2, 2, "ck 3 StartDevice");
    rec(3, 3, "ck 4 QAI 15");
    CHECK(crumb_follow_next(&f, page, line, sizeof line) > 0);
    CHECK_STR(line, "crumb seq=3 ck 4 QAI 15\n");
}

TEST(crumb_ring_drop_counts_gap) {
    struct crumb_follow f = {0};
    char line[256];

    init_page(10, 2);
    rec(0, 0, "a");
    rec(1, 1, "b");
    CHECK(crumb_follow_next(&f, page, line, sizeof line) > 0);
    CHECK(crumb_follow_next(&f, page, line, sizeof line) > 0);
    init_page(60, 2); /* the driver dropped records 2..49 before they were seen */
    rec(0, 0, "a");
    rec(1, 50, "z");
    CHECK(crumb_follow_next(&f, page, line, sizeof line) > 0);
    CHECK_STR(line, "crumb seq=50 z\n");
    CHECK_EQ(f.gaps, 48);
}

TEST(crumb_restart_begins_again) {
    struct crumb_follow f = {0};
    char line[256];

    init_page(6, 1);
    rec(0, 5, "old");
    CHECK(crumb_follow_next(&f, page, line, sizeof line) > 0);
    init_page(2, 1); /* DriverEntry of a new load: next_seq went back */
    rec(0, 1, "new");
    CHECK(crumb_follow_next(&f, page, line, sizeof line) > 0);
    CHECK_STR(line, "crumb seq=1 new\n");
    CHECK_EQ(f.restarts, 1);
}

TEST(crumb_hostile_page) {
    struct crumb_follow f = {0};
    char line[64];

    memset(page, 0, sizeof page);
    CHECK_EQ(crumb_follow_next(&f, page, line, sizeof line), 0); /* no magic */
    init_page(1, 500);
    CHECK_EQ(crumb_follow_next(&f, page, line, sizeof line), 0); /* count over the page */
    init_page(2, 1);
    rec(0, 1, "x\x01y");
    page[CRUMB_DATA + 4] = 0xff; /* len 0xffff: dropped to an empty text, not a stall */
    page[CRUMB_DATA + 5] = 0xff;
    CHECK(crumb_follow_next(&f, page, line, sizeof line) > 0);
    CHECK_STR(line, "crumb seq=1 \n");
    init_page(2, 1);
    rec(0, 2, "x\x01y");
    CHECK(crumb_follow_next(&f, page, line, sizeof line) > 0);
    CHECK_STR(line, "crumb seq=2 x?y\n");
    CHECK_EQ(crumb_follow_next(&f, page, line, 8), 0); /* a buffer too small */
}

static void isr_slot(u32 n, const char *text)
{
    u8 *s = page + CRUMB_ISR_OFF + 8 + (u64)((n - 1) % CRUMB_ISR_SLOTS) * CRUMB_ISR_SLOT;

    memset(s, 0, CRUMB_ISR_SLOT);
    memcpy(s, &n, 4);
    memcpy(s + 8, text, strlen(text) + 1);
}

static void isr_total(u32 t)
{
    memcpy(page + CRUMB_ISR_OFF, &t, 4);
}

TEST(crumb_isr_ring_in_order_and_lost) {
    struct crumb_follow f = {0};
    char line[128];

    init_page(1, 0);
    CHECK_EQ(crumb_follow_next_isr(&f, page, line, sizeof line), 0);
    isr_slot(1, "12 ISR in 0 0");
    isr_slot(2, "13 cb:QueueDpc 0 0");
    isr_total(2);
    CHECK(crumb_follow_next_isr(&f, page, line, sizeof line) > 0);
    CHECK_STR(line, "crumb isr n=1 12 ISR in 0 0\n");
    CHECK(crumb_follow_next_isr(&f, page, line, sizeof line) > 0);
    CHECK_STR(line, "crumb isr n=2 13 cb:QueueDpc 0 0\n");
    CHECK_EQ(crumb_follow_next_isr(&f, page, line, sizeof line), 0);
    /* 100 more entries while the follower slept: only the last 14 survive */
    for (u32 n = 89; n <= 102; n++)
        isr_slot(n, "x");
    isr_total(102);
    CHECK(crumb_follow_next_isr(&f, page, line, sizeof line) > 0);
    CHECK_STR(line, "crumb isr lost=86 total=102\n");
    CHECK(crumb_follow_next_isr(&f, page, line, sizeof line) > 0);
    CHECK_STR(line, "crumb isr n=89 x\n");
    CHECK_EQ(f.isr_lost, 86);
}

TEST(crumb_isr_half_written_slot_is_passed_over) {
    struct crumb_follow f = {0};
    char line[128];

    init_page(1, 0);
    isr_slot(1, "a");
    isr_total(2); /* total counted, slot 2 not published yet (seq 0) */
    CHECK(crumb_follow_next_isr(&f, page, line, sizeof line) > 0);
    CHECK_EQ(crumb_follow_next_isr(&f, page, line, sizeof line), 0); /* slot 2: not published, passed over, no stall */
    CHECK_EQ(f.isr_last, 2);
}
