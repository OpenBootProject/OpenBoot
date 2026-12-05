/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* DWMHANG.md Q4: the part of the hang report that names the hung job (core/agx_jobsnap.h) and the GPU MMU fault behind a kind-3 firmware restart.
 * Lines:
 *   GPUDIAG mmu fault (kind 3, select written): d800 S status X addr_word A [fault <reason> read|write va V requestor R fw_pipes P ctx C level L]
 *   GPUDIAG mmu fault snapshot (firmware stop, before the ack): valid taken rec_cnt rec_cnt_now job_n ctx src, then "mmu fault snapshot:" / "mmu fault snapshot bank:" lines as above and
 *     "mmu fault snapshot fw block (t1[5]):" (F6V3.md Q1: agx_gpu_recover's read at state 1; the live read below finds 0 once the firmware reset after the ack ran)
 *   GPUDIAG mmu fault bank scan: ... (every other selector that holds a latched fault, at most 8), then "other_banks_with_a_fault N d800_restored D"
 *   GPUDIAG job (last kicked pass): job_n pass of stream state shaders load
 *   GPUDIAG job target: va size w h pitch fmt layout flags
 *   GPUDIAG job user addr: +off=va ...
 *   GPUDIAG job extents (process): n ...
 *   GPUDIAG job fault va: va in_extent k ext_va ext_bytes off | NOT_MAPPED below below_end above
 * The only register writes of the report: the MMU fault selector d800, and only when the restart packet says kind 3 (MMU fault) and a hang latched the device (no job runs). The firmware
 * writes d800 itself before each of its own reads (F:0x6780, F:0x12439 area, F:0x16898 area), and the old value is written back. */
#ifndef AGX_GPUDIAG_JOB_H
#define AGX_GPUDIAG_JOB_H

#include "agx_gpu.h"
#include "agx_diag_fmt.h"

void agx_diag_hung_job(struct agx_dsink *s, struct agx_gpu *g);
/* the firmware's pipe flags of a BIF requestor (F:0x48c0c): 1 any, 2 pipe 0, 4 pipe 1, 8 pipe 2, 0 none */
unsigned agx_diag_req_pipes(uint32_t requestor);
/* 1 and *k = the snapshot extent that holds va, or 0 */
int agx_diag_job_find(const struct agx_jobsnap *j, uint64_t va, unsigned *k);

#endif
