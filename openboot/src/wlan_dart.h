/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* dart-apcie0 tables of the N1 module's streams (WLAN_BOOT=1, wlan_boot.c): the same four-level T8110 form as usbpt_dart.h
 * (TTBR -> L0 IOVA[46:36] -> L1 IOVA[35:25] -> L2 IOVA[24:14] -> 16 KiB leaf), but over a list of (IOVA, PA, size) ranges instead of an
 * identity window: the module takes 40-bit device addresses (AirshipDK errata window_base_mask 0xffffffffff, run wlan2-b1), and all DRAM of
 * the M5 lies at and above 2^40. A range with `reserve` set gets its L1/L2 pages but no leaf: wlan_dart_leaves fills or clears it later
 * (the firmware blob, whose guest address is known only at the hand-over). Pure: no MMIO, no globals, no print. */
#ifndef WLAN_DART_H
#define WLAN_DART_H

#include "types.h"
#include "usbpt_dart.h"

struct wlan_dart_range {
    u64 iova, pa, size; /* 16 KiB aligned, size > 0 */
    bool reserve;       /* page tables only, no leaf */
};

#define WLAN_DART_E_ALIGN -1 /* a range not 16 KiB aligned, empty, or beyond the 42-bit IOVA space */
#define WLAN_DART_E_ORDER -2 /* ranges not sorted by IOVA or overlapping */
#define WLAN_DART_E_BUF   -3 /* the buffer is smaller than the plan or not 16 KiB aligned */
#define WLAN_DART_E_WALK  -4 /* wlan_dart_leaves: an IOVA without an L2 page */

/* Pages the table needs: one L0, one L1 per 64 GiB IOVA slice touched, one L2 per 32 MiB IOVA chunk touched. 0 on error. */
u64 wlan_dart_bytes(const struct wlan_dart_range *r, u32 n, int *err);

/* Builds the table at buf (its address as the DART sees it: buf_pa). Page 0 is the L0 (TTBR = usbpt_dart_ttbr(buf_pa)); L1 and L2 pages follow
 * in the order the ranges first touch them. The whole plan is zeroed first. No cache maintenance. */
int wlan_dart_build(const struct wlan_dart_range *r, u32 n, void *buf, u64 buf_size, u64 buf_pa);

/* Sets (pa != ~0) or clears (pa == ~0) the leaves of [iova, iova + size) in a built table: leaf k = pa + k * 16 KiB. Returns the number of
 * leaves written, or WLAN_DART_E_ALIGN / WLAN_DART_E_WALK with nothing written. */
int wlan_dart_leaves(void *buf, u64 buf_size, u64 buf_pa, u64 iova, u64 pa, u64 size);

/* The table page that holds iova's entry at level 0 (the L0 page, buf itself), 1 (its L1) or 2 (the L2 page covering the 32 MiB around iova) in a
 * built table; NULL when a level above is missing, points outside [buf_pa, buf_pa + buf_size) or is not page aligned. Read-only: the diagnostics
 * (wlan_boot_poll) checksum these pages. */
void *wlan_dart_page(void *buf, u64 buf_size, u64 buf_pa, u64 iova, int level);

/* The catch-all (WLAN_S3_TRAP=1, a diagnostic build): after wlan_dart_build, every IOVA page of the table that has no leaf is mapped to a scratch page that EL2 holds and
 * fills with a marker, so a DMA to an address the plan does not name lands there instead of at the root complex. [0, WLAN_DART_TRAP_LOW) is covered page by page and
 * every page of it maps to `low_pa`; with `whole` the rest of the 2^WLAN_DART_TRAP_VA_BITS space is covered too, at L2/L1/L0 granularity, all of it mapped to
 * `far_pa`: the L1 entries without an L2 page point at ONE scratch L2 page whose entries all hold `far_pa`, and the L0 entries without an L1 page point at ONE
 * scratch L1 page whose entries all point at that L2 page. Entries that are already valid are never changed, so every mapping of the plan (and the reserved
 * ranges' leaves wlan_dart_leaves fills later: they are scratch leaves until then, replaced one by one) is as without the trap. */
#define WLAN_DART_TRAP_LOW (1ULL << 30)
#define WLAN_DART_TRAP_VA_BITS 40
/* table pages wlan_dart_trap appends at most: the L1 of the first slice, one L2 per 32 MiB of [0, 1 GiB), the shared scratch L2 and L1 */
#define WLAN_DART_TRAP_PAGES (1u + (u32)(WLAN_DART_TRAP_LOW >> USBPT_DART_L1_SHIFT) + 2u)

struct wlan_dart_trap {
    u64 low_pa, far_pa; /* the two scratch data pages, 16 KiB aligned */
    bool whole;         /* cover [WLAN_DART_TRAP_LOW, 2^WLAN_DART_TRAP_VA_BITS) too */
};

/* Adds the catch-all to the table wlan_dart_build made in buf: `*used` is the bytes of the plan on entry (wlan_dart_bytes) and the bytes in use on return; the new
 * table pages are taken after it and zeroed. 0, WLAN_DART_E_ALIGN (a scratch page not 16 KiB aligned), WLAN_DART_E_BUF (not enough room in buf_size: nothing is
 * guaranteed about the table then) or WLAN_DART_E_WALK (an entry of the plan points outside the buffer). No cache maintenance. */
int wlan_dart_trap(void *buf, u64 buf_size, u64 buf_pa, u64 *used, const struct wlan_dart_trap *t);

/* The zero alias (WLAN_S3_ZALIAS=1, bt9, a diagnostic build): after wlan_dart_build, every 16 KiB page of [iova, iova + size) without a leaf maps to `pa` (one shared
 * page). iova and size are 32 MiB aligned and lie in L0 slice 0, whose L1 the plan already has. A missing L2 page is taken from the buffer at *used and filled
 * with pte(pa). Valid entries are never changed. 0, WLAN_DART_E_ALIGN, WLAN_DART_E_BUF or WLAN_DART_E_WALK. No cache maintenance. */
int wlan_dart_alias(void *buf, u64 buf_size, u64 buf_pa, u64 *used, u64 iova, u64 size, u64 pa);

#endif
