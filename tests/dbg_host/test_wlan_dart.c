// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* wlan_dart.c: the dart-apcie0 tables of the N1 streams, checked through the identity builder's own hardware walk (usbpt_dart_walk). */
#include "dbg_test.h"
#include "wlan_dart.h"
#include "wlan_plan.h"
#include <stdlib.h>
#include <string.h>

#define PG USBPT_DART_PAGE
#define TPA 0x10002000000ULL /* where the table "is" for the walk */

static void *mk(const struct wlan_dart_range *r, u32 n, u64 *bytes)
{
    int err = 1;

    *bytes = wlan_dart_bytes(r, n, &err);
    CHECK(err == 0 && *bytes);
    void *buf = aligned_alloc(PG, *bytes);
    CHECK(wlan_dart_build(r, n, buf, *bytes, TPA) == 0);
    return buf;
}

static bool walks(void *buf, u64 bytes, u64 iova, u64 want)
{
    u64 pa = 0;

    return usbpt_dart_walk(buf, bytes, TPA, iova, &pa) && pa == want;
}

TEST(wlan_dart_offset_window)
{
    /* the guest RAM of a real launch (uefi: ram: window [10110000000, 10b68a00000)) at IOVA = PA - 2^40: one L0, one L1, 1348 L2 pages */
    const u64 b = 0x10110000000ULL, e = 0x10b68a00000ULL;
    struct wlan_dart_range r[] = {{0x44000000, 0x10001000000ULL, 0x180000, false}, {b - (1ULL << 40), b, e - b, false}};
    u64 bytes;
    void *buf = mk(r, 2, &bytes);

    CHECK_EQ(bytes, (1 + 1 + 1 + ((e - 1 - (1ULL << 40)) >> 25) - ((b - (1ULL << 40)) >> 25) + 1) * PG);
    CHECK(walks(buf, bytes, b - (1ULL << 40), b));
    CHECK(walks(buf, bytes, e - (1ULL << 40) - PG, e - PG));
    CHECK(walks(buf, bytes, 0x44000000 + 0x17c000, 0x10001000000ULL + 0x17c000));
    u64 pa;
    CHECK(!usbpt_dart_walk(buf, bytes, TPA, 0x44180000, &pa)); /* past the working copy */
    CHECK(!usbpt_dart_walk(buf, bytes, TPA, 0x82000000, &pa)); /* the root port's window is never a device address */
    CHECK(!usbpt_dart_walk(buf, bytes, TPA, b, &pa));          /* the identity address is not mapped: the module cannot reach it anyway */
    free(buf);
}

TEST(wlan_dart_reserve_then_fill)
{
    /* the blob: tables reserved at launch, leaves filled at the hand-over and cleared after the boot */
    struct wlan_dart_range r[] = {{0x40000000, 0, 0x1dad000 + PG - 1 - ((0x1dad000 + PG - 1) % PG), true},
                                  {0x42000000, 0x10003000000ULL, 0xae4000, false}};
    u64 bytes, pa;
    void *buf = mk(r, 2, &bytes);

    CHECK(!usbpt_dart_walk(buf, bytes, TPA, 0x40000000, &pa));
    CHECK(walks(buf, bytes, 0x42000000, 0x10003000000ULL));
    CHECK_EQ(wlan_dart_leaves(buf, bytes, TPA, 0x40000000, 0x10120000000ULL, 0x1db0000), 0x1db0000 / PG);
    CHECK(walks(buf, bytes, 0x40000000, 0x10120000000ULL));
    CHECK(walks(buf, bytes, 0x40000000 + 0x1dac000, 0x10120000000ULL + 0x1dac000));
    CHECK_EQ(wlan_dart_leaves(buf, bytes, TPA, 0x40000000, ~0ULL, 0x1db0000), 0x1db0000 / PG);
    CHECK(!usbpt_dart_walk(buf, bytes, TPA, 0x40000000, &pa));
    CHECK(walks(buf, bytes, 0x42000000, 0x10003000000ULL)); /* the neighbour is untouched */
    /* nothing is written when one page of the range has no table */
    CHECK_EQ(wlan_dart_leaves(buf, bytes, TPA, 0x43ffc000, 0x10120000000ULL, 2 * PG), WLAN_DART_E_WALK);
    CHECK(walks(buf, bytes, 0x42000000, 0x10003000000ULL));
    CHECK(!usbpt_dart_walk(buf, bytes, TPA, 0x43ffc000, &pa));
    CHECK_EQ(wlan_dart_leaves(buf, bytes, TPA, 0x44000000, 0x10120000000ULL, PG), WLAN_DART_E_WALK);
    CHECK_EQ(wlan_dart_leaves(buf, bytes, TPA, 0x40001000, 0x10120000000ULL, PG), WLAN_DART_E_ALIGN);
    free(buf);
}

TEST(wlan_dart_refusals)
{
    struct wlan_dart_range ovl[] = {{0x40000000, 0, 0x8000, false}, {0x40004000, 0, PG, false}};
    struct wlan_dart_range odd[] = {{0x40002000, 0, PG, false}};
    struct wlan_dart_range big[] = {{(1ULL << 42) - PG, 0, 2 * PG, false}};
    int err = 0;
    static u8 small[PG] __attribute__((aligned(PG)));

    CHECK(wlan_dart_bytes(ovl, 2, &err) == 0 && err == WLAN_DART_E_ORDER);
    CHECK(wlan_dart_bytes(odd, 1, &err) == 0 && err == WLAN_DART_E_ALIGN);
    CHECK(wlan_dart_bytes(big, 1, &err) == 0 && err == WLAN_DART_E_ALIGN);
    struct wlan_dart_range one[] = {{0x40000000, 0x10000000000ULL, PG, false}};
    CHECK_EQ(wlan_dart_bytes(one, 1, &err), 3 * PG);
    CHECK_EQ(wlan_dart_build(one, 1, small, sizeof small, TPA), WLAN_DART_E_BUF);
}

TEST(wlan_dart_two_slices)
{
    /* a range across a 64 GiB IOVA boundary gets two L1 pages; the leaves on both sides walk */
    const u64 s = 1ULL << 36;
    struct wlan_dart_range r[] = {{s - 2 * PG, 0x10000000000ULL, 4 * PG, false}};
    u64 bytes;
    void *buf = mk(r, 1, &bytes);

    CHECK_EQ(bytes, (1 + 2 + 2) * PG);
    CHECK(walks(buf, bytes, s - 2 * PG, 0x10000000000ULL));
    CHECK(walks(buf, bytes, s + PG, 0x10000000000ULL + 3 * PG));
    free(buf);
}

/* wlan_dart_page: the pages the diagnostics checksum (the L0, the L1 of a slice, the L2 page of a 32 MiB chunk), each as the build laid it out */
TEST(wlan_dart_pages_by_level)
{
    const u64 b = 0x10110000000ULL, e = 0x10b68a00000ULL;
    struct wlan_dart_range r[] = {{0x44000000, 0x10001000000ULL, 0x180000, false}, {b - (1ULL << 40), b, e - b, false}};
    u64 bytes;
    u8 *buf = mk(r, 2, &bytes);
    u64 *l0 = (u64 *)buf;
    u8 *l1 = wlan_dart_page(buf, bytes, TPA, 0x44000000, 1);
    u8 *l2 = wlan_dart_page(buf, bytes, TPA, 0x44000000, 2);

    CHECK(wlan_dart_page(buf, bytes, TPA, 0x44000000, 0) == buf);
    CHECK(l1 == buf + PG); /* the first slice's L1 follows the L0 */
    CHECK(l1 == wlan_dart_page(buf, bytes, TPA, b - (1ULL << 40), 1)); /* the same slice: IO_WC and the window share the L1 */
    CHECK(l2 == buf + 2 * PG);
    CHECK(l2 != wlan_dart_page(buf, bytes, TPA, b - (1ULL << 40), 2));
    CHECK(wlan_dart_page(buf, bytes, TPA, e - (1ULL << 40) - 1, 2) == buf + bytes - PG); /* the window's last 32 MiB: the last page built */
    CHECK(wlan_dart_page(buf, bytes, TPA, 0x44000000 + PG, 2) == l2); /* any address of the chunk */
    CHECK(wlan_dart_page(buf, bytes, TPA, 0x44000000 + (1u << 25), 2) != l2);
    /* the entry for an address sits where the page says: the PTE of 0x44000000 is the first of its L2 page */
    CHECK_EQ(((u64 *)l2)[0] & 1, 1);
    CHECK(l0[0] & 1);
    /* a level that is not built or an address beyond the table */
    CHECK(wlan_dart_page(buf, bytes, TPA, 0x82000000, 2) == NULL);
    CHECK(wlan_dart_page(buf, bytes, TPA, 1ULL << 37, 1) == NULL); /* L0 entry 2 is empty */
    CHECK(wlan_dart_page(buf, bytes, TPA, 1ULL << 42, 0) == NULL);
    CHECK(wlan_dart_page(buf, bytes, TPA, 0x44000000, 3) == NULL);
    CHECK(wlan_dart_page(buf, bytes, TPA, 0x44000000, -1) == NULL);
    CHECK(wlan_dart_page(buf, 8, TPA, 0x44000000, 0) == NULL);
    /* a table pointer that leaves the buffer fails the walk, as leaf() does (the entry format cannot carry an unaligned one) */
    l0[0] = usbpt_dart_tbl(TPA + bytes + PG);
    CHECK(wlan_dart_page(buf, bytes, TPA, 0x44000000, 1) == NULL);
    l0[0] = usbpt_dart_tbl(TPA - PG);
    CHECK(wlan_dart_page(buf, bytes, TPA, 0x44000000, 1) == NULL);
    free(buf);
}

/* zlib's CRC-32, the monitor's `crc32` */
static u32 crc32_of(const void *p, u64 n)
{
    static u32 t[256];
    u32 c = ~0u;

    if (!t[1])
        for (u32 i = 0; i < 256; i++) {
            u32 v = i;
            for (int k = 0; k < 8; k++)
                v = v & 1 ? 0xedb88320u ^ (v >> 1) : v >> 1;
            t[i] = v;
        }
    for (u64 i = 0; i < n; i++)
        c = t[(c ^ ((const u8 *)p)[i]) & 0xff] ^ (c >> 8);
    return ~c;
}

/* The stream-3 table of the maintainer's prod-bt5 boot, the plan wlan_boot.c's bt_ranges() makes (working copy at IOVA 0x44000000, guest RAM at
 * IOVA = PA - 2^40). Live on the M5 (2026-11-16 17:08 UTC, Windows running): held block 0x10015800000, table at 0x10016800000, guest window
 * [0x10110000000, 0x10b68a00000), and `crc32 0x10016800000 0x14c0000` = 0x7a8c1827, the CRC of this very table (the boot log's per-page CRCs of the L0,
 * the L1, the working copy's L2 and the window's first and last L2 page match too). So the table covers every page of the guest's RAM: the device
 * addresses of the context info in the failing owner boots (0x11201a000, bt4's 0x81a0e8000) and in the passing WinPE runs (0xaaf502000) are all
 * mapped to their own PA, and the abort of the main-stage start is not a hole in this map. */
TEST(wlan_dart_owner_boot_covers_all_guest_ram)
{
    const u64 off = 1ULL << 40, wb = 0x10110000000ULL, we = 0x10b68a00000ULL, tpa = 0x10016800000ULL, wc_pa = 0x10015900000ULL;
    struct wlan_dart_range r[] = {{0x44000000, wc_pa, 0x200000, false}, {wb - off, wb, we - wb, false}};
    int err = 1;
    u64 bytes = wlan_dart_bytes(r, 2, &err), pa;
    u8 *buf = aligned_alloc(PG, bytes);

    CHECK(err == 0 && bytes);
    CHECK_EQ(bytes, 1328 * PG); /* L0, L1, the working copy's L2, 1325 L2 pages for the window (0x88 .. 0x5b4 of 32 MiB) */
    CHECK(we - off < 1ULL << 40);
    CHECK(wlan_dart_build(r, 2, buf, bytes, tpa) == 0);
    CHECK_EQ(crc32_of(buf, bytes), 0x7a8c1827u);
    CHECK_EQ(crc32_of(buf, PG), 0xcf4fb04cu);
    CHECK_EQ(crc32_of(buf + 3 * PG, PG), 0xb9c9cc67u);
    CHECK_EQ(crc32_of(buf + bytes - PG, PG), 0xc50f09dcu);
    /* every 16 KiB page of the guest's RAM, and no other */
    u64 bad = 0;
    for (u64 a = wb; a < we; a += PG)
        if (!usbpt_dart_walk(buf, bytes, tpa, a - off, &pa) || pa != a)
            bad++;
    CHECK_EQ(bad, 0);
    CHECK(!usbpt_dart_walk(buf, bytes, tpa, wb - off - PG, &pa));
    CHECK(!usbpt_dart_walk(buf, bytes, tpa, ((we + PG - 1) & ~(PG - 1)) - off, &pa));
    /* the context info of the owner boots and of the WinPE passes (4 KiB aligned, not always 16 KiB aligned) */
    CHECK(usbpt_dart_walk(buf, bytes, tpa, 0x11201a000, &pa) && pa == 0x1011201a000ULL);
    CHECK(usbpt_dart_walk(buf, bytes, tpa, 0x81a0e8000, &pa) && pa == 0x1081a0e8000ULL);
    CHECK(usbpt_dart_walk(buf, bytes, tpa, 0xaaf502000, &pa) && pa == 0x10aaf502000ULL);
    /* the reserved IOVA range holds the working copy and nothing else */
    CHECK(usbpt_dart_walk(buf, bytes, tpa, 0x44000000, &pa) && pa == wc_pa);
    CHECK(usbpt_dart_walk(buf, bytes, tpa, 0x441fc000, &pa) && pa == wc_pa + 0x1fc000);
    CHECK(!usbpt_dart_walk(buf, bytes, tpa, 0x44200000, &pa));
    CHECK(!usbpt_dart_walk(buf, bytes, tpa, 0x40000000, &pa));
    CHECK(!usbpt_dart_walk(buf, bytes, tpa, 0x7fffc000, &pa));
    free(buf);
}

/* WLAN_S3_SUPER=1: wlan_boot.c's stream-3 plan (wlan_plan_bt) with the control stream's ranges added. The numbers are the maintainer's prod-bt5 boot (held block
 * 0x10015800000, window [0x10110000000, 0x10b68a00000)). Without `super` the plan is the prod-bt5 table byte for byte (its CRC is the one read live). */
#define HELD 0x10015800000ULL
#define WB 0x10110000000ULL
#define WE 0x10b68a00000ULL

static void *plan_table(const struct wlan_dart_range *r, u32 n, u64 tpa, u64 *bytes)
{
    int err = 1;

    *bytes = wlan_dart_bytes(r, n, &err);
    CHECK(err == 0 && *bytes);
    void *buf = aligned_alloc(PG, *bytes);
    CHECK(wlan_dart_build(r, n, buf, *bytes, tpa) == 0);
    return buf;
}

TEST(wlan_plan_bt_default_is_the_prod_bt5_table)
{
    struct wlan_dart_range r[WLAN_PLAN_BT_MAX];
    u32 n = wlan_plan_bt(r, HELD, WB, WE - WB, false);
    u64 bytes;

    CHECK_EQ(n, 2);
    CHECK(r[0].iova == IO_WC && r[0].pa == HELD + H_WC && r[0].size == H_WC_MAX && !r[0].reserve);
    CHECK(r[1].iova == WB - WLAN_BOOT_DMA_OFFSET && r[1].pa == WB && r[1].size == WE - WB && !r[1].reserve);
    u8 *buf = plan_table(r, n, HELD + H_BT_TBL, &bytes);
    CHECK_EQ(bytes, 1328 * PG);
    CHECK_EQ(crc32_of(buf, bytes), 0x7a8c1827u);
    /* the sizes at reserve time (held = 0: only the offsets and the IOVAs count) equal the sizes at build time */
    struct wlan_dart_range z[WLAN_PLAN_BT_MAX];
    int err;
    CHECK_EQ(wlan_dart_bytes(z, wlan_plan_bt(z, 0, WB, WE - WB, false), &err), bytes);
    CHECK_EQ(err, 0);
    free(buf);
}

TEST(wlan_plan_bt_super_adds_the_control_streams_ranges)
{
    struct wlan_dart_range b[WLAN_PLAN_BT_MAX], c[WLAN_PLAN_CTL_N], z[WLAN_PLAN_BT_MAX];
    u32 nb = wlan_plan_bt(b, HELD, WB, WE - WB, true), nc = wlan_plan_ctl(c, HELD);
    u64 bbytes, cbytes, pa, plen = 0x1db0000; /* the 27.0.1 blob (0x1dad000, padded to 16 KiB) */
    int err;
    u8 *bt, *ct;

    CHECK_EQ(nb, 5);
    CHECK_EQ(nc, 3);
    /* the three control ranges, as stream 1 has them, in IOVA order ahead of the working copy and the window */
    for (u32 i = 0; i < 3; i++)
        CHECK(b[i].iova == c[i].iova && b[i].pa == c[i].pa && b[i].size == c[i].size && b[i].reserve == c[i].reserve);
    CHECK(b[0].reserve && b[0].iova == IO_BLOB && b[0].size == IO_BLOB_MAX);
    CHECK(b[1].iova == IO_SEC && b[1].pa == HELD + H_SEC && b[1].size == H_SEC_MAX && !b[1].reserve);
    CHECK(b[2].iova == IO_IMG_TBL && b[2].pa == HELD + H_IMG_TBL && b[2].size == 0x8000 && !b[2].reserve);
    CHECK(b[3].iova == IO_WC && b[4].iova == WB - WLAN_BOOT_DMA_OFFSET);
    /* the table: two L2 pages more than the default (the 32 MiB chunks of the blob and of the secondary memory); the same L1 */
    bt = plan_table(b, nb, HELD + H_BT_TBL, &bbytes);
    ct = plan_table(c, nc, HELD + H_CTL_TBL, &cbytes);
    CHECK_EQ(bbytes, (1328 + 2) * PG);
    CHECK_EQ(cbytes, 4 * PG); /* L0, L1, two L2 pages: it fits the 0x10000 H_IMG_TBL leaves it */
    CHECK(cbytes <= H_IMG_TBL);
    CHECK_EQ(wlan_dart_bytes(z, wlan_plan_bt(z, 0, WB, WE - WB, true), &err), bbytes);
    CHECK_EQ(err, 0);
    /* the held block (wlan_boot_reserve: H_BT_TBL + the table, rounded up to 2 MiB) does not grow with the two pages */
    CHECK_EQ((H_BT_TBL + bbytes + (2ULL << 20) - 1) & ~((2ULL << 20) - 1), (H_BT_TBL + 1328 * PG + (2ULL << 20) - 1) & ~((2ULL << 20) - 1));

    /* the reserved blob range has tables and no leaf, in both streams, until the hand-over fills it */
    CHECK(!usbpt_dart_walk(bt, bbytes, HELD + H_BT_TBL, IO_BLOB, &pa));
    CHECK(!usbpt_dart_walk(ct, cbytes, HELD + H_CTL_TBL, IO_BLOB, &pa));
    pa = 0x10120000000ULL;
    CHECK_EQ(wlan_dart_leaves(bt, bbytes, HELD + H_BT_TBL, IO_BLOB, pa, plen), plen / PG);
    CHECK_EQ(wlan_dart_leaves(ct, cbytes, HELD + H_CTL_TBL, IO_BLOB, pa, plen), plen / PG);
    /* every page the control stream translates, the Bluetooth stream translates to the same PA (the blob, the secondary memory, the image table, the MSI page) */
    u64 bad = 0, seen = 0;
    for (u64 a = IO_BLOB; a < IO_IMG_TBL + IO_IMG_SIZE; a += PG) {
        u64 pc = 0, pb = 0;
        bool oc = usbpt_dart_walk(ct, cbytes, HELD + H_CTL_TBL, a, &pc), ob = usbpt_dart_walk(bt, bbytes, HELD + H_BT_TBL, a, &pb);

        bad += oc != ob || (oc && pc != pb);
        seen += oc;
    }
    CHECK_EQ(bad, 0);
    CHECK_EQ(seen, plen / PG + H_SEC_MAX / PG + 2);
    CHECK(usbpt_dart_walk(bt, bbytes, HELD + H_BT_TBL, IO_BLOB + plen - PG, &pa) && pa == 0x10120000000ULL + plen - PG);
    CHECK(!usbpt_dart_walk(bt, bbytes, HELD + H_BT_TBL, IO_BLOB + plen, &pa)); /* nothing past the blob */
    CHECK(usbpt_dart_walk(bt, bbytes, HELD + H_BT_TBL, IO_SEC, &pa) && pa == HELD + H_SEC);
    CHECK(usbpt_dart_walk(bt, bbytes, HELD + H_BT_TBL, IO_SEC + H_SEC_MAX - PG, &pa) && pa == HELD + H_SEC + H_SEC_MAX - PG);
    CHECK(!usbpt_dart_walk(bt, bbytes, HELD + H_BT_TBL, IO_SEC + H_SEC_MAX, &pa));
    CHECK(usbpt_dart_walk(bt, bbytes, HELD + H_BT_TBL, IO_IMG_TBL, &pa) && pa == HELD + H_IMG_TBL);
    CHECK(usbpt_dart_walk(bt, bbytes, HELD + H_BT_TBL, IO_CTL_MSI, &pa) && pa == HELD + H_CTL_MSI); /* the MSI page */
    CHECK(!usbpt_dart_walk(bt, bbytes, HELD + H_BT_TBL, IO_CTL_MSI + PG, &pa));
    /* the working copy and the guest's RAM are where the default plan puts them: every page of the window and the working copy, nothing between */
    bad = 0;
    for (u64 a = WB; a < WE; a += PG)
        bad += !usbpt_dart_walk(bt, bbytes, HELD + H_BT_TBL, a - WLAN_BOOT_DMA_OFFSET, &pa) || pa != a;
    CHECK_EQ(bad, 0);
    CHECK(usbpt_dart_walk(bt, bbytes, HELD + H_BT_TBL, IO_WC, &pa) && pa == HELD + H_WC);
    CHECK(usbpt_dart_walk(bt, bbytes, HELD + H_BT_TBL, IO_WC + H_WC_MAX - PG, &pa) && pa == HELD + H_WC + H_WC_MAX - PG);
    CHECK(!usbpt_dart_walk(bt, bbytes, HELD + H_BT_TBL, IO_WC + H_WC_MAX, &pa));
    CHECK(!usbpt_dart_walk(bt, bbytes, HELD + H_BT_TBL, 0x82000000, &pa)); /* the root port's window stays unmapped */
    /* the diagnostics' pages: the blob and secondary memory L2 pages exist in the super table (wlan_boot.c tbl_snapshot), and sit before the working copy's */
    u8 *l2b = wlan_dart_page(bt, bbytes, HELD + H_BT_TBL, IO_BLOB, 2), *l2s = wlan_dart_page(bt, bbytes, HELD + H_BT_TBL, IO_SEC, 2),
       *l2w = wlan_dart_page(bt, bbytes, HELD + H_BT_TBL, IO_WC, 2);
    CHECK(l2b && l2s && l2w && l2b != l2s && l2s != l2w && l2b != l2w);
    CHECK(l2s == wlan_dart_page(bt, bbytes, HELD + H_BT_TBL, IO_IMG_TBL, 2)); /* the secondary memory, the image table and the MSI page share a 32 MiB chunk */
    /* the blob leaves go away again as one range */
    CHECK_EQ(wlan_dart_leaves(bt, bbytes, HELD + H_BT_TBL, IO_BLOB, ~0ULL, plen), plen / PG);
    CHECK(!usbpt_dart_walk(bt, bbytes, HELD + H_BT_TBL, IO_BLOB, &pa));
    CHECK(usbpt_dart_walk(bt, bbytes, HELD + H_BT_TBL, IO_SEC, &pa));
    free(bt);
    free(ct);
}

/* ---- WLAN_S3_TRAP=1: the catch-all (wlan_dart_trap, wlan_plan.h) ---- */

#define SCR_LOW 0x10020000000ULL /* two scratch data pages, as the held block places them */
#define SCR_FAR (SCR_LOW + PG)

/* the stream-3 super plan of the maintainer's boot, built with the catch-all exactly as wlan_boot.c's wlan_boot_reserve and tables() do; returns the buffer, its
 * size (the reserve included) and the bytes the plan needs without the catch-all */
static u8 *trap_table(bool whole, u64 *size, u64 *plan_bytes, u64 *used)
{
    struct wlan_dart_range b[WLAN_PLAN_BT_MAX];
    u32 nb = wlan_plan_bt(b, HELD, WB, WE - WB, true);
    int err = 1;

    *plan_bytes = wlan_dart_bytes(b, nb, &err);
    CHECK_EQ(err, 0);
    *size = wlan_plan_bt_bytes(*plan_bytes, true);
    u8 *buf = aligned_alloc(PG, *size);
    CHECK(wlan_dart_build(b, nb, buf, *size, HELD + H_BT_TBL) == 0);
    struct wlan_dart_trap t = {SCR_LOW, SCR_FAR, whole};
    *used = *plan_bytes;
    CHECK_EQ(wlan_dart_trap(buf, *size, HELD + H_BT_TBL, used, &t), 0);
    return buf;
}

TEST(wlan_trap_low_gigabyte_only)
{
    u64 size, plan, used, pa, bad = 0;
    u8 *buf = trap_table(false, &size, &plan, &used);

    /* the low gigabyte: the plan's L1 exists, so one private L2 per 32 MiB: 32 pages, nothing else */
    CHECK_EQ(used, plan + 32 * PG);
    for (u64 a = 0; a < WLAN_DART_TRAP_LOW; a += PG)
        bad += !usbpt_dart_walk(buf, size, HELD + H_BT_TBL, a, &pa) || pa != SCR_LOW;
    CHECK_EQ(bad, 0);
    /* everything above stays as the plan has it: unmapped where the plan maps nothing */
    CHECK(!usbpt_dart_walk(buf, size, HELD + H_BT_TBL, WLAN_DART_TRAP_LOW, &pa));
    CHECK(!usbpt_dart_walk(buf, size, HELD + H_BT_TBL, 0x82000000, &pa));
    CHECK(!usbpt_dart_walk(buf, size, HELD + H_BT_TBL, IO_WC + H_WC_MAX, &pa));
    CHECK(!usbpt_dart_walk(buf, size, HELD + H_BT_TBL, 1ULL << 36, &pa));
    CHECK(usbpt_dart_walk(buf, size, HELD + H_BT_TBL, IO_WC, &pa) && pa == HELD + H_WC);
    CHECK(usbpt_dart_walk(buf, size, HELD + H_BT_TBL, WB - WLAN_BOOT_DMA_OFFSET, &pa) && pa == WB);
    free(buf);
}

TEST(wlan_trap_whole_space_owner_boot)
{
    struct wlan_dart_range b[WLAN_PLAN_BT_MAX];
    u32 nb = wlan_plan_bt(b, HELD, WB, WE - WB, true);
    u64 size, plan, used, pa, bad, n;
    u8 *buf = trap_table(true, &size, &plan, &used), *ref;

    /* 32 private L2 pages for the low gigabyte, the shared scratch L2 and L1: 34 pages, and the reserve (35) holds them */
    CHECK_EQ(used, plan + 34 * PG);
    CHECK(used <= size);
    CHECK_EQ(size, plan + WLAN_DART_TRAP_PAGES * PG);
    CHECK_EQ(WLAN_DART_TRAP_PAGES, 35);

    /* every page of the first 64 GiB slice walks, to the plan's PA where the plan maps one and to a scratch page where it does not */
    ref = aligned_alloc(PG, plan);
    CHECK(wlan_dart_build(b, nb, ref, plan, HELD + H_BT_TBL) == 0);
    bad = n = 0;
    for (u64 a = 0; a < 1ULL << 36; a += PG) {
        u64 want, pr = 0;
        bool mapped = usbpt_dart_walk(ref, plan, HELD + H_BT_TBL, a, &pr);

        want = mapped ? pr : a < WLAN_DART_TRAP_LOW ? SCR_LOW : SCR_FAR;
        bad += !usbpt_dart_walk(buf, size, HELD + H_BT_TBL, a, &pa) || pa != want;
        n += mapped;
    }
    CHECK_EQ(bad, 0);
    CHECK_EQ(n, H_WC_MAX / PG + H_SEC_MAX / PG + 2 + (WE - WB) / PG); /* the reserved blob range has no leaf yet: it is scratch, not the plan's */
    /* the rest of the 40-bit space: one probe per 32 MiB with an offset inside the page, and the last page of the space; all far scratch */
    bad = 0;
    for (u64 a = 1ULL << 36; a < 1ULL << 40; a += 1ULL << 25)
        bad += !usbpt_dart_walk(buf, size, HELD + H_BT_TBL, a + 0x2345, &pa) || pa != SCR_FAR + 0x2345;
    CHECK_EQ(bad, 0);
    CHECK(usbpt_dart_walk(buf, size, HELD + H_BT_TBL, (1ULL << 40) - PG, &pa) && pa == SCR_FAR);
    /* the offset inside the page survives: a stray write's in-page offset is IOVA[13:0] */
    CHECK(usbpt_dart_walk(buf, size, HELD + H_BT_TBL, 0x1000 + 0x2fc, &pa) && pa == SCR_LOW + 0x12fc);
    /* beyond 40 bits there is nothing */
    CHECK(!usbpt_dart_walk(buf, size, HELD + H_BT_TBL, 1ULL << 40, &pa));
    CHECK(!usbpt_dart_walk(buf, size, HELD + H_BT_TBL, (1ULL << 41) + PG, &pa));

    /* the blob's leaves, set later as the hand-over does, replace the scratch leaves one by one and clearing them leaves holes, not scratch (S3_SUPER keeps them) */
    u64 plen = 0x1db0000;
    CHECK_EQ(wlan_dart_leaves(buf, size, HELD + H_BT_TBL, IO_BLOB, 0x10120000000ULL, plen), plen / PG);
    CHECK(usbpt_dart_walk(buf, size, HELD + H_BT_TBL, IO_BLOB, &pa) && pa == 0x10120000000ULL);
    CHECK(usbpt_dart_walk(buf, size, HELD + H_BT_TBL, IO_BLOB + plen - PG, &pa) && pa == 0x10120000000ULL + plen - PG);
    CHECK(usbpt_dart_walk(buf, size, HELD + H_BT_TBL, IO_BLOB + plen, &pa) && pa == SCR_FAR); /* past the blob: still scratch */

    /* the window and the working copy are the plan's, untouched; the gap after the window's last page (it ends inside a 32 MiB chunk) is scratch */
    CHECK(usbpt_dart_walk(buf, size, HELD + H_BT_TBL, WB - WLAN_BOOT_DMA_OFFSET, &pa) && pa == WB);
    CHECK(usbpt_dart_walk(buf, size, HELD + H_BT_TBL, WE - WLAN_BOOT_DMA_OFFSET - PG, &pa) && pa == WE - PG);
    CHECK(usbpt_dart_walk(buf, size, HELD + H_BT_TBL, WE - WLAN_BOOT_DMA_OFFSET, &pa) && pa == SCR_FAR);
    CHECK(usbpt_dart_walk(buf, size, HELD + H_BT_TBL, IO_WC + H_WC_MAX - PG, &pa) && pa == HELD + H_WC + H_WC_MAX - PG);
    CHECK(usbpt_dart_walk(buf, size, HELD + H_BT_TBL, IO_WC + H_WC_MAX, &pa) && pa == SCR_FAR);

    /* the sharing: every far chunk of the first slice has the one scratch L2 page, every slice above the first has the one scratch L1 page, and the scratch L2
     * page is the one its L1 entries point at; the low chunks have an L2 page each */
    u8 *l2far = wlan_dart_page(buf, size, HELD + H_BT_TBL, 60ULL << 30, 2); /* above the window (it ends at 45.6 GiB), in the first slice */
    u8 *l1far = wlan_dart_page(buf, size, HELD + H_BT_TBL, 1ULL << 37, 1);

    CHECK(l2far && l1far && l2far != l1far);
    CHECK(l2far == wlan_dart_page(buf, size, HELD + H_BT_TBL, 35ULL << 25, 2)); /* the first empty L1 entry after the working copy's chunk */
    CHECK(l2far == wlan_dart_page(buf, size, HELD + H_BT_TBL, 2ULL << 30, 2));  /* between the working copy and the window */
    CHECK(l2far != wlan_dart_page(buf, size, HELD + H_BT_TBL, 1ULL << 30, 2)); /* the blob's chunk is the plan's own page */
    CHECK(l2far == wlan_dart_page(buf, size, HELD + H_BT_TBL, (1ULL << 39) + (5ULL << 25), 2));
    CHECK(l1far == wlan_dart_page(buf, size, HELD + H_BT_TBL, 15ULL << 36, 1));
    CHECK(wlan_dart_page(buf, size, HELD + H_BT_TBL, 0, 2) != l2far);
    CHECK(wlan_dart_page(buf, size, HELD + H_BT_TBL, 0, 2) != wlan_dart_page(buf, size, HELD + H_BT_TBL, 1ULL << 25, 2));
    /* the scratch L1 and L2 are the last two pages taken, in that order's reverse (the L2 first) */
    CHECK(l2far == buf + used - 2 * PG && l1far == buf + used - PG);
    CHECK_EQ(((u64 *)l2far)[0], usbpt_dart_pte(SCR_FAR));
    CHECK_EQ(((u64 *)l2far)[2047], usbpt_dart_pte(SCR_FAR));
    CHECK_EQ(((u64 *)l1far)[0], usbpt_dart_tbl(HELD + H_BT_TBL + used - 2 * PG));
    CHECK_EQ(((u64 *)l1far)[2047], usbpt_dart_tbl(HELD + H_BT_TBL + used - 2 * PG));

    /* the plan's own table entries are bit for bit the same: the trap only fills what was invalid (compare the plan's pages with the same pages of the trap table) */
    u64 diff = 0;
    for (u64 i = 0; i < plan / 8; i++) {
        u64 x = ((u64 *)ref)[i], y = ((u64 *)buf)[i];

        diff += (x & 1) && x != y;
    }
    CHECK_EQ(diff, 0);
    /* the held block takes the scratch pages after the table and stays 2 MiB-granular */
    u64 held = wlan_plan_held_size(size, true);
    CHECK(held % WLAN_PLAN_BLOCK == 0 && held >= H_BT_TBL + size + 2 * PG);
    CHECK_EQ(wlan_plan_scratch_off(size, 0), H_BT_TBL + size);
    CHECK_EQ(wlan_plan_scratch_off(size, 1), H_BT_TBL + size + PG);
    CHECK(wlan_plan_scratch_off(size, 1) + PG <= held);
    CHECK_EQ(wlan_plan_held_size(plan, false), (H_BT_TBL + plan + WLAN_PLAN_BLOCK - 1) & ~(WLAN_PLAN_BLOCK - 1)); /* without the catch-all: as before */
    CHECK_EQ(wlan_plan_bt_bytes(plan, false), plan);
    free(buf);
    free(ref);
}

TEST(wlan_trap_without_a_first_slice_and_refusals)
{
    /* a plan that maps nothing below 64 GiB: the first slice's L1 comes from the trap */
    struct wlan_dart_range r[] = {{1ULL << 36, 0x10000000000ULL, PG, false}};
    u64 bytes, used, pa;
    u8 *buf = mk(r, 1, &bytes);
    u64 size = bytes + WLAN_DART_TRAP_PAGES * PG;
    u8 *big = aligned_alloc(PG, size);
    struct wlan_dart_trap t = {SCR_LOW, SCR_FAR, true};

    CHECK_EQ(bytes, 3 * PG);
    memcpy(big, buf, bytes);
    free(buf);
    used = bytes;
    CHECK_EQ(wlan_dart_trap(big, size, TPA, &used, &t), 0);
    CHECK_EQ(used, bytes + (1 + 32 + 2) * PG); /* the first slice's L1, 32 low L2 pages, the shared scratch L2 and L1 */
    CHECK(usbpt_dart_walk(big, size, TPA, 0, &pa) && pa == SCR_LOW);
    CHECK(usbpt_dart_walk(big, size, TPA, 1ULL << 30, &pa) && pa == SCR_FAR);
    CHECK(usbpt_dart_walk(big, size, TPA, 1ULL << 36, &pa) && pa == 0x10000000000ULL); /* the plan's page */
    CHECK(usbpt_dart_walk(big, size, TPA, (1ULL << 36) + PG, &pa) && pa == SCR_FAR);
    CHECK(usbpt_dart_walk(big, size, TPA, 9ULL << 36, &pa) && pa == SCR_FAR);
    /* one page less than the catch-all needs, a scratch page that is not 16 KiB aligned, a used size that is not a page multiple, a table pointer outside the buffer */
    {
        u8 *tight = aligned_alloc(PG, size);
        struct wlan_dart_range w[] = {{1ULL << 36, 0x10000000000ULL, PG, false}};

        CHECK_EQ(wlan_dart_build(w, 1, tight, size, TPA), 0);
        used = bytes;
        CHECK_EQ(wlan_dart_trap(tight, size - PG, TPA, &used, &t), WLAN_DART_E_BUF);
        used = bytes;
        CHECK_EQ(wlan_dart_build(w, 1, tight, size, TPA), 0);
        t.low_pa = SCR_LOW + 0x1000;
        CHECK_EQ(wlan_dart_trap(tight, size, TPA, &used, &t), WLAN_DART_E_ALIGN);
        t.low_pa = SCR_LOW;
        used = bytes + 1;
        CHECK_EQ(wlan_dart_trap(tight, size, TPA, &used, &t), WLAN_DART_E_BUF);
        /* a table pointer that leaves the buffer */
        ((u64 *)tight)[0] = usbpt_dart_tbl(TPA + size + PG);
        used = bytes;
        CHECK_EQ(wlan_dart_trap(tight, size, TPA, &used, &t), WLAN_DART_E_WALK);
        free(tight);
    }
    free(big);
}

TEST(wlan_trap_marker)
{
    static u32 p[WLAN_TRAP_WORDS] __attribute__((aligned(16)));
    u32 first = 99;

    for (u32 k = 0; k < WLAN_TRAP_CLASSES; k++) {
        wlan_trap_fill(p, k);
        CHECK_EQ(wlan_trap_diff(p, k, &first), 0);
        CHECK_EQ(first, 0);
    }
    CHECK_EQ(WLAN_TRAP_WORDS, 4096);
    CHECK_EQ(wlan_trap_word(0, 0), 0xc0de0000u);
    CHECK_EQ(wlan_trap_word(1, 4095), 0xc0de1fffu);
    wlan_trap_fill(p, 1);
    p[7] = 0;                /* a write of zeros */
    p[100] = 0xa5a5a5a5u;    /* the MSI page's fill */
    p[4095] = 1;             /* the last word */
    CHECK_EQ(wlan_trap_diff(p, 1, &first), 3);
    CHECK_EQ(first, 7);
    /* the two pages differ everywhere: a scratch page read back through the wrong class shows */
    wlan_trap_fill(p, 0);
    CHECK_EQ(wlan_trap_diff(p, 1, &first), WLAN_TRAP_WORDS);
    CHECK_EQ(first, 0);
    /* a write of exactly the marker's own value is the one case that cannot show */
    wlan_trap_fill(p, 0);
    p[5] = wlan_trap_word(0, 5);
    CHECK_EQ(wlan_trap_diff(p, 0, &first), 0);
}

/* ---- WLAN_S3_ZALIAS=1: the zero alias over the EL2-reserved gigabyte (wlan_dart_alias) ---- */

TEST(wlan_zalias_reserved_gigabyte)
{
    struct wlan_dart_range b[WLAN_PLAN_BT_MAX];
    u32 nb = wlan_plan_bt(b, HELD, WB, WE - WB, true);
    u64 plan, size, used, pa, bad = 0, nmap = 0;
    int err = 1;
    const u64 Z = 0x10020000000ULL;

    plan = wlan_dart_bytes(b, nb, &err);
    CHECK_EQ(err, 0);
    size = wlan_plan_bt_bytes(plan, true);
    u8 *buf = aligned_alloc(PG, size), *ref = aligned_alloc(PG, plan);
    CHECK(wlan_dart_build(b, nb, buf, size, HELD + H_BT_TBL) == 0);
    CHECK(wlan_dart_build(b, nb, ref, plan, HELD + H_BT_TBL) == 0);
    used = plan;
    CHECK_EQ(wlan_dart_alias(buf, size, HELD + H_BT_TBL, &used, WLAN_BOOT_IOVA_RSVD, WLAN_BOOT_IOVA_RSVD_SIZE, Z), 0);
    CHECK(used - plan <= 32 * PG);
    CHECK((used - plan) / PG <= WLAN_DART_TRAP_PAGES);
    for (u64 a = WLAN_BOOT_IOVA_RSVD; a < WLAN_BOOT_IOVA_RSVD + WLAN_BOOT_IOVA_RSVD_SIZE; a += PG) {
        u64 pr = 0, got = 0;
        bool mapped = usbpt_dart_walk(ref, plan, HELD + H_BT_TBL, a, &pr);

        nmap += mapped;
        CHECK(usbpt_dart_walk(buf, size, HELD + H_BT_TBL, a, &got));
        bad += got != (mapped ? pr : Z);
    }
    CHECK_EQ(bad, 0);
    CHECK(nmap > 0);
    /* the plan outside the gigabyte is unchanged: the window and its edges, nothing below or above maps */
    CHECK(usbpt_dart_walk(buf, size, HELD + H_BT_TBL, WB - WLAN_BOOT_DMA_OFFSET, &pa) && pa == WB);
    CHECK(!usbpt_dart_walk(buf, size, HELD + H_BT_TBL, 0x3fffc000, &pa));
    CHECK(!usbpt_dart_walk(buf, size, HELD + H_BT_TBL, 0x80000000, &pa));
    CHECK(!usbpt_dart_walk(buf, size, HELD + H_BT_TBL, 0x0, &pa));
    CHECK(!usbpt_dart_walk(buf, size, HELD + H_BT_TBL, 0x100000000ULL, &pa));
    /* refusals: misaligned iova, size, page; a range outside slice 0; a table without room */
    CHECK_EQ(wlan_dart_alias(buf, size, HELD + H_BT_TBL, &used, WLAN_BOOT_IOVA_RSVD + PG, WLAN_BOOT_IOVA_RSVD_SIZE, Z), WLAN_DART_E_ALIGN);
    CHECK_EQ(wlan_dart_alias(buf, size, HELD + H_BT_TBL, &used, WLAN_BOOT_IOVA_RSVD, 0, Z), WLAN_DART_E_ALIGN);
    CHECK_EQ(wlan_dart_alias(buf, size, HELD + H_BT_TBL, &used, WLAN_BOOT_IOVA_RSVD, WLAN_BOOT_IOVA_RSVD_SIZE, Z + 1), WLAN_DART_E_ALIGN);
    CHECK_EQ(wlan_dart_alias(buf, size, HELD + H_BT_TBL, &used, 1ULL << 36, 1ULL << 25, Z), WLAN_DART_E_ALIGN);
    memcpy(buf, ref, plan);
    used = plan;
    CHECK_EQ(wlan_dart_alias(buf, plan, HELD + H_BT_TBL, &used, WLAN_BOOT_IOVA_RSVD, WLAN_BOOT_IOVA_RSVD_SIZE, Z), WLAN_DART_E_BUF);
    free(buf);
    free(ref);
}

/* WLAN_FN1 (wifi1): the Wi-Fi working copy goes in front of the window, right behind the Bluetooth one, in the same level-2 table: the table is no larger */
TEST(wlan_plan_fn1_adds_the_wifi_working_copy)
{
    struct wlan_dart_range r[WLAN_PLAN_BT_MAX];
    u64 wwc = HELD + 0x1600000, bytes, pa = 0;
    u32 n = wlan_plan_fn1(r, wlan_plan_bt(r, HELD, WB, WE - WB, false), wwc);

    CHECK_EQ(n, 3);
    CHECK(r[0].iova == IO_WC && r[1].iova == IO_WWC && r[1].pa == wwc && r[1].size == H_WWC_MAX && r[2].iova == WB - WLAN_BOOT_DMA_OFFSET);
    u8 *buf = plan_table(r, n, HELD + H_BT_TBL, &bytes);
    CHECK_EQ(bytes, 1328 * PG);
    CHECK(usbpt_dart_walk(buf, bytes, HELD + H_BT_TBL, IO_WWC + H_WWC_MAX - PG, &pa) && pa == wwc + H_WWC_MAX - PG);
    CHECK(usbpt_dart_walk(buf, bytes, HELD + H_BT_TBL, IO_WC, &pa) && pa == HELD + H_WC);
    CHECK(!usbpt_dart_walk(buf, bytes, HELD + H_BT_TBL, IO_WWC + H_WWC_MAX, &pa));
    free(buf);
}
