/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* STALL.md: the free list of the reserved pool across an in-place replace (restart-device, driver update).
 *
 * The pool (agx_os_wdm.c, pool-001) is a bump allocator with a free list. Before this record the next instance resumed at the old high-water mark and forgot every block the old
 * instance had freed (agx_os_wdm_pool_enable: "the extents an earlier instance freed are not known here"). Each replace therefore lost the old instance's holes, and a burst (the
 * 31-process walk of M2-PREP 64) raised the high-water mark for the rest of the boot. In M2-PREP 62 and 65 the pool was full at the ATTACH (used 0xfff8000 of 0xfff8000): every UAT
 * table page (16 KiB, never an overflow block) was refused, the process had no GPU mappings, the submission was refused (why STAGE, "nothing is mapped") and the UMD's completion
 * word never advanced: the "silent stall". A reboot cleared it because a cold BOOT starts the pool at 0.
 *
 * The old instance writes its free list here, in the descriptor page behind struct agx_desc, at the detach; the next instance takes it at the attach, after checking it belongs to
 * that very descriptor (detach count, pool geometry, used / high), cuts out every range the descriptor still names (defence in depth: a freed block is never referenced, but the
 * check is cheap), and then zeroes the record (a crashed instance must not hand the same holes out twice). Pure: no OS include, no allocation. */
#ifndef AGX_POOLREC_H
#define AGX_POOLREC_H

#include <stddef.h>
#include <stdint.h>
#include "agx_attach.h"

#define AGX_POOLREC_OFF 0x2c00u /* in the descriptor page (AGX_OS_WDM_DESC_OFF + 16 KiB): struct agx_desc is 11024 bytes, the record ends before 0x4000 (the P-LOG page) */
#define AGX_POOLREC_END 0x4000u
#define AGX_POOLREC_MAGIC 0x31434552504c4f50ull /* "POLPREC1" */
#define AGX_POOLREC_VERSION 1u
#define AGX_POOLREC_MAX 300u

struct agx_poolrec_ext {
    uint64_t off, bytes; /* pool offsets (from the pool start, desc.pool_pa) */
};

struct agx_poolrec {
    uint64_t magic;
    uint32_t version, size;
    uint32_t crc, detach_count;          /* == desc.detach_count of the descriptor written in the same detach */
    uint64_t pool_pa, pool_bytes, used, high; /* == the descriptor's pool fields */
    uint32_t n, dropped;                 /* extents kept; extents that did not fit (space lost, as before) */
    uint64_t dropped_bytes;
    struct agx_poolrec_ext e[AGX_POOLREC_MAX];
};

_Static_assert(AGX_POOLREC_OFF >= sizeof(struct agx_desc), "pool record: behind the descriptor");
_Static_assert(AGX_POOLREC_OFF + sizeof(struct agx_poolrec) <= AGX_POOLREC_END, "pool record: inside the descriptor page");

/* fill and seal the record from the old instance's free list (any order; sorted here, the largest kept when more than AGX_POOLREC_MAX) */
void agx_poolrec_build(struct agx_poolrec *r, uint32_t detach_count, uint64_t pool_pa, uint64_t pool_bytes, uint64_t used, uint64_t high, const struct agx_poolrec_ext *fr, unsigned n);

/* the extents the new instance may hand out again: the recorded holes plus [used, resume), each inside [0, resume). 0 extents and *why set when the record does not belong to the
 * descriptor `d` or is damaged; `resume` is agx_desc_pool_resume(d). out holds at least AGX_POOLREC_MAX + 1 entries. */
unsigned agx_poolrec_take(const struct agx_poolrec *r, const struct agx_desc *d, uint64_t resume, struct agx_poolrec_ext *out, unsigned cap, const char **why);

/* remove [off, off + bytes) from the sorted extent list (in place; a split needs one free entry, else the smaller piece is dropped) */
void agx_poolrec_cut(struct agx_poolrec_ext *e, unsigned *n, unsigned cap, uint64_t off, uint64_t bytes);

/* cut every pool range the descriptor (and its parked-slot block `rs`, NULL when absent or not valid) names out of the list; returns the bytes removed */
uint64_t agx_poolrec_cut_refs(struct agx_poolrec_ext *e, unsigned *n, unsigned cap, const struct agx_desc *d, const struct agx_desc_rslots *rs);

uint64_t agx_poolrec_bytes(const struct agx_poolrec_ext *e, unsigned n);

#endif
