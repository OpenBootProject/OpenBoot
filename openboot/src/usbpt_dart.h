/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Identity DART table for the passed-through xHCI (SID 1 of dart-usb1/2): the four-level T8110 table that maps IOVA == PA over the guest's
 * RAM window, minus the EL2-owned holes. TTBR -> L0 (IOVA[46:36]) -> L1 (IOVA[35:25]) -> L2 (IOVA[24:14]) -> 16 KiB leaf. The DART is 42 bits
 * wide (PARAMS3 VA_WIDTH 42), so the level above IOVA 36 is needed and TCR carries FOUR_LEVEL. The form follows Linux io-pgtable-dart.c
 * (dart_alloc_pgtable: 16K pages, 11 bits per level, ias 42 -> 3 levels + the table level) and apple-dart.c (four_level = ias > 36); it is not
 * yet exercised on hardware (first at Gate G1). Pure: no MMIO, no globals, no print. The table is held at EL2 for the guest's life. */

#ifndef USBPT_DART_H
#define USBPT_DART_H

#include "types.h"

#define USBPT_DART_PAGE 0x4000ULL
#define USBPT_DART_ENTRIES 2048u /* 11 bits per level: (pg_shift 14) - ilog2(sizeof(pte) 8) */
#define USBPT_DART_IDX_BITS 11
#define USBPT_DART_L2_SHIFT 14 /* index = (iova >> shift) & 0x7ff; Linux dart_get_index: level * 11 + 3 for levels 1, 2, 3 */
#define USBPT_DART_L1_SHIFT 25
#define USBPT_DART_L0_SHIFT 36
#define USBPT_DART_VA_BITS 42 /* PARAMS3 VA_WIDTH on the M5; IOVA bits above are not walked */
/* TCR of SID 1: apple-dart.c DART_T8110_TCR_TRANSLATE_ENABLE BIT(0) | DART_T8110_TCR_FOUR_LEVEL BIT(3); bypass bits clear */
#define USBPT_DART_TCR_TRANSLATE 0x1u
#define USBPT_DART_TCR_FOUR_LEVEL 0x8u
#define USBPT_DART_TCR (USBPT_DART_TCR_TRANSLATE | USBPT_DART_TCR_FOUR_LEVEL)
#define USBPT_DART_MAX_WINDOW (64ULL << 30)
#define USBPT_DART_MAX_HOLES 64

#define USBPT_DART_E_ALIGN -1
#define USBPT_DART_E_WINDOW -2
#define USBPT_DART_E_NO_PAGES -3
#define USBPT_DART_E_BUF -4
#define USBPT_DART_E_HOLES -5

struct usbpt_range {
    u64 base, size;
};

struct usbpt_dart_plan {
    u64 base, size;
    u32 l1_count; /* one per 64 GiB slice of IOVA the window touches (1 or 2) */
    u32 l2_count;
    u64 bytes; /* the L0 page, l1_count L1 pages and l2_count L2 pages */
    u32 mapped_pages, hole_pages;
};

/* T8110 leaf PTE: VALID, PADDR bits 37:10 of pa >> 4, subpage END 0xfff (the whole 16 KiB page), START 0 */
static inline u64 usbpt_dart_pte(u64 pa)
{
    return (0xfffULL << 40) | ((pa >> 4) & 0x3ffffffc00ULL) | 1;
}
/* L0 and L1 entry: a bare table pointer, VALID and PADDR only, as Linux io-pgtable-dart.c (dart_install_table) and iBoot's dart-dcp tables write it;
 * the subpage field belongs to leaves alone */
static inline u64 usbpt_dart_tbl(u64 pa)
{
    return ((pa >> 4) & 0x3ffffffc00ULL) | 1;
}

#define USBPT_DART_E_BUSY -6 /* the stream already has a table or is enabled: nothing is written */
#define USBPT_DART_OFF_TCR_BASE 0x1000 /* + 4 * sid */
#define USBPT_DART_OFF_TTBR_BASE 0x1400 /* + 4 * sid */
#define USBPT_DART_OFF_ENSTREAM_BASE 0xc00 /* + 4 * (sid / 32), set-only */
#define USBPT_DART_OFF_TLBCMD 0x80
#define USBPT_DART_TLB_FLUSH_SID(sid) (0x100u | (u32)(sid)) /* op FLUSH_SID (1) << 8 | stream */

/* One 32-bit register of a DART instance by offset (the caller adds the base; EL2 passes MMIO, the host test a fake register file) */
typedef u32 (*usbpt_dart_rd_fn)(void *ctx, u32 off);
typedef void (*usbpt_dart_wr_fn)(void *ctx, u32 off, u32 val);
/* true when the stream (sid < 16) has no table (TTBR valid bit clear) and is not enabled: what usbpt_dart_sid_install needs to write */
bool usbpt_dart_sid_free(usbpt_dart_rd_fn rd, void *ctx, u32 sid);
/* Puts the identity table on one stream of one DART instance that has none: TTBR valid bit clear and the stream not enabled, else USBPT_DART_E_BUSY
 * with nothing written (an existing entry is never modified). Writes TTBR, TCR, ENABLE_STREAMS and the flush-by-SID command; the caller waits for the
 * TLB command busy bit and calls usbpt_dart_sid_ok. */
int usbpt_dart_sid_install(usbpt_dart_rd_fn rd, usbpt_dart_wr_fn wr, void *ctx, u32 sid, u64 table_pa);
/* true when TCR and TTBR of the stream read back as installed */
bool usbpt_dart_sid_ok(usbpt_dart_rd_fn rd, void *ctx, u32 sid, u64 table_pa);

int usbpt_dart_plan(u64 win_base, u64 win_size, const struct usbpt_range *holes, u32 nholes, struct usbpt_dart_plan *out);
/* TTBR register value for the L0 page at pa: VALID BIT(0) | (pa >> 14) << 2 (apple-dart.c T8110: ttbr_shift 14, addr field shift 2) */
static inline u32 usbpt_dart_ttbr(u64 pa) { return (u32)(((pa >> 14) << 2) | 1); }

/* buf page 0 is the L0 (its entry for slice j is the L1 page 1 + j); L1 page j (j-th 64 GiB slice from the window base) is at
 * buf + (1 + j) * USBPT_DART_PAGE; L2 page k (k-th 32 MiB chunk from the window base) is at buf + (1 + l1_count + k) * USBPT_DART_PAGE.
 * TTBR points at buf_pa. No cache maintenance. */
int usbpt_dart_build(const struct usbpt_dart_plan *p, const struct usbpt_range *holes, u32 nholes, void *buf, u64 buf_size, u64 buf_pa);
/* the hardware walk by IOVA[41:14] on host pointers; IOVA bits 42 and up never translate; a table pointer outside [buf_pa, buf_pa + buf_size)
 * (or not page-aligned) fails */
bool usbpt_dart_walk(const void *buf, u64 buf_size, u64 buf_pa, u64 iova, u64 *pa);
/* leaves inside the ranges that map to themselves; 0 is the pass */
u32 usbpt_dart_mapped_in(const void *buf, u64 buf_size, u64 buf_pa, const struct usbpt_range *r, u32 n);
/* 0, or 1 + the index of the first s2_holes entry not inside the union of dart_holes (both rounded outward to 16 KiB) */
int usbpt_dart_holes_cover(const struct usbpt_range *s2_holes, u32 n_s2, const struct usbpt_range *dart_holes, u32 n_d);

#endif
