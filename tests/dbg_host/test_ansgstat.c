// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* test_ansgstat.c: what the status words of the native NVMe driver leave in the log ring with ANS_GSTAT_SUM=1 (openboot/src/ans_gstat.c): the running counts once a
 * minute, everything that tells of a fault at once. The words of the first tests are the ones a real boot wrote (2026-12-24). No hardware. */
#include "dbg_test.h"
#include <stdio.h>
#include <string.h>
#include "../../openboot/src/ans_gstat.c"

#define HZ 1000000000ull /* CNTFRQ_EL0 of the M5 */
static char g_ring[1 << 17], g_seen[1 << 17];
static size_t g_n;
static u32 g_lines;
static u64 g_ms;

void lifeline_log_write(const void *buf, size_t len)
{
    const char *p = buf;

    CHECK(len > 0 && p[len - 1] == '\n');              /* the ring stamps a write, not a line: one write is one line */
    CHECK(memchr(p, '\n', len) == p + len - 1);
    CHECK(memchr(p, 0, len) == NULL);
    CHECK(g_n + len < sizeof(g_ring));
    memcpy(g_ring + g_n, p, len);
    g_n += len;
    g_lines++;
}

static void fresh(void)
{
    memset(&g_stat, 0, sizeof(g_stat));
    g_taken = 0;
    g_word_at = 0;
    g_n = g_lines = 0;
    g_ms = 72000;
}

static void word(u32 slot, u32 val)
{
    ans_gstat_log(slot, val, g_ms * (HZ / 1000), HZ);
}

static int now(char *line)
{
    return ans_gstat_now(g_ms * (HZ / 1000), HZ, line, ANS_GSTAT_LINE);
}

/* what was written since the last look */
static const char *said(void)
{
    memcpy(g_seen, g_ring, g_n);
    g_seen[g_n] = 0;
    g_n = g_lines = 0;
    return g_seen;
}

static void started(void)
{
    fresh();
    word(0, 0);
    said();
}

/* the value of a count in a line of counts; ~0 when it is not there */
static u32 in_line(const char *line, const char *what)
{
    char key[24];
    const char *p;
    u32 v = ~0u;

    snprintf(key, sizeof key, " %s=0x", what);
    p = strstr(line, key);
    if (p)
        sscanf(p + strlen(key), "%x", &v);
    return v;
}

TEST(gstat_before_the_start_every_word_as_it_is)
{
    fresh();
    word(22, 0x3000000); word(22, 0x4534e41); word(22, 0x5000000); word(22, 0x6000000); word(6, 3); word(24, 1); word(0, 0); word(1, 0x5000); word(2, 0x10000); word(3, 0xfe00fc);
    CHECK_STR(said(), "ans-native: gstat 22 0x3000000\nans-native: gstat 22 0x4534e41\nans-native: gstat 22 0x5000000\nans-native: gstat 22 0x6000000\nans-native: gstat 6 0x3\n"
                      "ans-native: gstat 24 0x1\nans-native: gstat 0 0x0\nans-native: gstat 1 0x5000\nans-native: gstat 2 0x10000\nans-native: gstat 3 0xfe00fc\n");
}

TEST(gstat_failed_start_hides_nothing)
{
    fresh();
    word(0, 5); word(8, 1); word(30, 7); word(5, 0x1010002); word(8, 2);
    CHECK_STR(said(), "ans-native: gstat 0 0x5\nans-native: gstat 8 0x1\nans-native: gstat 30 0x7\nans-native: gstat 5 0x1010002\nans-native: gstat 8 0x2\n");
}

/* the first rounds of that boot */
static const struct { u32 ms, slot, val; } boot[] = {
    {682, 13, 0x3}, {682, 29, 0x72},
    {713, 8, 0x17}, {713, 12, 0x17}, {713, 14, 0x17}, {713, 18, 0x1}, {713, 21, 0x186}, {713, 22, 0x781}, {713, 23, 0x116a}, {713, 24, 0x8b}, {713, 25, 0x4cd}, {713, 26, 0x45c3},
    {713, 27, 0x17}, {713, 28, 0x17}, {713, 29, 0x4b3}, {713, 30, 0x6748d},
    {729, 8, 0x18}, {729, 12, 0x18}, {729, 14, 0x18}, {729, 21, 0x18b}, {729, 22, 0x7df}, {729, 23, 0x1315}, {729, 24, 0x96}, {729, 25, 0x4fc}, {729, 26, 0x4824}, {729, 27, 0x18},
    {729, 28, 0x18}, {729, 29, 0x525}, {729, 30, 0x9018f},
    {745, 8, 0x19}, {745, 12, 0x19}, {745, 14, 0x19}, {745, 21, 0x190}, {745, 22, 0x823}, {745, 23, 0x1439}, {745, 24, 0x9b}, {745, 25, 0x535}, {745, 26, 0x4a81}, {745, 27, 0x19},
    {745, 28, 0x19}, {745, 29, 0x53f}, {745, 30, 0xa5fe7},
    {776, 8, 0x41}, {776, 9, 0x1}, {776, 12, 0x40}, {776, 14, 0x42}, {776, 16, 0x2}, {776, 18, 0x10003}, {776, 21, 0x312}, {776, 22, 0x1519}, {776, 23, 0x302d}, {776, 24, 0x166},
};

TEST(gstat_first_rounds_of_a_real_boot)
{
    started();
    for (u32 i = 0; i < sizeof boot / sizeof *boot; i++) {
        g_ms = 72000 + boot[i].ms;
        word(boot[i].slot, boot[i].val);
    }
    CHECK_STR(said(), "ans-native: gstat 18 0x1\n"); /* 53 words; the second high-water mark came within the second */
    g_ms = 73712; word(8, 0x42);
    CHECK_STR(said(), "");
    g_ms = 73713; word(8, 0x43);
    CHECK_STR(said(), "ans-native: gstat 18 0x10003\n"); /* and is not lost */
    g_ms = 76999; word(8, 0x44);
    CHECK_STR(said(), "");
    g_ms = 77000; word(8, 0x45); /* five seconds after the start: every count told so far, before the word that is about to be taken */
    CHECK_STR(said(), "ans-native: gstat sum 8=0x44 9=0x1 12=0x40 13=0x3 14=0x42 16=0x2 18=0x10003 21=0x312 22=0x1519 23=0x302d 24=0x166 25=0x535 26=0x4a81 27=0x19 28=0x19 29=0x53f 30=0xa5fe7\n");
}

TEST(gstat_ten_minutes_of_a_game)
{
    static const u32 slots[] = {8, 12, 14, 16, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30};
    u32 sums = 0, words = 0, bytes = 0;

    started();
    for (u32 r = 1; r <= 3000; r++) { /* five rounds a second */
        g_ms += 200;
        for (u32 k = 0; k < sizeof slots / sizeof *slots; k++, words++) {
            word(slots[k], r * 10 + slots[k]);
            if (g_n) {
                char key[8];

                CHECK_EQ(g_lines, 1);
                CHECK_EQ(k, 0); /* before the first word of a round, with the counts of the round before it */
                bytes += (u32)g_n;
                said();
                CHECK(strncmp(g_seen, "ans-native: gstat sum 8=", 24) == 0);
                for (u32 j = 0; j < sizeof slots / sizeof *slots; j++) {
                    snprintf(key, sizeof key, "%u", slots[j]);
                    CHECK_EQ(in_line(g_seen, key), (r - 1) * 10 + slots[j]);
                }
                CHECK_EQ(g_ms, 72000 + 5000 + sums * 60000);
                sums++;
            }
        }
    }
    CHECK_EQ(words, 42000);
    CHECK_EQ(sums, 10);
    CHECK(bytes < 2500); /* 42,000 lines before */
}

TEST(gstat_counts_of_one_round_stay_together)
{
    started();
    for (u32 s = 21; s <= 25; s++)
        word(s, 100 + s);
    g_ms += 4999;
    word(8, 1); word(21, 1021);
    g_ms += 1; /* due now, in the middle of a round */
    word(22, 1022); word(23, 1023); word(24, 1024); word(25, 1025);
    CHECK_STR(said(), "");
    word(8, 2);
    CHECK_STR(said(), "ans-native: gstat sum 8=0x1 21=0x3fd 22=0x3fe 23=0x3ff 24=0x400 25=0x401\n");
}

TEST(gstat_nothing_new_nothing_said)
{
    started();
    word(8, 1); word(30, 1);
    g_ms += 5000; word(15, 0x80020101);
    CHECK_STR(said(), "ans-native: gstat sum 8=0x1 30=0x1\n");
    for (u32 i = 0; i < 20; i++) { /* heartbeats alone, a minute apart: no count has changed */
        g_ms += 60000;
        word(15, 0x80020102 + i);
    }
    CHECK_STR(said(), "");
    word(8, 2); word(8, 3);
    CHECK_STR(said(), "ans-native: gstat sum 8=0x2 30=0x1 heartbeat=0x80020115\n");
}

TEST(gstat_errors_at_once_and_none_lost)
{
    started();
    word(20, 0);
    CHECK_STR(said(), "");
    word(20, 1);
    CHECK_STR(said(), "ans-native: gstat 20 0x1\n");
    for (u32 i = 2; i <= 100; i++) { /* a burst */
        g_ms += 5;
        word(20, i);
    }
    CHECK_STR(said(), "");
    word(20, 100); /* 495 ms */
    g_ms += 504; word(21, 7);
    CHECK_STR(said(), "");
    g_ms += 1; word(21, 8);
    CHECK_STR(said(), "ans-native: gstat 20 0x64\n");
    g_ms += 1000; word(21, 9); word(20, 100);
    CHECK_STR(said(), "");
    word(20, 101);
    CHECK_STR(said(), "ans-native: gstat 20 0x65\n");
}

TEST(gstat_which_counts_are_said_at_once)
{
    for (u32 s = 8; s <= 30; s++) {
        char want[64] = "";

        started();
        if (s == 11 || s == 15 || s == 18 || s == 19 || s == 20)
            snprintf(want, sizeof want, "ans-native: gstat %u 0x2a\n", s);
        word(s, 42);
        CHECK_STR(said(), want);
    }
}

TEST(gstat_two_errors_of_one_round)
{
    started();
    word(19, 1); word(20, 1); word(21, 5);
    CHECK_STR(said(), "ans-native: gstat 19 0x1\nans-native: gstat 20 0x1\n");
    word(11, 1); word(19, 2); word(20, 2); word(21, 6);
    CHECK_STR(said(), "ans-native: gstat 11 0x1\n");
    g_ms += 1000; word(21, 7); word(22, 7); word(23, 7);
    CHECK_STR(said(), "ans-native: gstat 19 0x2\nans-native: gstat 20 0x2\n");
    word(19, 3); word(21, 8);
    g_ms += 1000; word(20, 3); /* 19 waits for its second, which is over: the word that comes now goes first */
    CHECK_STR(said(), "ans-native: gstat 20 0x3\n");
    word(21, 9);
    CHECK_STR(said(), "ans-native: gstat 19 0x3\n");
}

static u32 beat(u32 n, u32 flight, u32 head)
{
    return 0x80000000u | n << 17 | flight << 8 | head;
}

TEST(gstat_a_request_that_stands)
{
    started();
    for (u32 i = 0; i < 50; i++) { /* a busy adapter: the head moves */
        g_ms += 160;
        word(15, beat(i, 3, i * 7 % 254));
    }
    CHECK_STR(said(), "");
    word(15, beat(49, 2, 200 - 128)); g_ms += 160;
    word(15, beat(50, 2, 200)); g_ms += 160;
    CHECK_STR(said(), "");
    word(15, beat(51, 2, 200)); g_ms += 160;
    CHECK_STR(said(), ""); /* once can be chance: the queue is a ring */
    word(15, beat(52, 2, 200));
    CHECK_STR(said(), "ans-native: gstat 15 0x806802c8: 2 in flight, the queue's head has not moved for 320 ms\n");
    for (u32 i = 53; i < 59; i++) {
        g_ms += 160;
        word(15, beat(i, 2, 200));
    }
    CHECK_STR(said(), ""); /* at most once a second */
    g_ms += 160; word(15, beat(59, 2, 200));
    CHECK_STR(said(), "ans-native: gstat 15 0x807602c8: 2 in flight, the queue's head has not moved for 1440 ms\n");
    g_ms += 160; word(15, beat(60, 1, 201)); /* it goes on */
    for (u32 i = 61; i < 70; i++) { /* the same head a second later: other commands may have gone round the queue */
        g_ms += 1000;
        word(15, beat(i, 1, 201));
    }
    for (u32 i = 70; i < 80; i++) { /* the same head every other time */
        g_ms += 160;
        word(15, beat(i, 1, i % 4 < 2 ? 201 : 7));
    }
    for (u32 i = 80; i < 90; i++) { /* nothing in flight */
        g_ms += 160;
        word(15, beat(i, 0, 201));
    }
    CHECK_STR(said(), "");
}

/* one round: `reads` READs of `us` each, `writes` WRITEs */
static struct { u32 done, writes, lat; } h;
static void reads(u32 n, u64 us, u32 writes)
{
    h.done += n + writes; h.writes += writes; h.lat += (u32)(n * us * (HZ / 1000000) / 8);
    g_ms += 200;
    word(8, h.done); word(16, h.writes); word(30, h.lat);
}

TEST(gstat_slow_reads)
{
    started();
    memset(&h, 0, sizeof h);
    h.lat = 0xffffff00 - 6250000; /* the sum of 32 bits wraps after 34 s of READ time: here in the second round */
    reads(1, 50000, 0);
    CHECK_EQ(h.lat, 0xffffff00);
    CHECK_STR(said(), ""); /* the first round after a start has nothing to be compared with */
    reads(20, 175, 5); reads(3, 3400, 0); reads(8, 9999, 100);
    CHECK_STR(said(), "");
    reads(8, 10000, 100);
    CHECK_STR(said(), "ans-native: slow: 8 READs took 10000 us each\n");
    reads(1, 900000, 0); /* 200 ms after the last one */
    CHECK_STR(said(), "");
    g_ms += 1000;
    reads(1, 900000, 0);
    CHECK_STR(said(), "ans-native: slow: 1 READs took 900000 us each\n");
    g_ms += 1000;
    word(8, ++h.done); word(16, h.writes += 3); word(30, h.lat += 25000000); /* more WRITEs than completions, 200 ms: counted as one READ */
    CHECK_STR(said(), "ans-native: slow: 1 READs took 200000 us each\n");
}

TEST(gstat_an_error_goes_before_a_slow_read)
{
    started();
    memset(&h, 0, sizeof h);
    reads(1, 100, 0);
    word(20, 1); word(20, 2);
    CHECK_STR(said(), "ans-native: gstat 20 0x1\n");
    g_ms += 1000; reads(1, 20000, 0);
    CHECK_STR(said(), "ans-native: gstat 20 0x2\nans-native: slow: 1 READs took 20000 us each\n");
}

TEST(gstat_a_crash_says_everything)
{
    char want[8192], *p = want;

    started();
    word(8, 0x100); word(30, 0x2000); word(15, beat(3, 4, 17));
    g_ms += 30;
    word(4, 0xC0000001); /* the driver writes it first, then what changed, then the dump */
    word(20, 1); word(20, 2); word(8, 0x101);
    word(31, 0xC4A50000 | 64);
    for (u32 i = 0; i < 64; i++)
        word(31, 0x20202020 + i);
    word(8, 0x102);
    p += sprintf(p, "ans-native: gstat sum 8=0x100 30=0x2000 heartbeat=0x80060411\nans-native: gstat 4 0xc0000001\nans-native: gstat 20 0x1\nans-native: gstat 20 0x2\nans-native: gstat 8 0x101\n"
                    "ans-native: gstat 31 0xc4a50040\n");
    for (u32 i = 0; i < 64; i++)
        p += sprintf(p, "ans-native: gstat 31 0x%x\n", 0x20202020 + i);
    sprintf(p, "ans-native: gstat 8 0x102\n");
    CHECK_STR(said(), want);
}

TEST(gstat_stop_and_a_new_start)
{
    started();
    word(8, 5); word(20, 3);
    said();
    word(5, 0);
    CHECK_STR(said(), "ans-native: gstat sum 8=0x5 20=0x3\nans-native: gstat 5 0x0\n");
    word(5, 0); word(22, 0x6000000);
    CHECK_STR(said(), "ans-native: gstat 5 0x0\nans-native: gstat 22 0x6000000\n");
    word(0, 0); word(9, 1);
    CHECK_STR(said(), "ans-native: gstat 0 0x0\n");
    g_ms += 5000; word(9, 2);
    CHECK_STR(said(), "ans-native: gstat sum 9=0x1\n"); /* the counts of the driver that is gone are not told as the new one's */
    word(31, 0xD0000002); word(8, 9); /* a driver that comes back without a stop */
    CHECK_STR(said(), "ans-native: gstat 31 0xd0000002\nans-native: gstat 8 0x9\n");
}

TEST(gstat_refused_writes_at_once)
{
    started();
    word(8, 1); word(7, 1); word(7, 3);
    CHECK_STR(said(), "ans-native: gstat 7 0x1\nans-native: gstat 7 0x3\n");
}

TEST(gstat_longest_line_and_short_buffers)
{
    char small[ANS_GSTAT_LINE];
    int n;

    started();
    for (u32 s = 8; s <= 30; s++)
        word(s, s == 15 ? 0x7fffffff : 0xffffffff);
    word(15, 0xffffffff);
    said();
    g_ms += 5000; word(8, 1);
    said();
    n = (int)strlen(g_seen);
    CHECK(n > 300 && n < (int)ANS_GSTAT_LINE - 1);
    CHECK(n > 36);
    CHECK_STR(g_seen + n - 36, " 30=0xffffffff heartbeat=0xffffffff\n");
    for (u32 max = 0; max < 60; max++) {
        memset(small, 'x', sizeof small);
        n = counts(&g_stat, "sum", small, max);
        CHECK(n >= 0 && (max < 2 ? n == 0 : (u32)n < max && small[n - 1] == '\n' && small[n] == 0));
        CHECK_EQ(small[max], 'x');
    }
    n = as_it_is(20, 0x12345678, small, 20);
    CHECK_EQ(n, 19);
}

TEST(gstat_two_processors)
{
    started();
    word(8, 1);
    g_taken = 1; /* the other one is in the middle of a word */
    word(9, 2); word(20, 1);
    CHECK_STR(said(), "ans-native: gstat 9 0x2\nans-native: gstat 20 0x1\n");
    CHECK_EQ(g_taken, 1);
    CHECK_EQ(g_stat.have, 1u << 8);
    g_taken = 0;
    word(9, 3);
    CHECK_STR(said(), "");
    CHECK_EQ(g_taken, 0);
}

TEST(gstat_the_monitors_line)
{
    char line[ANS_GSTAT_LINE];
    int n;

    fresh();
    n = now(line);
    CHECK_EQ(n, strlen(line));
    CHECK_STR(line, "ans-native: gstat now, no word yet\n");
    word(24, 1);
    g_ms += 1234;
    now(line);
    CHECK_STR(line, "ans-native: gstat now (no driver runs), last word 1234 ms ago:\n");
    started();
    word(8, 0x15); word(15, beat(1, 1, 5));
    now(line);
    CHECK_STR(line, "ans-native: gstat now, last word 0 ms ago: 8=0x15 heartbeat=0x80020105\n");
    CHECK_EQ(g_stat.news, true); /* looking changes nothing */
    g_ms += 3600000; /* a freeze: the ring dates the last line of counts only, this the last word */
    now(line);
    CHECK_STR(line, "ans-native: gstat now, last word 3600000 ms ago: 8=0x15 heartbeat=0x80020105\n");
    g_ms -= 3600001; /* the monitor read the clock before the word came */
    now(line);
    CHECK_STR(line, "ans-native: gstat now, last word 0 ms ago: 8=0x15 heartbeat=0x80020105\n");
    g_ms += 1;
    g_taken = 1; g_ms += 70; word(9, 1); /* a word of the processor that did not get the mark counts as well */
    now(line);
    CHECK_STR(line, "ans-native: gstat now, last word 0 ms ago: 8=0x15 heartbeat=0x80020105\n");
    g_taken = 0;
    for (u32 s = 8; s <= 30; s++)
        word(s, 0x7fffffff);
    for (u32 s = 8; s <= 30; s++)
        g_stat.v[s] = 0xffffffff;
    g_stat.hb = 0xffffffff;
    g_stat.run = false;
    n = ans_gstat_now(~0ull / 1000, 1, line, sizeof line);
    CHECK(n > 380 && n < (int)sizeof line - 1 && line[n - 1] == '\n' && strstr(line, " heartbeat=0xffffffff\n"));
}

TEST(gstat_without_a_clock_nothing_is_held_back)
{
    fresh();
    ans_gstat_log(0, 0, 5, 0);
    ans_gstat_log(8, 1, 6, 0);
    CHECK_STR(said(), "ans-native: gstat 0 0x0\nans-native: gstat 8 0x1\n");
}
