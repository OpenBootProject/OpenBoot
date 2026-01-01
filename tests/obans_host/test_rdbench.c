// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* rdbench_core: the random LBA sequence is the EL2 bench's, and the three result lines are printed as the bench prints them. */
#include <string.h>
#include "dbg_test.h"
#include "rdbench_core.h"

TEST(rdbench_lba_same_as_bench)
{
    /* xorshift64 from seed 1 modulo 2^30: the sequence nvme_bench_core.c submits for a random run with that seed */
    static const u64 want[8] = {8527937, 201397313, 780543529, 358449189, 274305637, 626202625, 733847153, 349788429};
    u64 rd = 1, bench = 1;

    for (u32 i = 0; i < 8; i++) {
        CHECK_EQ(rdbench_lba(&rd, 1ull << 30, 1), want[i]);
        CHECK_EQ(bench_lba_next(&bench, 1ull << 30, 1), want[i]);
    }
    rd = 1;
    CHECK_EQ(rdbench_lba(&rd, 0, 1), 0); /* an empty namespace is not a division by zero */
}

TEST(rdbench_line_format)
{
    char out[96];
    struct rdbench_stats seq = {.ios = 256, .bytes = 256ull << 20, .elapsed_us = 100000};
    struct rdbench_stats qd1 = {.ios = 10000, .sum_lat_us = 600000, .max_lat_us = 1234, .elapsed_us = 600000};
    struct rdbench_stats qd32 = {.ios = 10000, .elapsed_us = 20000};

    CHECK_EQ(rdbench_line(out, sizeof(out), RDBENCH_SEQ, &seq), 42);
    CHECK_STR(out, "rdbench: seq-rd 256MiB qd32 1MiB 2684 MB/s");
    CHECK(rdbench_line(out, sizeof(out), RDBENCH_RD4K_QD1, &qd1) > 0);
    CHECK_STR(out, "rdbench: rd4k qd1 avg 60 us max 1234 us");
    CHECK(rdbench_line(out, sizeof(out), RDBENCH_RD4K_QD32, &qd32) > 0);
    CHECK_STR(out, "rdbench: rd4k qd32 500 kIOPS");
    CHECK_EQ(rdbench_line(out, 43, RDBENCH_SEQ, &seq), 42); /* exact fit: the terminator takes the last byte */
    CHECK_EQ(rdbench_line(out, 42, RDBENCH_SEQ, &seq), -1);
    CHECK_EQ(rdbench_line(out, 20, RDBENCH_SEQ, &seq), -1); /* does not fit: nothing half-written is reported as a line */
}

TEST(rdbench_ext_line_and_percentiles)
{
    char out[384];
    u32 hist[11] = {0};
    struct rdbench_ext e = {.phase = "randq", .st = {.ios = 100, .bytes = 409600, .elapsed_us = 2500000, .sum_lat_us = 5000, .max_lat_us = 900},
                            .p50_us = 40, .p99_us = 90, .threads = 4, .qd = 32, .block = 4096, .user_us = 1000000, .kernel_us = 2500000,
                            .stalls = 3, .stall_us = 93000};

    CHECK(rdbench_ext_line(out, sizeof(out), &e) > 0);
    CHECK_STR(out, "rdbench: phase=randq bytes=409600 seconds=2.500000 mbps=0 iops=40 ios=100 lat_avg_us=50 lat_p50_us=40 lat_p99_us=90 lat_max_us=900 "
                   "threads=4 qd=32 block=4096 user_us=1000000 kernel_us=2500000 cpu_us_per_io=35000.000 stalls=3 stall_us=93000");
    CHECK_EQ(rdbench_ext_line(out, 20, &e), -1);
    hist[1] = 50; /* 50 reads at 1 us, 49 at 5 us, 1 over the histogram */
    hist[5] = 49;
    hist[10] = 1;
    CHECK_EQ(rdbench_pct(hist, 11, 100, 50, 777), 1);
    CHECK_EQ(rdbench_pct(hist, 11, 100, 99, 777), 5);
    CHECK_EQ(rdbench_pct(hist, 11, 100, 100, 777), 777);
}

TEST(rdbench_crc32_and_first_diff)
{
    static const u8 a[9] = "123456789", b[9] = "123456780";

    CHECK_EQ(rdbench_crc32(0, a, 9), 0xCBF43926u);                       /* zlib's check value */
    CHECK_EQ(rdbench_crc32(rdbench_crc32(0, a, 4), a + 4, 5), 0xCBF43926u); /* running */
    CHECK_EQ(rdbench_crc32(0, a, 0), 0);
    CHECK_EQ(rdbench_first_diff(a, b, 9), 8);
    CHECK_EQ(rdbench_first_diff(a, b, 8), 8); /* equal over the compared length */
    CHECK_EQ(rdbench_first_diff(a, a, 9), 9);
    CHECK_EQ(rdbench_first_diff(a, b, 0), 0);
}
