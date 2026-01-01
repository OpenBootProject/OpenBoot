// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "dbg_test.h"
#include "heap_holes.h"

/* both fixed regions lie inside the legacy window row, so a block that collides with one moves to the end of the window */
TEST(heap_skips_dbg_region) { CHECK_EQ(heap_holes_skip(DBG_REGION_BASE - 0x1000, 0x2000, 64), UEFI_FD_BASE_LEGACY + UEFI_WINDOW_SIZE); }

TEST(heap_skips_lifeline) { CHECK_EQ(heap_holes_skip(LIFELINE_REGION_BASE + 0x8000, 0x40, 64), UEFI_FD_BASE_LEGACY + UEFI_WINDOW_SIZE); }

TEST(heap_untouched_below) { CHECK_EQ(heap_holes_skip(0x10000000000ULL, 0x4000, 64), 0x10000000000ULL); }

/* the end of the legacy window is 1 MiB aligned already; a coarser request must still come back aligned */
TEST(heap_alignment_kept) { CHECK_EQ(heap_holes_skip(LIFELINE_REGION_BASE + 0x8000, 0x40, 0x100000), 0x10060000000ULL); }

TEST(heap_skips_uefi_window) {
    /* A block that would start inside the UEFI window moves past its end. */
    CHECK_EQ(heap_holes_skip(UEFI_FD_BASE_LEGACY + 0x1000, 0x2000, 64), UEFI_FD_BASE_LEGACY + UEFI_WINDOW_SIZE);
}

/* The window of the default base is everything up to the coprocessor carveouts; the heap keeps out of all of it. */
TEST(heap_skips_the_default_window) {
    CHECK_EQ(heap_holes_skip(UEFI_FD_BASE_DEFAULT + 0x1000, 0x2000, 64), UEFI_RAM_END);
    CHECK_EQ(heap_holes_skip(UEFI_FD_BASE_DEFAULT - 0x1000, 0x2000, 64), UEFI_RAM_END);
    CHECK_EQ(heap_holes_skip(UEFI_FD_BASE_DEFAULT - 0x2000, 0x1000, 64), UEFI_FD_BASE_DEFAULT - 0x2000);
    CHECK(heap_holes_cover(UEFI_FD_BASE_DEFAULT) && heap_holes_cover(UEFI_FD_BASE_LEGACY) && !heap_holes_cover(0x10300000000ULL));
}

/*
 * The default window must sit clear of the fixed regions (the legacy window holds them: test_region.c) and of m1n1's heap, which m1n1 owns while it
 * stages the FD (the first base, 0x10008000000, was inside it and killed the proxy). The literals are
 * the values read on the M5:
 * m1n1 heap limit, top of RAM, framebuffer.
 */
TEST(uefi_window_clear_of_fixed_ranges) {
    u64 end = UEFI_FD_BASE_LEGACY + UEFI_WINDOW_SIZE;

    CHECK(UEFI_FD_BASE_LEGACY >= 0x10010f90000ULL);
    CHECK(end <= 0x10bc8a00000ULL);
    CHECK(end <= 0x10bd15f4000ULL);
    CHECK(!dbg_ranges_overlap(UEFI_FD_BASE_DEFAULT, 0x10b68a00000ULL - UEFI_FD_BASE_DEFAULT, DBG_REGION_BASE, DBG_REGION_SIZE));
    CHECK(UEFI_FD_BASE_DEFAULT >= 0x10010f90000ULL);
}

/* a block ending exactly at the start of the legacy window does not collide */
TEST(heap_overlap_uses_region_predicate) {
    CHECK_EQ(heap_holes_skip(UEFI_FD_BASE_LEGACY - 0x1000, 0x1000, 64), UEFI_FD_BASE_LEGACY - 0x1000);
}

/*
 * dbg_prepare asks whether the heap overlaps the DBG region. The heap is [base, end) minus the holes (heapblock skips them), so a heap that
 * grew past the region is not overlapping it. Hardware run xn2-a-default-1/-2 (main, where the region lay below the legacy window): a 16 MiB
 * block taken at mmu_init moved the heap past the region, the old contiguous-range check said "overlaps the heap, not started" and no KIS node
 * came up. Here the region lies inside the legacy window (cfb5d9b), so the heap that grew past it grew past the window.
 */
TEST(heap_over_the_dbg_hole_does_not_overlap_it) {
    u64 base = UEFI_FD_BASE_LEGACY - 0x1000000, end = UEFI_FD_BASE_LEGACY + UEFI_WINDOW_SIZE + 0x1000000;

    CHECK(dbg_ranges_overlap(base, end - base, DBG_REGION_BASE, DBG_REGION_SIZE)); /* the contiguous range does */
    CHECK(!heap_holes_overlaps(base, end, DBG_REGION_BASE, DBG_REGION_SIZE));
    CHECK(!heap_holes_overlaps(base, DBG_REGION_BASE, DBG_REGION_BASE, DBG_REGION_SIZE));
}

TEST(heap_overlap_still_found_outside_the_holes) {
    u64 below = UEFI_FD_BASE_LEGACY - 0x1000000;

    /* a range of a live heap that is not a hole: the heap does overlap it */
    CHECK(heap_holes_overlaps(below, below + 0x100000, below + 0x80000, 0x1000));
    /* a range wholly inside a hole, entered from below, is not */
    CHECK(!heap_holes_overlaps(below, DBG_REGION_BASE + 0x10000, DBG_REGION_BASE + 0x1000, 0x1000));
    /* the part of the DBG region the heap would reach if it were not skipped is the heap's own end: a heap ending inside the region is fine */
    CHECK(!heap_holes_overlaps(below, DBG_REGION_BASE + 0x2000, DBG_REGION_BASE, DBG_REGION_SIZE));
    /* a range that straddles the edge of a hole and is partly live heap overlaps */
    CHECK(heap_holes_overlaps(below, UEFI_FD_BASE_LEGACY + 0x10000, UEFI_FD_BASE_LEGACY - 0x2000, 0x4000));
}
