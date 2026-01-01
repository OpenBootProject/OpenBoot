/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The layout of the held block and the IOVA plans of the N1 module's two streams (WLAN_BOOT=1, wlan_boot.c), pure so a host test can build the
 * very tables the image builds (tests/dbg_host/test_wlan_dart.c). `held` is the block's address as the table builders see it: HP(0) in the
 * image, 0 when only the sizes are wanted (wlan_dart_bytes looks at the 16 KiB alignment of the offsets besides the IOVAs). */
#ifndef WLAN_PLAN_H
#define WLAN_PLAN_H

#include "wlan_boot.h"
#include "wlan_dart.h"

/* the held block (offsets) and the IOVAs the module sees it at */
#define H_CTL_TBL 0x0000000ull /* stream 1 table, at most 0x10000 */
#define H_IMG_TBL 0x0010000ull /* the 0x20-byte image table */
#define H_CTL_MSI 0x0014000ull /* the control function's MSI lands here: a DMA write into RAM, it raises nothing */
#define H_WC 0x0100000ull      /* the Bluetooth memswap working copy (mswb, 0x180000 in 27.0.1) */
#define H_WC_MAX 0x200000u
#define H_SEC 0x0400000ull /* the secondary (memswap) memory the `2ftb` header describes (extent 0xae3c00 in 27.0.1) */
#define H_SEC_MAX 0xc00000u
#define H_BT_TBL 0x1000000ull /* stream 3 table */
#define IO_BLOB 0x40000000ull
#define IO_BLOB_MAX 0x1ff0000ull
#define IO_SEC 0x42000000ull
#define IO_IMG_TBL 0x43000000ull
#define IO_IMG_SIZE 0x8000u /* the image table's page and the MSI page after it */
#define IO_CTL_MSI 0x43004000ull
#define IO_WC 0x44000000ull
/* WLAN_FN1 (wifi1): the Wi-Fi function's memswap working copy (msww, 0x200000 in 27.0.1). Its pages follow the stream table in the held block (the offset is
 * the held size without it, wlan_boot_reserve), so the layout above and the table of a build without the flag stay as they are. */
#define IO_WWC 0x44200000ull
#define H_WWC_MAX 0x200000u
_Static_assert(IO_WWC == IO_WC + H_WC_MAX && IO_WWC + H_WWC_MAX <= WLAN_BOOT_IOVA_RSVD + WLAN_BOOT_IOVA_RSVD_SIZE && IO_BLOB >= WLAN_BOOT_IOVA_RSVD, "reserved IOVA range");

_Static_assert(H_CTL_MSI == H_IMG_TBL + 0x4000 && IO_CTL_MSI == IO_IMG_TBL + 0x4000 && IO_IMG_SIZE == 0x8000 && H_IMG_TBL + IO_IMG_SIZE <= H_WC &&
                   H_WC + H_WC_MAX <= H_SEC && H_SEC + H_SEC_MAX <= H_BT_TBL,
               "held block layout");

#define WLAN_PLAN_CTL_N 3u
#define WLAN_PLAN_BT_MAX 6u

/* stream 1 (control): the firmware blob (leaves at the hand-over), the secondary memory, the image table and the MSI page */
static inline u32 wlan_plan_ctl(struct wlan_dart_range r[WLAN_PLAN_CTL_N], u64 held)
{
    r[0] = (struct wlan_dart_range){IO_BLOB, 0, IO_BLOB_MAX, true};
    r[1] = (struct wlan_dart_range){IO_SEC, held + H_SEC, H_SEC_MAX, false};
    r[2] = (struct wlan_dart_range){IO_IMG_TBL, held + H_IMG_TBL, IO_IMG_SIZE, false};
    return WLAN_PLAN_CTL_N;
}

/* stream 3 (Bluetooth): the working copy and the guest's RAM window at IOVA = PA - WLAN_BOOT_DMA_OFFSET. `super` (WLAN_S3_SUPER=1) also maps what stream 1
 * maps, exactly as wlan_plan_ctl does (the blob's leaves are filled at the hand-over), which is how the EL2 probe's single table served every stream. In
 * IOVA order. Returns the number of ranges. */
static inline u32 wlan_plan_bt(struct wlan_dart_range r[WLAN_PLAN_BT_MAX], u64 held, u64 win_base, u64 win_size, bool super)
{
    u32 n = 0;

    if (super) {
        r[n++] = (struct wlan_dart_range){IO_BLOB, 0, IO_BLOB_MAX, true};
        r[n++] = (struct wlan_dart_range){IO_SEC, held + H_SEC, H_SEC_MAX, false};
        r[n++] = (struct wlan_dart_range){IO_IMG_TBL, held + H_IMG_TBL, IO_IMG_SIZE, false};
    }
    r[n++] = (struct wlan_dart_range){IO_WC, held + H_WC, H_WC_MAX, false};
    r[n++] = (struct wlan_dart_range){win_base - WLAN_BOOT_DMA_OFFSET, win_base, win_size, false};
    return n;
}

/* WLAN_FN1: the Wi-Fi working copy joins the plan (one table serves stream 2, Wi-Fi, and stream 3, Bluetooth: both functions reach both working copies and the
 * guest's window). It goes in front of the window, which is the last range: IOVA order. Returns the new number of ranges. */
static inline u32 wlan_plan_fn1(struct wlan_dart_range r[WLAN_PLAN_BT_MAX], u32 n, u64 wwc_pa)
{
    r[n] = r[n - 1];
    r[n - 1] = (struct wlan_dart_range){IO_WWC, wwc_pa, H_WWC_MAX, false};
    return n + 1;
}

/* ---- WLAN_S3_TRAP=1 (a diagnostic build, on top of WLAN_S3_SUPER): the catch-all of stream 3 (wlan_dart.h, wlan_dart_trap) ----
 * The table gets WLAN_DART_TRAP_PAGES more pages (the upper bound of what wlan_dart_trap takes), and two scratch data pages follow it in the held block, which the
 * guest never sees: class 0 behind every unmapped page of [0, 1 GiB), class 1 behind everything else of the module's 40-bit space. EL2 fills them with a marker
 * and the diagnostics poll compares them with it: a DMA write that reaches one of them changes it (the in-page offset is IOVA[13:0] of the access, the class says
 * where it was). A DMA read of a scratch page returns the marker and leaves no trace: it shows only as the abort that does not come. */
#define WLAN_TRAP_CLASSES 2u
#define WLAN_TRAP_WORDS (USBPT_DART_PAGE / 4)
#define WLAN_PLAN_BLOCK (2ULL << 20)

/* the stream 3 table's buffer size: the plan's bytes (wlan_dart_bytes) plus the catch-all's room */
static inline u64 wlan_plan_bt_bytes(u64 plan_bytes, bool trap)
{
    return plan_bytes + (trap ? (u64)WLAN_DART_TRAP_PAGES * USBPT_DART_PAGE : 0);
}

/* the held block's size: the stream 3 table (bt_bytes as wlan_plan_bt_bytes) and the scratch pages after it, rounded up to the allocation block */
static inline u64 wlan_plan_held_size(u64 bt_bytes, bool trap)
{
    return (H_BT_TBL + bt_bytes + (trap ? WLAN_TRAP_CLASSES * USBPT_DART_PAGE : 0) + WLAN_PLAN_BLOCK - 1) & ~(WLAN_PLAN_BLOCK - 1);
}

/* offset of scratch page `cls` in the held block */
static inline u64 wlan_plan_scratch_off(u64 bt_bytes, u32 cls)
{
    return H_BT_TBL + bt_bytes + (u64)cls * USBPT_DART_PAGE;
}

/* the marker: word i of scratch page `cls` is 0xc0de0000 | cls << 12 | i, so any word a device writes differs unless it writes exactly this value, and a stray write
 * of zeros, of 0xa5 bytes (the MSI page's fill) or of a small number all show */
static inline u32 wlan_trap_word(u32 cls, u32 i)
{
    return 0xc0de0000u | cls << 12 | i;
}

static inline void wlan_trap_fill(u32 *page, u32 cls)
{
    for (u32 i = 0; i < WLAN_TRAP_WORDS; i++)
        page[i] = wlan_trap_word(cls, i);
}

/* the number of words of the page that differ from the marker; *first is the index of the first one (0 when none) */
static inline u32 wlan_trap_diff(const u32 *page, u32 cls, u32 *first)
{
    u32 n = 0;

    *first = 0;
    for (u32 i = 0; i < WLAN_TRAP_WORDS; i++)
        if (page[i] != wlan_trap_word(cls, i) && !n++)
            *first = i;
    return n;
}

#endif
