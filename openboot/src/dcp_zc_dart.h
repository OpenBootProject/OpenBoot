/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The 3-level page-table math of dart-dcp (SID 23) and dart-disp0 (SID 0) as pure functions, for the
 * zero-copy GOP: 16 KiB pages, 11 index bits per level, iBoot's table-pointer form (PA>>14<<10 | 1)
 * and leaf form (probe 2a, dcp_probe.c's leaf_slot_l0 and map_buf). Table memory is reached only
 * through a caller-supplied accessor, which also owns the cache maintenance (clean to PoC after a
 * write) and the TLB flush. Existing entries are never changed: a range is validated first, every
 * table it needs is allocated second, and only then is anything written.
 */

#ifndef DCP_ZC_DART_H
#define DCP_ZC_DART_H

#include "types.h"

struct dcpzc_pt_ops {
    u64 (*rd)(void *ctx, u64 pa);
    void (*wr)(void *ctx, u64 pa, u64 v);
    /* wr stores one entry and cleans it to the point of coherency; alloc_table returns the PA of a
     * zeroed, cleaned, 16 KiB aligned page below 1<<44 from the DCP pool, or 0 when exhausted (any
     * other result makes dcpzc_map_range fail before it writes) */
    u64 (*alloc_table)(void *ctx);
    void *ctx;
};

/* A leaf for the 16 KiB page at pa: sp_end 0xfff, valid; bit 1 (UNCACHABLE) for dart-disp0 */
u64 dcpzc_leaf(u64 pa, bool uncachable);

/* The table index of iova at lvl (0 = L0 .. 2 = leaf table) */
u32 dcpzc_idx(u64 iova, u32 lvl);

/* 0 = mapped (*pte is the leaf; any non-zero leaf counts), 1 = unmapped, -1 = a table entry that is
 * not iBoot's table-pointer form or an iova at or above 1<<47 (the 3-level walk cannot hold it) */
int dcpzc_lookup(const struct dcpzc_pt_ops *o, u64 l0pa, u64 iova, u64 *pte);

/* Leaves for `pages` consecutive 16 KiB pages, missing L1/L2 tables allocated. -1 with nothing
 * written (no pointer, no leaf) when iova or pa is not 16 KiB aligned, the range reaches 1<<47 (iova)
 * or 1<<44 (pa), pages is 0 or needs more than DCPZC_MAX_TABLES new tables, a page is already mapped,
 * a table entry is bad, or the pool runs out or returns a bad table page (zero, unaligned, >= 1<<44,
 * duplicate).
 * *tables_allocated (may be NULL) is the number of new tables on success. */
#define DCPZC_MAX_TABLES 16
int dcpzc_map_range(const struct dcpzc_pt_ops *o, u64 l0pa, u64 iova, u64 pa, u32 pages, bool uncachable,
                    u32 *tables_allocated);

/* True only if every page of the range is unmapped (a missing table counts as unmapped; a bad
 * table entry counts as not free) */
bool dcpzc_range_free(const struct dcpzc_pt_ops *o, u64 l0pa, u64 iova, u32 pages);

/* The leaves of `pages` consecutive 16 KiB pages from iova cleared, but only when every one of them is exactly
 * dcpzc_leaf(pa + i * 16 KiB, uncachable), i.e. a range this module mapped: -1 with nothing written when iova or pa
 * is not 16 KiB aligned, pages is 0, the range reaches 1<<47 (iova) or 1<<44 (pa), a table is missing or bad, or a
 * leaf differs. The tables stay (a later map of the same range reuses them). The caller flushes the DART's TLB. */
int dcpzc_unmap_range(const struct dcpzc_pt_ops *o, u64 l0pa, u64 iova, u64 pa, u32 pages, bool uncachable);

#endif
