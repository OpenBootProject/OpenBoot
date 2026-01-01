/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* `monitor rsmdart` (RSM_DART_TEST=1 builds): a test path that maps dart-rsm (dart,t8110, AP physical 0x2889A0000) so the native TADFU device's DMA to the header's Base
 * (an IOVA) lands in a buffer EL2 owns. Pure: the table builder, the register values and the register
 * sequences over rd/wr callbacks (the handler passes guarded MMIO, the host test a fake register file). No globals, no MMIO of its own.
 * Register layout (verified, native-tadfu.md "dart-rsm programming"): m1n1-reference proxyclient/m1n1/hw/dart8110.py (ERROR 0x100, ERROR_ADDR 0x170/0x174, PROTECT 0x200,
 * TCR 0x1000, TTBR 0x1400), m1n1-reference src/dart.c and openboot/src/dart.c (TLB_CMD 0x80, ENABLE_STREAMS 0xc00, DISABLE_STREAMS 0xc20, TTBR VALID bit 0, addr field
 * bits 29:2 = pa >> 14), Linux apple-dart.c (FOUR_LEVEL bit 3), openboot/src/usbpt_dart.h (the PTE and table builders reused here, hardware-proven on the USB DARTs). */

#ifndef DBG_RSMDART_H
#define DBG_RSMDART_H

#include "types.h"
#include "usbpt_dart.h"

#define RSMDART_BASE 0x2889A0000ULL /* ADT arm-io/dart-rsm reg 0x889a0000 + 0x200000000, len 0xC000 */
#define RSMDART_PAGE USBPT_DART_PAGE
#define RSMDART_L2_SPAN (1ULL << 25) /* one L2 page maps 2048 pages */
#define RSMDART_L1_SPAN (1ULL << 36) /* one L1 page (one L0 entry) covers 2048 L2 pages = 64 GiB */
#define RSMDART_MAX_LEN (64ULL << 20) /* the longest mapping one `map` builds: 4096 leaf entries (32 KiB of L2) */
#define RSMDART_L2_MAX 3 /* 64 MiB that does not start on a 32 MiB boundary touches three L2 pages (aligned: two) */
#define RSMDART_TBL_PAGES (2 + RSMDART_L2_MAX) /* L0, L1, then up to RSMDART_L2_MAX L2 pages: the table area the DBG region reserves (80 KiB) */
#define RSMDART_MAX_SID 16 /* the ADT names sid 0 and sid-count 1 for dart-rsm; diag and `map all` look at all 16 TCR/TTBR words (the register file has 16 per DART class) */

#define RSMDART_OFF_PARAMS3 0x08
#define RSMDART_OFF_PARAMS4 0x0c
#define RSMDART_OFF_TLB_CMD 0x80
#define RSMDART_TLB_BUSY 0x80000000u
#define RSMDART_OFF_ERROR 0x100
#define RSMDART_OFF_ERROR_ADDR_LO 0x170
#define RSMDART_OFF_ERROR_ADDR_HI 0x174
#define RSMDART_OFF_ERROR_MASK 0x104 /* m1n1 ERROR_DISABLE, Linux ERROR_MASK: error classes in the ERROR bit layout; Linux writes 0 after reset */
#define RSMDART_OFF_DIAG_LOCK 0x210 /* m1n1 DIAG_LOCK: bit 1 LOCK_ON_ERR, bit 0 LOCK */
#define RSMDART_OFF_PROTECT 0x200 /* bit 0: TTBR/TCR protected, writes to them are ignored */
#define RSMDART_OFF_REC 0x8004 /* the USB DARTs of this SoC keep a fault record here (flags, IOVA lo/hi at 0x8008/0x800c); not in m1n1 or Linux, unverified for dart-rsm */
#define RSMDART_OFF_ENABLE 0xc00 /* + 4 * (sid / 32), set only */
#define RSMDART_OFF_DISABLE 0xc20 /* + 4 * (sid / 32), clear only */
#define RSMDART_OFF_TCR 0x1000 /* + 4 * sid */
#define RSMDART_OFF_TTBR 0x1400 /* + 4 * sid */
#define RSMDART_TCR_BYPASS (BIT(1) | BIT(2)) /* BYPASS_DART | BYPASS_DAPF: dart.c dart_t8110.tcr_disabled */

#define RSMDART_E_ARG -1 /* alignment, zero length, sid, a second sid before `off` */
#define RSMDART_E_RANGE -2 /* IOVA outside 42 bits, longer than RSMDART_MAX_LEN, or the range crosses a 64 GiB L1 span */

#define RSMDART_E_FAULT -3 /* a register access faulted */
#define RSMDART_E_TLB -4 /* the TLB command stayed busy */
#define RSMDART_E_READBACK -5 /* TCR or TTBR did not read back as written (PROTECT set?) */

/* One 32-bit register of the DART by offset; nonzero means the access faulted. */
typedef int (*dbg_rsmdart_rd)(void *ctx, u32 off, u32 *val);
typedef int (*dbg_rsmdart_wr)(void *ctx, u32 off, u32 val);

/* The originals of one stream, kept by the first `map` or `bypass` on it (one entry per sid, the handler keeps RSMDART_MAX_SID); `off` writes them back. */
struct dbg_rsmdart_saved {
    u32 valid, sid, tcr, ttbr, enable_bit; /* enable_bit: 1 when the stream was already enabled */
};

/* TTBR value for the L0 page at tbl_pa, TCR translate value (TRANSLATE | FOUR_LEVEL: the DART is 42 bits wide) */
static inline u32 dbg_rsmdart_ttbr(u64 tbl_pa) { return usbpt_dart_ttbr(tbl_pa); }
static inline u32 dbg_rsmdart_tcr_translate(void) { return USBPT_DART_TCR; }

/* The 16 KiB pages the tables of a mapping use: L0, L1 and one L2 page per 32 MiB span the range touches (2 + 1 .. RSMDART_L2_MAX). 0 for a range build refuses with
 * RSMDART_E_RANGE (len 0 or over RSMDART_MAX_LEN, past 42 bits, or across a 64 GiB L1 span). Alignment is not looked at. */
u32 dbg_rsmdart_tbl_pages(u64 iova, u64 len);

/* Zeroes the RSMDART_TBL_PAGES 16 KiB pages at tbl (L0, L1, then the L2 pages in IOVA order, 16 KiB aligned, physical address tbl_pa) and maps len bytes at pa to iova,
 * 16 KiB pages: iova, pa and len are 16 KiB aligned, 0 < len <= RSMDART_MAX_LEN, iova < 2^42 and the range inside one 64 GiB L1 span. 0, or RSMDART_E_ARG /
 * RSMDART_E_RANGE with the tables untouched. The leaf and table entries are usbpt_dart_pte and usbpt_dart_tbl. */
int dbg_rsmdart_build(void *tbl, u64 tbl_pa, u64 iova, u64 pa, u64 len);

/* True when [addr, addr + len) lies inside [base, base + size), without overflow. The static target buffer and the tables sit in the DBG region, which dbg_dram_clamp excludes (the
 * debug core's own hole), so the commands test the buffer with this and everything else with the DRAM predicate. */
bool dbg_rsmdart_in_window(u64 base, u64 size, u64 addr, u64 len);

/* The IOVA of the record at 0x8004 (words at 0x8008 lo, 0x800c hi: dart-usb r6 showed flags 0x00021241 at 0x8004 with the guest's IOVA 0x10b661d5000 there), and whether it is inside
 * dart-rsm's aperture [2^40, 2^42) (the stale record read before the push, 0x3cdff0d4893, is inside it too: compare a before and an after read). The flag word's bit layout is not in m1n1 or Linux: it is printed raw. */
static inline u64 dbg_rsmdart_rec_iova(u32 lo, u32 hi) { return ((u64)hi << 32) | lo; }
static inline bool dbg_rsmdart_rec_in_aperture(u64 iova) { return iova >= (1ULL << 40) && iova < (1ULL << 42); }

/* Saves the originals once, then: tcr == translate: TTBR = ttbr_val (VALID | table), TCR, enable the stream, flush the stream's TLB, wait for the command, read TCR and
 * TTBR back. tcr == bypass: TTBR is left alone. A second program of the same sid keeps the first originals (st is that sid's entry). */
int dbg_rsmdart_program(dbg_rsmdart_rd rd, dbg_rsmdart_wr wr, void *ctx, struct dbg_rsmdart_saved *st, u32 sid, u32 tcr, u32 ttbr_val, bool set_ttbr);

/* Writes the saved TCR and TTBR back, disables the stream again if it was off, flushes the TLB; clears st. RSMDART_E_ARG when nothing is saved. */
int dbg_rsmdart_restore(dbg_rsmdart_rd rd, dbg_rsmdart_wr wr, void *ctx, struct dbg_rsmdart_saved *st);

/* The native TADFU doorbell block (the RSM header, AP physical 0x288825000; register r at + 4 * r; native-tadfu.md 8.12-8.15): what the host lists as the device's TADFU
 * payload window (capacity, transfer size, base IOVA). The words are offsets from RSMDART_HDR_BASE. */
#define RSMDART_HDR_BASE 0x288825000ULL
#define RSMDART_HDR_MAGIC 0x400 /* reg 0x100: "aDFU", written last of the block, it is the listing gate */
#define RSMDART_HDR_VERSION 0x404 /* reg 0x101 */
#define RSMDART_HDR_CAPACITY 0x408 /* reg 0x102: Payload_Capacity, 32 bits */
#define RSMDART_HDR_TRANSFER 0x40C /* reg 0x103: Transfer_Size */
#define RSMDART_HDR_BASE_LO 0x410 /* reg 0x104/0x105: Payload base (the IOVA) */
#define RSMDART_HDR_BASE_HI 0x414
#define RSMDART_HDR_DOORBELL 0x800 /* reg 0x200: 1 = ring set up, 3 = armed + ring (rsm-wake-6/7, the doorbell write after the tag) */
#define RSMDART_HDR_VERSION_VAL 0x00010001u
#define RSMDART_HDR_MAGIC_VAL 0x61444655u /* "aDFU", dbg_sideload.h DBG_SIDELOAD_MAGIC */
#define RSMDART_HDR_RING 1u
#define RSMDART_HDR_ARM 3u

/* The header writes of `rsmdart publish`, in order: 0x800 = 1, 0x404 = 0x10001, 0x408 = capacity, 0x40C = transfer, 0x410/0x414 = iova lo/hi, 0x400 = aDFU (last of the block),
 * 0x800 = 3 (the doorbell). wr takes an offset from RSMDART_HDR_BASE. RSMDART_E_ARG (nothing written) for an iova that is not 16 KiB aligned or not below 2^42, a zero capacity or
 * a zero transfer; RSMDART_E_FAULT at the first write that faults (the later ones are not made). */
int dbg_rsmdart_publish(dbg_rsmdart_wr wr, void *ctx, u64 iova, u32 capacity, u32 transfer);

/* `rsmdart: ` lines: PARAMS3 (with the decoded VA width) and 4, PROTECT, DIAG_LOCK, ERROR, ERROR_DISABLE, ERROR_ADDR hi:lo, the ENABLE_STREAMS word, the other registers the error handlers of m1n1 and Linux touch
 * (0x160, 0x164, 0x178, 0x180..0x18c, 0x1a0..0x1bc, 0x1c0..0x1dc), the five words 0x8004..0x8014 (the USB DARTs' fault record), TCR and TTBR of sid 0..15, and the saved originals of every
 * sid in st (an array of RSMDART_MAX_SID, or NULL). Reads only.
 * A faulting read prints `<fault>` for that word. The text ends in a newline even when cut. Returns the length. */
size_t dbg_rsmdart_format_diag(dbg_rsmdart_rd rd, void *ctx, const struct dbg_rsmdart_saved *st, char *buf, size_t cap);

#endif
