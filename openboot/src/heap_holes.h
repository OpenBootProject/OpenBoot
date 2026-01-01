/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Address ranges the heap must never hand out. */

#ifndef HEAP_HOLES_H
#define HEAP_HOLES_H

#include "dbg/dbg_region.h"
#include "lifeline.h"
#include "ob_layout.h"
#include "types.h"
#include "uefi_launch.h"

/* The end of DRAM of this boot (ob_layout, from /chosen dram-base + dram-size; the same number as EL2_S2_DRAM_END). */
#define UEFI_RAM_END ((unsigned long long)ob_layout.dram_end)

/* The heap never allocates in the window of a launch at this base. */
static inline bool heap_holes_cover(u64 fd_base)
{
    return fd_base == UEFI_FD_BASE_LEGACY || fd_base == OB_FD_BASE;
}

/*
 * Move a block start past every hole it collides with and align the result up to
 * `align` (a power of two). The lifeline region must survive every allocation this
 * boot makes (and the UEFI launch), so a hung boot's log is still there after a reset;
 * the DBG region holds all debug-core state. m1n1 stages the FD before the chainload, so no
 * allocation of this boot may land in the UEFI window: the holes are the legacy window and
 * everything from the default FD base to the end of DRAM (the window of the default base is
 * the RAM up to the first coprocessor carveout, so the heap has no use for any of it). An FD
 * staged at another base is not covered; el2_clear_of_window refuses the launch if the heap
 * has reached it.
 */
static inline uintptr_t heap_holes_skip(uintptr_t block, size_t size, size_t align)
{
    /* not static: the regions are derived at the start of the boot (ob_layout.h), not constants */
    const struct {
        u64 base, size;
    } holes[] = {
        {DBG_REGION_BASE, DBG_REGION_SIZE},
        {LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE},
        {UEFI_FD_BASE_LEGACY, UEFI_WINDOW_SIZE},
        {OB_FD_BASE, UEFI_RAM_END > OB_FD_BASE ? UEFI_RAM_END - OB_FD_BASE : 0},
    };
    bool moved;

    do {
        moved = false;
        for (size_t i = 0; i < sizeof holes / sizeof holes[0]; i++) {
            if (dbg_ranges_overlap(block, size, holes[i].base, holes[i].size)) {
                block = (holes[i].base + holes[i].size + align - 1) & ~(align - 1);
                moved = true;
            }
        }
    } while (moved);

    return block;
}

/* Where, from `block` on, the next byte outside every hole is. */
static inline uintptr_t heap_holes_next_live(uintptr_t block)
{
    return heap_holes_skip(block, 1, 1);
}

/*
 * Does the live heap overlap [rbase, rbase+rsize)? The heap is the range [base, end) minus the holes: heapblock skips them, so a heap that grew
 * past the DBG region is not inside it. dbg_prepare asked this of the contiguous range and refused to start the debug core when a block taken
 * early (the exec pool) had been moved past the region (hardware run xn2-a-default-1/-2: no KIS node).
 */
static inline bool heap_holes_overlaps(u64 heap_base, u64 heap_end, u64 rbase, u64 rsize)
{
    u64 lo = heap_base > rbase ? heap_base : rbase, hi = heap_end < rbase + rsize ? heap_end : rbase + rsize;

    while (lo < hi) {
        u64 live = heap_holes_next_live(lo);

        if (live == lo)
            return true;
        lo = live;
    }
    return false;
}

#endif
