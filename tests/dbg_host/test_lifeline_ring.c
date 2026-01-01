// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* lifeline_ring.c: the previous boot's log reaches the console, and only when it is read before the init clears it. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "lifeline_ring.h"

static lifeline_log_t ring;
static char console[1 << 17];
static size_t console_n;

int debug_printf(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(console + console_n, sizeof console - console_n, fmt, ap);
    va_end(ap);
    console_n += n;
    return n;
}

static void emit(const void *buf, size_t len)
{
    memcpy(console + console_n, buf, len);
    console_n += len;
}

/* a ring the way a hung boot leaves it: our magic, some log, generation 7 */
static void previous_boot(const char *text)
{
    memset(&ring, 0, sizeof ring);
    memset(console, 0, sizeof console);
    console_n = 0;
    ring.magic = LIFELINE_LOG_MAGIC;
    ring.size = LIFELINE_LOG_SIZE;
    ring.generation = 7;
    ring.write_off = strlen(text);
    memcpy(ring.data, text, strlen(text));
}

TEST(lifeline_init_then_dump_prints_nothing) {
    /* the order openboot_main had: the defect the fix is for */
    previous_boot("hung in the hold\n");
    lifeline_ring_init(&ring);
    CHECK(!lifeline_ring_dump_previous(&ring, emit));
    CHECK_EQ(console_n, 0);
}

TEST(lifeline_boot_prints_the_previous_log_first) {
    previous_boot("hung in the hold\n");
    lifeline_ring_boot(&ring, emit);
    CHECK(strstr(console, "previous boot (gen 7) left 17 bytes"));
    CHECK(strstr(console, "--- begin previous log tail ---\nhung in the hold\n--- end previous log tail ---"));
}

TEST(lifeline_boot_leaves_an_empty_attached_ring_of_a_later_generation) {
    previous_boot("x\n");
    lifeline_ring_boot(&ring, emit);
    CHECK_EQ(ring.magic, LIFELINE_LOG_MAGIC);
    CHECK_EQ(ring.size, LIFELINE_LOG_SIZE);
    CHECK_EQ(ring.write_off, 0);
    CHECK(ring.generation > 7);
    CHECK_EQ(ring.data[0], 0);
}

TEST(lifeline_boot_adds_a_newline_to_a_log_that_ends_without_one) {
    previous_boot("no newline");
    lifeline_ring_boot(&ring, emit);
    CHECK(strstr(console, "no newline\n--- end previous log tail ---"));
}

TEST(lifeline_boot_prints_only_the_last_ring_of_a_long_log) {
    previous_boot("");
    ring.write_off = LIFELINE_LOG_DATA + 10; /* wrapped by ten bytes */
    for (u64 i = 0; i < LIFELINE_LOG_DATA; i++)
        ring.data[i] = 'a' + i % 26;
    lifeline_ring_boot(&ring, emit);
    CHECK(strstr(console, "left 65482 bytes"));
    CHECK(console_n > LIFELINE_LOG_DATA && console_n < LIFELINE_LOG_DATA + 300);
}

TEST(lifeline_boot_of_a_ring_that_is_not_ours_prints_nothing_and_starts_at_generation_one) {
    memset(&ring, 0xa5, sizeof ring);
    console_n = 0;
    lifeline_ring_boot(&ring, emit);
    CHECK_EQ(console_n, 0);
    CHECK_EQ(ring.magic, LIFELINE_LOG_MAGIC);
    CHECK_EQ(ring.generation, 1);
    CHECK_EQ(ring.write_off, 0);
}

TEST(lifeline_boot_of_an_empty_previous_log_prints_nothing) {
    previous_boot("");
    lifeline_ring_boot(&ring, emit);
    CHECK_EQ(console_n, 0);
    CHECK_EQ(ring.magic, LIFELINE_LOG_MAGIC);
}
