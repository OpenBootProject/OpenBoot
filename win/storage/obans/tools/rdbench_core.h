/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The pure part of rdbench.exe, the read-only raw-read bench the guest runs against the disk: the random LBA sequence and the result lines.
 * No Windows header, no libc, no globals. The lines have the shape of the EL2 bench's (openboot/src/nvme_bench.c) so the two can be compared. */

#ifndef RDBENCH_CORE_H
#define RDBENCH_CORE_H

#include "nvme_bench_core.h"
#include "types.h"

enum rdbench_kind { RDBENCH_SEQ, RDBENCH_RD4K_QD1, RDBENCH_RD4K_QD32 };

struct rdbench_stats {
    u32 ios;
    u32 max_lat_us;
    u64 bytes;
    u64 elapsed_us;
    u64 sum_lat_us;
};

/* The same sequence as the EL2 bench's random run for the same seed (state starts as the seed). */
u64 rdbench_lba(u64 *state, u64 nsze, u32 pages);

/* Extended per-phase line: key=value pairs a script can parse. Latencies come from a 1 us histogram (the last bucket is "over", answered by max_lat_us). */
struct rdbench_ext {
    const char *phase; /* seq, rand1 or randq */
    struct rdbench_stats st;
    u32 p50_us, p99_us, threads, qd, block;
    u64 user_us, kernel_us;
    u32 stalls;   /* waits for a completion of RDBENCH_STALL_US or longer, with reads in flight */
    u64 stall_us; /* their sum */
};

#define RDBENCH_STALL_US 5000u

/* zlib's CRC32, running: 0 for the first call, the previous result after it. */
u32 rdbench_crc32(u32 crc, const u8 *p, u32 n);

/* The index of the first byte at which a[] and b[] differ, n when the n bytes are equal. */
u32 rdbench_first_diff(const u8 *a, const u8 *b, u32 n);

/* The us value at percentile pct (1..100) of `total` samples in hist[nbuckets]; the last bucket and anything past the data answer max_lat_us. */
u32 rdbench_pct(const u32 *hist, u32 nbuckets, u64 total, u32 pct, u32 max_lat_us);

/* One extended line without a newline, the same return convention as rdbench_line. */
int rdbench_ext_line(char *out, u32 cap, const struct rdbench_ext *e);

/* One result line without a newline. Its length, or -1 if it does not fit in cap bytes with the terminator. */
int rdbench_line(char *out, u32 cap, enum rdbench_kind k, const struct rdbench_stats *s);

#endif
