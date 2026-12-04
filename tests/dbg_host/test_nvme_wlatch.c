// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The write latch (openboot/src/nvme_wlatch.c): unset = the no-write policy, set once, ranges checked with overflow. */
#include "dbg_test.h"
#include "nvme_wlatch.h"

static struct med_window W(u64 f, u64 l)
{
    struct med_window w = {.first = f, .last = l, .enabled = true};
    return w;
}

TEST(wlatch_unset_equals_nowrite_for_every_opcode_and_queue)
{
    nvme_wlatch_reset_for_test();
    CHECK(!nvme_wlatch_is_set());
    for (int q = 0; q < 2; q++)
        for (u32 op = 0; op < 256; op++) {
            CHECK_EQ(nvme_wlatch_allows(q, (u8)op, 1, 100, 1), nvme_nowrite_allows(q, (u8)op));
            CHECK_EQ(nvme_wlatch_allows(q, (u8)op, 1, 0, 0), nvme_nowrite_allows(q, (u8)op));
        }
}

TEST(wlatch_set_once_and_the_wider_second_set_is_ignored)
{
    struct med_window a = W(1000, 2000), wide = W(0, ~0ull);

    nvme_wlatch_reset_for_test();
    nvme_wlatch_set(&a, NULL);
    CHECK(nvme_wlatch_is_set());
    nvme_wlatch_set(&wide, &wide);
    nvme_wlatch_set(NULL, NULL);
    CHECK_EQ(nvme_wlatch_rejects(), 2);
    CHECK(nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, 1000, 1));
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, 5000, 1));
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, 999, 1));
}

TEST(wlatch_range_edges)
{
    struct med_window a = W(1000, 2000);

    nvme_wlatch_reset_for_test();
    nvme_wlatch_set(&a, NULL);
    CHECK(nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, 2000, 1));  /* the last LBA */
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, 2000, 2)); /* crosses last + 1 */
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, 2001, 1));
    CHECK(nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, 1000, 1001)); /* exactly the window */
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, 1000, 1002));
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, 999, 2)); /* starts one below */
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, 1500, 0)); /* a count of zero names nothing */
}

TEST(wlatch_overflow_is_refused)
{
    struct med_window all = W(0, ~0ull);

    nvme_wlatch_reset_for_test();
    nvme_wlatch_set(&all, NULL);
    CHECK(nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, ~0ull, 1));
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, ~0ull, 2));
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, ~0ull - 3, 8));
    CHECK(nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, ~0ull - 3, 4));
    CHECK(nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE_ZEROES, 1, 5, 0xFFFFFFFFu)); /* inside the all-LBA window: allowed */
    nvme_wlatch_reset_for_test();
    struct med_window hi = W(1ull << 63, ~0ull);
    nvme_wlatch_set(&hi, NULL);
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, 5, 0xFFFFFFFFu));
}

TEST(wlatch_opcodes_when_set)
{
    struct med_window a = W(1000, 2000);

    nvme_wlatch_reset_for_test();
    nvme_wlatch_set(&a, NULL);
    CHECK(nvme_wlatch_allows(false, NVME_WLATCH_OP_READ, 1, 0, 1)); /* READ is always fine */
    CHECK(nvme_wlatch_allows(false, NVME_WLATCH_OP_READ, 1, 99999, 1));
    CHECK(nvme_wlatch_allows(false, NVME_WLATCH_OP_FLUSH, 1, 0, 0));
    CHECK(nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE_ZEROES, 1, 1000, 8));
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE_ZEROES, 1, 3000, 8));
    /* DSM has no LBA in cdw10/11 (range count, attributes): refused whatever the dwords look like, inside the window or not */
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_DSM, 1, 1000, 8));
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_DSM, 1, 1990, 20));
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_DSM, 1, 0, 1));
    for (u32 op = 0; op < 256; op++) {
        if (op == NVME_WLATCH_OP_READ || op == NVME_WLATCH_OP_FLUSH || op == NVME_WLATCH_OP_WRITE || op == NVME_WLATCH_OP_WRITE_ZEROES)
            continue;
        CHECK(!nvme_wlatch_allows(false, (u8)op, 1, 1500, 1)); /* anything else: refused */
    }
}

TEST(wlatch_flush_with_an_empty_latch_is_refused)
{
    struct med_window off = {0};

    nvme_wlatch_reset_for_test();
    nvme_wlatch_set(&off, NULL);
    CHECK(nvme_wlatch_is_set());
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_FLUSH, 1, 0, 0));
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, 5, 1));
    struct med_window a = W(1000, 2000);
    nvme_wlatch_set(&a, NULL); /* an empty latch cannot be reopened */
    CHECK_EQ(nvme_wlatch_rejects(), 1);
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, 1500, 1));
    for (u32 op = 0; op < 256; op++)
        CHECK_EQ(nvme_wlatch_allows(false, (u8)op, 1, 1500, 1), nvme_nowrite_allows(false, (u8)op));
}

TEST(wlatch_null_and_inverted_windows_latch_empty)
{
    struct med_window inv = W(2000, 1000);

    nvme_wlatch_reset_for_test();
    nvme_wlatch_set(NULL, NULL);
    CHECK(nvme_wlatch_is_set());
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, 5, 1));
    nvme_wlatch_reset_for_test();
    nvme_wlatch_set(&inv, NULL);
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, 1500, 1));
}

TEST(wlatch_second_window)
{
    struct med_window a = W(1000, 2000), b = W(5000, 5100);

    nvme_wlatch_reset_for_test();
    nvme_wlatch_set(&a, &b);
    CHECK(nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, 5000, 101));
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, 5000, 102));
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, 1990, 3100)); /* spans the gap between the two */
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, 2001, 100));
}

TEST(wlatch_a_disabled_second_window_opens_nothing)
{
    struct med_window a = W(1000, 2000), off = {.first = 5000, .last = 5100, .enabled = false};

    nvme_wlatch_reset_for_test();
    nvme_wlatch_set(&a, &off);
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 1, 5000, 1));
}

TEST(wlatch_admin_queue_is_the_nowrite_policy_even_when_set)
{
    struct med_window all = W(0, ~0ull);

    nvme_wlatch_reset_for_test();
    nvme_wlatch_set(&all, &all);
    for (u32 op = 0; op < 256; op++)
        CHECK_EQ(nvme_wlatch_allows(true, (u8)op, 1, 0, 1), nvme_nowrite_allows(true, (u8)op));
}

/* The window belongs to one namespace: write-class commands to any other NSID are refused, whatever the LBAs (the Apple ANS has NN 3). */
TEST(write_to_other_nsid_refused)
{
    struct med_window w = {.first = 1000, .last = 2000, .enabled = true};

    nvme_wlatch_reset_for_test();
    nvme_wlatch_set(&w, NULL);
    CHECK(nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, NVME_BOUND_NSID, 1500, 1));
    CHECK(nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE_ZEROES, NVME_BOUND_NSID, 1500, 1));
    for (u32 nsid = 0; nsid < 8; nsid++) {
        if (nsid == NVME_BOUND_NSID)
            continue;
        CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, nsid, 1500, 1));
        CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE_ZEROES, nsid, 1500, 1));
    }
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, 0xFFFFFFFFu, 1500, 1)); /* the broadcast NSID */
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_DSM, 2, 1500, 1));
    CHECK(!nvme_wlatch_allows(false, 0x19, NVME_BOUND_NSID, 1500, 1)); /* COPY */
}

/* No namespace is bound while the latch is empty: nothing is writable to NSID 1 either */
TEST(bound_nsid_missing_refused)
{
    nvme_wlatch_reset_for_test();
    nvme_wlatch_set(NULL, NULL);
    CHECK(!nvme_wlatch_allows(false, NVME_WLATCH_OP_WRITE, NVME_BOUND_NSID, 1500, 1));
}
