/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef NVME_BENCH_CORE_H
#define NVME_BENCH_CORE_H

#include "nvme.h"
#include "nvme_med.h"
#include "types.h"

/* The pure read loop of the G2b bench (root-cause ): the tag free list, the completion bookkeeping and the stall bailout.
 * The hardware (or, in host tests, a fake controller that dies on a duplicate live tag) is behind the five callbacks. Slot s runs as hardware
 * tag s + VANS_HW_TAG_BASE. Reads only: the callbacks build READ commands. */
struct bench_hw {
    void *ctx;
    void (*submit)(void *ctx, u32 slot, u64 lba, u32 pages);
    bool (*reap)(void *ctx, struct nvme_cqe *c);
    void (*drain)(void *ctx);
    bool (*crashed)(void *ctx);
    u64 (*now_us)(void *ctx);
};

#define BENCH_TRAIL 16

struct bench_run {
    u32 bad;         /* completions with an error status, an unknown tag or a tag nothing waited for */
    u32 spurious;    /* of those: a completion for a slot that was not in flight */
    u32 max_lat_us;
    u64 sum_lat_us;
    u64 elapsed_us;
    u32 issued, done, inflight, live; /* where the run stopped (also on failure) */
    u32 trail_n;                      /* events so far; the last BENCH_TRAIL are in trail[] (oldest at trail_n % BENCH_TRAIL once full) */
    u8 trail[BENCH_TRAIL];            /* bit 7: 0 submit, 1 completion; bit 6: completion for a slot not in flight; bits 5:0: hardware tag */
};

/* The next random start LBA in [0, nsze - 1] of the xorshift64 sequence kept in *state (seed it non-zero). rdbench in the guest uses the same generator. */
u64 bench_lba_next(u64 *state, u64 nsze, u32 pages);

/* total reads of `pages` blocks at `depth` (1..32): sequential from LBA 0 or random over [0, nsze - 1]. False if the bench gave up (a crash or no completion
 * for B_STALL_US). The same seed gives the same LBAs. */
bool bench_run_reads(const struct bench_hw *hw, struct bench_run *r, u32 depth, u32 total, u32 pages, bool seq, u64 nsze, u64 seed,
                     u64 stall_us);

/* What the printed qd lines do not say (review I2): a run whose reads all completed with an error status still ends with done == total and a high
 * kIOPS figure. The bench's pass is the verdict, not the qd lines: no run saw a bad or spurious completion, TCB_STAT was 0 after every INVAL
 * and both SART probe reads matched. At least one run must have been added. Read data is only checked by the SART probe (CRC against the reference). */
struct bench_verdict {
    u32 runs, bad, spurious;
};

void bench_verdict_add(struct bench_verdict *v, const struct bench_run *r);
bool bench_verdict_pass(const struct bench_verdict *v, u32 inval_bad, bool sart_ok);

#endif
