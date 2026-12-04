/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The write latch (installer plan, .5): the one set-once place that says which LBAs of the internal disk a write build may write.
 * Both submit points of nvme.c (nvme_exec_command and nvme_hw_submit) ask nvme_wlatch_allows in a write build that enforces the latch
 * (NVME_WLATCH_ENFORCE, Makefile NVME_WLATCH=1). Unset, or latched empty: the no-write policy, READ only. Set: READ, FLUSH, and WRITE and WRITE ZEROES only over
 * a range [SLBA, SLBA + NLB) that lies wholly inside the window or the second window (cdw10/11 and cdw12 of those two opcodes). DATASET MANAGEMENT (0x09)
 * is refused outright: its cdw10/11 are a range count and attributes and the ranges sit in a data buffer, which this unit does not parse.
 *
 * Compiled only in host tests and write builds (like med_guard_write): an NVME_NO_WRITE image has no object of this unit, and
 * check_nvme_nowrite.sh rule 1 refuses its symbols there. nvme_wlatch_set has one legitimate caller, obslot_boot_latch (rule 7a). */

#ifndef NVME_WLATCH_H
#define NVME_WLATCH_H

#include "types.h"
#include "nvme_derive.h"
#include "nvme_med_guard.h"
#include "nvme_policy.h"
#ifndef DBG_HOST
#include "dbg/dbg_config.h" /* NVME_WLATCH_ENFORCE, like NVME_NO_WRITE, comes from build/dbg_cfg.h */
#endif

/* 1: the submit points of nvme.c ask the latch in a write build (Makefile NVME_WLATCH=1). Default 0 until obslot_boot_latch sets the latch (.1):
 * a write build that enforces an unset latch can write nothing. An NVME_NO_WRITE build never reads it. */
#ifndef NVME_WLATCH_ENFORCE
#define NVME_WLATCH_ENFORCE 0
#endif

#define NVME_WLATCH_OP_FLUSH 0x00u
#define NVME_WLATCH_OP_WRITE 0x01u
#define NVME_WLATCH_OP_READ 0x02u
#define NVME_WLATCH_OP_WRITE_ZEROES 0x08u
#define NVME_WLATCH_OP_DSM 0x09u

/* First call latches (an all-zero window, a NULL or a disabled window latches "empty"); later calls change nothing and are counted. win2 may be NULL. */
void nvme_wlatch_set(const struct med_window *win, const struct med_window *win2);

/* The decision for one command. nsid is the command's NSID: WRITE and WRITE ZEROES are allowed only to NVME_BOUND_NSID (nvme_derive.h). slba and nlb (a count of LBAs, not 0-based) matter for WRITE and WRITE ZEROES on the IO queue; READ, FLUSH and the
 * refused DSM ignore them. */
bool nvme_wlatch_allows(bool adminq, u8 opcode, u32 nsid, u64 slba, u32 nlb);

bool nvme_wlatch_is_set(void);  /* a set call happened (also an empty latch) */
u32 nvme_wlatch_rejects(void);  /* set calls that came after the first and were ignored */

#ifdef DBG_HOST
void nvme_wlatch_reset_for_test(void);
#endif

#endif
