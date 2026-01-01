/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef NVME_BENCH_H
#define NVME_BENCH_H

#include "types.h"

/* The pre-launch read-only bench (NVME_BENCH=1 with NVME_S1_HALT=1, ), after S1 and before the halt, in this order: sequential 1 MiB
 * reads at depth 32, random 4 KiB reads at depth 1, the DMA coherence probe (U21), the SART probe (U7), then random 4 KiB reads at depth 4, 16, 31
 * and 32 (the deepest last; a failing run no longer hides the probes), all through nvme_hw_submit and nvme_hw_reap. A failed run prints
 * "nvme-perf: fail <run> ..." and a "nvme-perf: trail ..." line of the last submits and completions. Reads only. The buffers are the top 64 MiB of [ram_base, ram_base + ram_size), which no guest owns in a halting boot.
 * Prints the lines "nvme-perf:", "nvme-coh:" and "nvme-sart:", and last "nvme-perf: verdict pass|FAIL ..." (the pass criterion: no bad or spurious
 * completion, inval-bad 0, both SART probe reads ok; the qd lines alone are not one). Returns false when the bench could not run to its end. */
bool nvme_bench_run(u64 ram_base, u64 ram_size);

#endif
