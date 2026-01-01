// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* earlybuf.c: the console bytes written before the lifeline address is known are kept in a bounded static buffer and flushed once it is.
 * The buffer never overruns, never blocks, and says how much it dropped. */
#include <string.h>
#include "dbg_test.h"
#include "earlybuf.h"

static char sunk[EARLYBUF_SIZE + 256];
static size_t sunk_len;
static int sink_calls;

static void sink(const void *p, size_t n)
{
    memcpy(sunk + sunk_len, p, n);
    sunk_len += n;
    sink_calls++;
}

static void reset(void)
{
    sunk_len = 0;
    sink_calls = 0;
    memset(sunk, 0, sizeof sunk);
}

TEST(small_writes_come_out_in_order) {
    struct earlybuf b;

    reset();
    earlybuf_init(&b);
    earlybuf_put(&b, "Initializing", 12);
    earlybuf_put(&b, "\n", 1);
    earlybuf_put(&b, "x", 0);
    CHECK_EQ(b.len, 13);
    CHECK_EQ(earlybuf_drain(&b, sink), 13);
    CHECK_EQ(sunk_len, 13);
    CHECK_MEM(sunk, "Initializing\n", 13);
    CHECK_EQ(b.len, 0);
    CHECK_EQ(b.dropped, 0);
    /* an empty buffer drains to nothing, and calls the sink never */
    reset();
    CHECK_EQ(earlybuf_drain(&b, sink), 0);
    CHECK_EQ(sink_calls, 0);
}

TEST(a_full_buffer_drops_the_tail_and_says_so) {
    struct earlybuf b;
    char big[EARLYBUF_SIZE + 100];

    reset();
    earlybuf_init(&b);
    memset(big, 'a', sizeof big);
    earlybuf_put(&b, big, 10);
    earlybuf_put(&b, big, sizeof big); /* more than is left: the part that fits is kept, the rest counted */
    CHECK_EQ(b.len, EARLYBUF_SIZE);
    CHECK_EQ(b.dropped, 10 + 100);
    earlybuf_put(&b, "zzz", 3); /* full: dropped whole */
    CHECK_EQ(b.len, EARLYBUF_SIZE);
    CHECK_EQ(b.dropped, 113);
    CHECK_EQ(earlybuf_drain(&b, sink), EARLYBUF_SIZE);
    CHECK(sunk_len > EARLYBUF_SIZE); /* the notice follows the kept bytes */
    CHECK(strstr(sunk + EARLYBUF_SIZE, "113") != NULL);
    CHECK(strstr(sunk + EARLYBUF_SIZE, "dropped") != NULL);
    CHECK_EQ(sunk[0], 'a');
    CHECK_EQ(sunk[EARLYBUF_SIZE - 1], 'a');
    CHECK_EQ(b.len, 0);
    CHECK_EQ(b.dropped, 0);
    CHECK(sunk_len < sizeof sunk); /* the notice is short */
}

static struct earlybuf rb;
static int reentered;

static void reenter(const void *p, size_t n)
{
    (void)p;
    (void)n;
    if (!reentered++)
        earlybuf_put(&rb, "cd", 2);
}

TEST(a_write_during_the_flush_is_kept_for_the_next_one_not_lost_or_looped) {
    reset();
    reentered = 0;
    earlybuf_init(&rb);
    earlybuf_put(&rb, "ab", 2);
    CHECK_EQ(earlybuf_drain(&rb, reenter), 2);
    CHECK_EQ(reentered, 1);
    CHECK_EQ(rb.len, 2); /* "cd" waits for the next drain */
    CHECK_EQ(earlybuf_drain(&rb, sink), 2);
    CHECK_MEM(sunk, "cd", 2);
}

TEST(null_and_bad_arguments_are_ignored) {
    struct earlybuf b;

    earlybuf_init(&b);
    earlybuf_put(NULL, "a", 1);
    earlybuf_put(&b, NULL, 4);
    CHECK_EQ(b.len, 0);
    CHECK_EQ(earlybuf_drain(NULL, sink), 0);
    CHECK_EQ(earlybuf_drain(&b, NULL), 0);
}
