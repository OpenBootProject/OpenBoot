/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef NVME_MED_REH_H
#define NVME_MED_REH_H

#include "types.h"

/* Pure: no MMIO, no globals, no print. The rehearsal's RAM overlay: every guest WRITE lands here instead of on the disk, and a guest READ
 * shows these blocks over the disk's bytes (struct med_overlay_ops). A block is a 4096-byte page found through an open-addressing index
 * (key = lba + 1, 0 = empty, linear probing); an all-zero block has no page. There is no free list: a rewrite reuses its page. */

#define REH_ZERO 0xFFFFFFFFu

struct med_reh_entry {
    u64 key;
    u32 page; /* page number, or REH_ZERO */
    u32 pad;
};

struct med_reh_stats {
    u64 writes, blocks, zero_blocks, full_refusals, flushes;
    u32 used_pages, cap_pages;
};

struct med_reh {
    struct med_reh_stats st;
    u8 *pages;
    struct med_reh_entry *idx;
    u32 slots, used_slots;
};

/* cap * 4096 + the index (2 * cap entries of 16 bytes) */
u64 med_reh_mem_bytes(u32 cap_pages);

/* mem is 8-byte aligned. 0, or -1 if mem_bytes < med_reh_mem_bytes(cap). The index is cleared here. */
int med_reh_init(struct med_reh *r, void *mem, u64 mem_bytes, u32 cap_pages);

/* n blocks of 4096 bytes at lba. 0, or -1 when they do not fit (no page left, or the index would fill up): then no block of the command is applied. */
int med_reh_write(struct med_reh *r, u64 lba, u32 n, const u8 *data);

/* matches med_overlay_ops.read_blk; ctx is the struct med_reh */
bool med_reh_read_blk(void *ctx, u64 lba, u8 *out4k);

/* counts only */
void med_reh_flush(struct med_reh *r);

const struct med_reh_stats *med_reh_stats(const struct med_reh *r);

/* "nvme-reh: full lba=0x<hex> n=<n>" and "nvme-reh: flush seq=<n>"; the length, or -1 if cap is too small */
int med_reh_full_line(char *out, u32 cap, u64 lba, u32 n);
int med_reh_flush_line(char *out, u32 cap, u32 seq);
/* "nvme-reh: blk <seq>", the tag of the hex records of a GPT block written by write number seq */
int med_reh_blk_tag(char *out, u32 cap, u32 seq);

#endif
