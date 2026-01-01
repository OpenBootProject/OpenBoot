// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The R1 rehearsal's GPT writes (tools/nvme_reh_report.py --extract-gpt) replayed on the host through the window guard and the validate policy. */
#ifndef R1_REPLAY_H
#define R1_REPLAY_H

#include <stddef.h>
#include "nvme_med_gpt.h"
#include "nvme_med_guard.h"

#define R1_REC_BYTES (4u + 8u + 4096u) /* r1_gpt_writes.bin record: u32 seq, u64 lba, one 4096-byte block, little endian */

struct r1_result {
    u32 writes, flushes;
    u32 refuse_refused;                   /* refuse policy: writes the window guard refuses (all of them, or the window is wrong) */
    u32 commits, noops, refused, reverts; /* validate policy: tables committed, identical, refused, transactions a FLUSH reverted */
    char why[64];                         /* the first refusal's reason */
    const char *outcome;                  /* "refuse" (no GPT write), "owner" (a refusal or a revert), "validate" */
    bool tables_valid, apple_same;        /* after the last commit: all four GPT parts CRC-valid and agreeing; every Apple slot byte-identical to S1 */
    bool window_ok;                       /* med_window_check of the disk after the replay, 0; true without a cfg */
};

/* s1: the GPT the S1 read held. rec/order: r1_gpt_writes.bin and r1_order.txt. win: the window the guard uses; cfg: the constants for the check of the
 * disk after the replay, or NULL to skip it. 0, or -1 when the files do not agree (a record the order does not name, an order line without its record). */
int r1_replay(const struct gpt_raw *s1, struct gpt_win win, const struct med_window_cfg *cfg, const u8 *rec, size_t rec_len, const char *order, struct r1_result *out);

#endif
