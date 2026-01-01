/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Pure planner for the iBoot gfx-* DRAM regions of the Apple GPU (design 8.4). No MMIO, no globals, no memory functions, no print.
 * Input: the regions the ADT publishes (enum agx_region order 0..7) and the busy ranges (UEFI window, EL2 heap, stage-2 pool,
 * framebuffer; the names are the owners). Output: the list for the EFI memory map as EfiReservedMemoryType, or a named error.
 * The ADT property names and the values below are [PROVEN] (recon-el2-gpu.md:38 ioreg:12247-12307; HWQ-A9 on the 2026-11-04 runtime
 * ADT, hw-queue.md:2323). The alignment rule (16 KiB) is design 8.4 and (the
 * AGX page, agx_rtkit.h BUF_PAGE). */

#ifndef AGX_RESERVE_H
#define AGX_RESERVE_H

#include "types.h"

struct agx_range {
    u64 base, size;
    const char *name;
};

#define AGX_RSV_DRAM_REGIONS 8 /* enum agx_region 0..7; rtkit-private-vm (8) is a VA and never reserved */
/* AGX_GUEST (task H gap 12): room for one more DRAM region, EL2-side only, planner index 8 = gfx1-data-shared-ro (0x10002670000 on the M5 Pro ADT; not in
 * the 8 _DSM pairs of the record, whose order the driver's enum agx_region fixes). agx_plan_reserve_n takes the count; agx_plan_reserve is n = 8. */
#define AGX_RSV_MAX_REGIONS 9
#define AGX_RSV_OK 0
#define AGX_RSV_ALIGN (-1)   /* base or size not a 16 KiB multiple */
#define AGX_RSV_OVERLAP (-2) /* overlaps a busy range or another region */
#define AGX_RSV_RANGE (-3)   /* base + size wraps past 2^64, or a NULL array with a nonzero count (Ruling, T20 review I-1) */
#define AGX_RSV_PAGE 0x4000ull

struct agx_rsv_plan {
    struct agx_range out[AGX_RSV_MAX_REGIONS];
    u32 n;
    const char *bad_region, *bad_owner;
    int err; /* AGX_RSV_*: what agx_plan_reserve returned, for agx_rsv_describe */
};

/* regions[i].size == 0 = absent (skipped, base ignored). busy entries with size 0 are skipped. Touching ranges do not overlap.
 * On any error p->n == 0 (no partial list). The names are borrowed pointers, not copied. */
int agx_plan_reserve(const struct agx_range regions[AGX_RSV_DRAM_REGIONS], const struct agx_range *busy, u32 nbusy,
                     struct agx_rsv_plan *p);
/* The same over n regions (n <= AGX_RSV_MAX_REGIONS, else AGX_RSV_RANGE with no region named). The order of the checks and the errors are those of agx_plan_reserve. */
int agx_plan_reserve_n(const struct agx_range *regions, u32 n, const struct agx_range *busy, u32 nbusy, struct agx_rsv_plan *p);
/* "agx: region <name> overlaps <owner>", "agx: region <name> misaligned", "agx: region <name> wraps" (a wrapping busy range:
 * "agx: busy <owner> wraps"). Returns bytes written (no NUL counted, always NUL-terminated, truncated to cap-1), 0 when p has no error. */
u32 agx_rsv_describe(const struct agx_rsv_plan *p, char *buf, u32 cap);

/* The launch-time check of AGX_GUEST's persistent pool (F-4 of the write-path review): the pool [base, base+size) must not intersect any of the n ranges (the ADT gfx regions, the zero-copy display buffer, the
 * EL2-owned ranges). Returns 0 when it intersects none (a zero-size pool or zero-size ranges intersect nothing, touching is not an intersection), -1 with *owner = the first range's name (never NULL) when it does,
 * -2 when the pool or a range wraps past 2^64 (*owner names the range, or "pool"). Pure. */
#define AGX_POOL_OK 0
#define AGX_POOL_OVERLAP (-1)
#define AGX_POOL_WRAP (-2)
int agx_pool_check(u64 base, u64 size, const struct agx_range *others, u32 n, const char **owner);

#endif
