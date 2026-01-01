/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef NVME_MED_GPT_H
#define NVME_MED_GPT_H

#include "types.h"
#include "nvme_gpt.h"
#include "nvme_gpt_policy.h"

/* Pure: no MMIO, no globals, no print. Windows writes the GPT in several commands; this unit stages them in RAM, judges the whole set
 * with gpt_policy_check, and only then hands the mediator the hardware steps. Nothing reaches the disk before the verdict is ALLOW. */

enum med_gpt_wr { MGW_STAGED, MGW_COMMIT, MGW_NOOP, MGW_REFUSED };

/* One hardware step of a commit. flush: send FLUSH. verify: read lba/n back and compare with src. Otherwise write n blocks from src. */
struct med_gpt_step {
    u64 lba;
    u32 n;
    const u8 *src;
    bool flush, verify;
};

struct med_gpt_stats {
    u32 staged, commits, noops, refused, reverts_flush, reverts_timeout, hw_err;
    bool latched_off; /* a hardware step failed: every later GPT write is refused until reset */
};

/* ref: the 44 KiB the disk holds now; it and the stage are copied in. */
struct med_gpt {
    struct gpt_raw ref, stage;
    struct gpt_win w;
    struct med_gpt_stats st;
    u64 last_us;
    u8 state, step;
};

void med_gpt_init(struct med_gpt *g, const struct gpt_raw *ref, struct gpt_win w);

/* A guest WRITE of n 4096-byte blocks at lba. Every LBA must be a GPT LBA (else REFUSED, why "mixed"). STAGED until the stage holds
 * a whole table (gpt_set_sealed); then the policy decides: NOOP, COMMIT (the commit is armed) or REFUSED with its reason (the stage
 * reverts). why is "latched" after a hardware failure and "busy" while a commit runs. */
enum med_gpt_wr med_gpt_write(struct med_gpt *g, u64 lba, u32 n, const u8 *data, u64 now_us, char *why, u32 cap);

/* true: out4k is the staged copy of that GPT LBA (a transaction is open); false: read the disk. */
bool med_gpt_read(const struct med_gpt *g, u64 lba, u8 *out4k);

/* Guest FLUSH: an open, uncommitted transaction reverts. */
void med_gpt_flush(struct med_gpt *g);

/* An open transaction idle for 5,000,000 us reverts (also when the clock stepped back). */
void med_gpt_tick(struct med_gpt *g, u64 now_us);

/* The next hardware step of an armed commit: backup array, backup header, FLUSH, primary LBA 1-5 as one write, FLUSH, read the primary
 * back. False when none. The caller runs it and reports med_gpt_commit_done; the same step is returned until then. */
bool med_gpt_commit_next(struct med_gpt *g, struct med_gpt_step *s);

/* !ok latches the unit off and closes the transaction. After the last ok the stage is the reference. */
void med_gpt_commit_done(struct med_gpt *g, bool ok);

const struct med_gpt_stats *med_gpt_stats(const struct med_gpt *g);

#endif
