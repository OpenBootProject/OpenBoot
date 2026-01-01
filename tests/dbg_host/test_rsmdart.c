// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dbg_rsmdart.c: the dart-rsm test path's pure parts. The table builder checked through the hardware walk (usbpt_dart_walk) and a second walk written from Linux
 * io-pgtable-dart.c's indexing, the register values, and the register sequences over a fake register file (write order, TLB busy, PROTECT, fault, save and restore). */
#include "dbg_test.h"
#include "dbg/dbg_rsmdart.h"
#include "dbg/dbg_region.h"
#include <stdlib.h>
#include <string.h>

#define IOVA 0x10800000000ULL /* the Base the native TADFU header carries */
#define PHYS 0x100230F0000ULL /* DBG_REGION_BASE + DBG_RSMDART_BUF_OFF */
#define TPA 0x10023100000ULL /* DBG_REGION_BASE + DBG_RSMDART_OFF */

static bool walk(const void *t, u64 iova, u64 *pa) { return usbpt_dart_walk(t, RSMDART_TBL_PAGES * RSMDART_PAGE, TPA, iova, pa); }

/* Linux dart_get_index over the TTBR the hardware gets: levels 3, 2, 1 at shifts 36, 25, 14, 11 bits each */
static bool linux_walk(const void *t, u32 ttbr, u64 iova, u64 *out)
{
    u64 tbl = ((u64)(ttbr >> 2)) << 14;

    if (!(ttbr & 1) || tbl != TPA)
        return false;
    for (int level = 3; level >= 1; level--) {
        u64 e = ((const u64 *)((const u8 *)t + (tbl - TPA)))[(iova >> (level * 11 + 3)) & 0x7ff];

        if (!(e & 1))
            return false;
        tbl = (e & 0x3ffffffc00ULL) << 4;
    }
    *out = tbl | (iova & 0x3fff);
    return true;
}

static void *tables(void)
{
    void *t = aligned_alloc(RSMDART_PAGE, RSMDART_TBL_PAGES * RSMDART_PAGE);

    CHECK(t != NULL);
    return t;
}

TEST(build_maps_the_tadfu_base_onto_the_buffer)
{
    u8 *t = tables();
    u64 pa;

    CHECK_EQ(dbg_rsmdart_build(t, TPA, IOVA, PHYS, 0x10000), 0);
    for (u64 off = 0; off < 0x10000; off += 0x4000) {
        CHECK(walk(t, IOVA + off, &pa));
        CHECK_EQ(pa, PHYS + off);
        CHECK(linux_walk(t, dbg_rsmdart_ttbr(TPA), IOVA + off + 0x123, &pa));
        CHECK_EQ(pa, PHYS + off + 0x123);
    }
    CHECK(!walk(t, IOVA + 0x10000, &pa));
    CHECK(!walk(t, IOVA - 0x4000, &pa));
    CHECK(!walk(t, 0x10000000000ULL, &pa));
    CHECK(!linux_walk(t, dbg_rsmdart_ttbr(TPA), IOVA + 0x10000, &pa));
    /* L0 index 0x10, L1 index 0x400 (IOVA 2^40 + 2^35), leaves from 0 */
    CHECK(((u64 *)t)[0x10] & 1);
    CHECK(((u64 *)(t + RSMDART_PAGE))[(IOVA >> 25) & 0x7ff] & 1);
    CHECK_EQ(((u64 *)t)[0x11], 0);
    free(t);
}

TEST(build_entry_forms_are_the_usbpt_ones)
{
    u8 *t = tables();

    CHECK_EQ(dbg_rsmdart_build(t, TPA, IOVA, PHYS, 0x4000), 0);
    CHECK_EQ(((u64 *)t)[0x10], usbpt_dart_tbl(TPA + RSMDART_PAGE));
    CHECK_EQ(((u64 *)(t + RSMDART_PAGE))[(IOVA >> 25) & 0x7ff], usbpt_dart_tbl(TPA + 2 * RSMDART_PAGE));
    CHECK_EQ(((u64 *)(t + 2 * RSMDART_PAGE))[(IOVA >> 14) & 0x7ff], usbpt_dart_pte(PHYS));
    CHECK_EQ(usbpt_dart_pte(PHYS) >> 40, 0xfff); /* subpage end: the whole page */
    free(t);
}

TEST(build_refuses_without_touching_the_tables)
{
    u8 *t = tables();
    u8 *ref = tables();

    memset(t, 0xaa, RSMDART_TBL_PAGES * RSMDART_PAGE);
    memset(ref, 0xaa, RSMDART_TBL_PAGES * RSMDART_PAGE);
    CHECK_EQ(dbg_rsmdart_build(t, TPA, IOVA + 0x1000, PHYS, 0x4000), RSMDART_E_ARG);
    CHECK_EQ(dbg_rsmdart_build(t, TPA, IOVA, PHYS + 0x1000, 0x4000), RSMDART_E_ARG);
    CHECK_EQ(dbg_rsmdart_build(t, TPA, IOVA, PHYS, 0x4001), RSMDART_E_ARG);
    CHECK_EQ(dbg_rsmdart_build(t, TPA, IOVA, PHYS, 0), RSMDART_E_ARG);
    CHECK_EQ(dbg_rsmdart_build(t, TPA + 0x1000, IOVA, PHYS, 0x4000), RSMDART_E_ARG);
    CHECK_EQ(dbg_rsmdart_build(t, TPA, 0x40000000000ULL, PHYS, 0x4000), RSMDART_E_RANGE); /* 2^42 */
    CHECK_EQ(dbg_rsmdart_build(t, TPA, 0x3ffffffc000ULL, PHYS, 0x8000), RSMDART_E_RANGE); /* crosses the 42-bit end */
    CHECK_EQ(dbg_rsmdart_build(t, TPA, IOVA, PHYS, RSMDART_MAX_LEN + 0x4000), RSMDART_E_RANGE); /* over 64 MiB */
    CHECK_EQ(dbg_rsmdart_build(t, TPA, 0xFFFFFFFC000ULL, PHYS, 0x8000), RSMDART_E_RANGE); /* crosses a 64 GiB L1 span (IOVA 2^36 boundary) */
    CHECK_MEM(t, ref, RSMDART_TBL_PAGES * RSMDART_PAGE);
    CHECK_EQ(dbg_rsmdart_build(t, TPA, IOVA + 0x1ffc000, PHYS, 0x8000), 0); /* crosses a 32 MiB span: a second L2 page */
    CHECK_EQ(dbg_rsmdart_build(t, TPA, IOVA + 0x1ffc000, PHYS, 0x4000), 0); /* the last page of a span */
    free(t);
    free(ref);
}

/* the sideload window: 64 MiB of 16 KiB pages, 4096 PTEs, at the physical address of a heap block (16 KiB aligned, not 32 MiB aligned) */
#define WIN_PA 0x10007830000ULL
#define WIN_LEN (64ULL << 20)

static void check_window_map(u64 iova, u64 pa, u64 len, u32 pages)
{
    u8 *t = tables();
    u64 out;
    u32 leaves = 0;

    CHECK_EQ(dbg_rsmdart_tbl_pages(iova, len), pages);
    CHECK_EQ(dbg_rsmdart_build(t, TPA, iova, pa, len), 0);
    for (u64 off = 0; off < len; off += RSMDART_PAGE) {
        CHECK(walk(t, iova + off, &out));
        CHECK_EQ(out, pa + off);
        if (off % (1ULL << 20) == 0x4000) /* sampled Linux-form walk: every MiB, plus an offset inside the page */
            CHECK(linux_walk(t, dbg_rsmdart_ttbr(TPA), iova + off + 0x2a4, &out) && out == pa + off + 0x2a4);
    }
    CHECK(!walk(t, iova + len, &out));
    CHECK(!walk(t, iova - RSMDART_PAGE, &out));
    /* exactly len / 16 KiB leaves, all in the L2 pages (page 2 on), none in the upper levels */
    for (u32 pg = 0; pg < RSMDART_TBL_PAGES; pg++)
        for (u32 i = 0; i < RSMDART_PAGE / 8; i++)
            if (pg >= 2 && (((u64 *)(t + pg * RSMDART_PAGE))[i] & 1))
                leaves++;
    CHECK_EQ(leaves, len / RSMDART_PAGE);
    free(t);
}

TEST(build_maps_the_whole_sideload_window)
{
    check_window_map(IOVA, WIN_PA, WIN_LEN, 4);               /* 4096 PTEs: two L2 pages, 32 KiB */
    check_window_map(IOVA + 0x1ffc000, WIN_PA, WIN_LEN, 5);   /* starts one page before a 32 MiB boundary: three L2 pages */
    check_window_map(IOVA, WIN_PA, WIN_LEN - RSMDART_PAGE, 4);
    check_window_map(IOVA, WIN_PA, 0x1604000, 3);             /* the 23 MiB layout-1 boot object: one L2 page holds 32 MiB */
    check_window_map(IOVA, WIN_PA, 0x3000000, 4);             /* the 48 MiB layout-2 KC object (OB_KC_OBJECT_SIZE): two L2 pages */
    check_window_map(IOVA, WIN_PA, 0x4000, 3);
}

TEST(table_pages_for_a_range)
{
    CHECK_EQ(dbg_rsmdart_tbl_pages(IOVA, 0), 0);
    CHECK_EQ(dbg_rsmdart_tbl_pages(IOVA, WIN_LEN), 4);
    CHECK_EQ(dbg_rsmdart_tbl_pages(IOVA + 0x4000, WIN_LEN), 5);
    CHECK_EQ(dbg_rsmdart_tbl_pages(IOVA, WIN_LEN + 1), 0);
    CHECK_EQ(dbg_rsmdart_tbl_pages(0x40000000000ULL - WIN_LEN, WIN_LEN), 4); /* ends at 2^42 */
    CHECK_EQ(dbg_rsmdart_tbl_pages(0x40000000000ULL - WIN_LEN + 0x4000, WIN_LEN), 0);
    CHECK(RSMDART_TBL_PAGES >= 2 + 3); /* the worst a RSMDART_MAX_LEN range needs */
    for (u64 start = 0; start < (1ULL << 25); start += 0x1ffc000) /* every start inside a span: never above the reserved pages */
        CHECK(dbg_rsmdart_tbl_pages(IOVA + start, WIN_LEN) <= RSMDART_TBL_PAGES);
}

/* the publish sequence: a write log over header offsets */
struct hlog {
    u32 off[16], val[16], n, fail_at;
};

static int h_wr(void *c, u32 off, u32 v)
{
    struct hlog *l = c;

    if (l->n == l->fail_at)
        return 1;
    l->off[l->n] = off;
    l->val[l->n++] = v;
    return 0;
}

TEST(publish_writes_the_header_in_order_tag_last_doorbell_after)
{
    struct hlog l = {{0}, {0}, 0, 99};
    static const u32 off[8] = {0x800, 0x404, 0x408, 0x40C, 0x410, 0x414, 0x400, 0x800};
    static const u32 val[8] = {1, 0x10001, 0x4000000, 0x4000, 0, 0x108, 0x61444655, 3};

    CHECK_EQ(dbg_rsmdart_publish(h_wr, &l, IOVA, 0x4000000, 0x4000), 0);
    CHECK_EQ(l.n, 8);
    CHECK_MEM(l.off, off, sizeof off);
    CHECK_MEM(l.val, val, sizeof val);
    CHECK_EQ(RSMDART_HDR_BASE + 0x800, 0x288825800ULL); /* the rsm-wake-6/7 doorbell */
    CHECK_EQ(RSMDART_HDR_BASE + 0x400, 0x288825400ULL);
    /* the same words the gadget block advertises (dbg_sideload.h) and rsm-dart-2 wrote by hand: capacity and transfer follow the arguments, the base splits at 32 bits */
    l.n = 0;
    CHECK_EQ(dbg_rsmdart_publish(h_wr, &l, 0x10812344000ULL, 0x1604000, 0x100000), 0);
    CHECK_EQ(l.val[2], 0x1604000);
    CHECK_EQ(l.val[3], 0x100000);
    CHECK_EQ(l.val[4], 0x12344000);
    CHECK_EQ(l.val[5], 0x108);
}

TEST(publish_refuses_bad_arguments_and_stops_at_a_fault)
{
    struct hlog l = {{0}, {0}, 0, 99};

    CHECK_EQ(dbg_rsmdart_publish(h_wr, &l, IOVA + 0x1000, 0x4000000, 0x4000), RSMDART_E_ARG); /* not 16 KiB aligned */
    CHECK_EQ(dbg_rsmdart_publish(h_wr, &l, 0x40000000000ULL, 0x4000000, 0x4000), RSMDART_E_ARG); /* 2^42 */
    CHECK_EQ(dbg_rsmdart_publish(h_wr, &l, IOVA, 0, 0x4000), RSMDART_E_ARG);
    CHECK_EQ(dbg_rsmdart_publish(h_wr, &l, IOVA, 0x4000000, 0), RSMDART_E_ARG);
    CHECK_EQ(l.n, 0); /* nothing written for any of them */
    l.fail_at = 6; /* the tag write faults: neither the tag nor the doorbell follows */
    CHECK_EQ(dbg_rsmdart_publish(h_wr, &l, IOVA, 0x4000000, 0x4000), RSMDART_E_FAULT);
    CHECK_EQ(l.n, 6);
    CHECK(l.off[5] != 0x400);
}

TEST(window_and_record_helpers)
{
    CHECK(dbg_rsmdart_in_window(PHYS, 0x10000, PHYS, 0x10000));
    CHECK(dbg_rsmdart_in_window(PHYS, 0x10000, PHYS + 0xfffc, 4));
    CHECK(!dbg_rsmdart_in_window(PHYS, 0x10000, PHYS + 0xfffc, 5));
    CHECK(!dbg_rsmdart_in_window(PHYS, 0x10000, PHYS - 4, 8));
    CHECK(!dbg_rsmdart_in_window(PHYS, 0x10000, PHYS, 0));
    CHECK(!dbg_rsmdart_in_window(PHYS, 0x10000, ~0ULL - 2, 8)); /* no overflow wrap */
    /* rsm-wake: rec after the push 0x124f 0 0x108 and before 000f0149 ff0d4893 000003cd */
    CHECK_EQ(dbg_rsmdart_rec_iova(0, 0x108), IOVA);
    CHECK(dbg_rsmdart_rec_in_aperture(IOVA));
    CHECK(dbg_rsmdart_rec_in_aperture(dbg_rsmdart_rec_iova(0xff0d4893, 0x3cd))); /* the before record is in the aperture too (unaligned, 0x3cdff0d4893): in_aperture alone does not tell fresh from stale; compare before and after */
    CHECK(!dbg_rsmdart_rec_in_aperture(0x10000000000ULL - 1));
    CHECK(!dbg_rsmdart_rec_in_aperture(0x40000000000ULL));
}

TEST(register_values)
{
    CHECK_EQ(dbg_rsmdart_ttbr(TPA), (u32)(((TPA >> 14) << 2) | 1));
    CHECK_EQ(dbg_rsmdart_ttbr(0x4000), 0x5);
    CHECK_EQ(dbg_rsmdart_tcr_translate(), 0x9); /* TRANSLATE_ENABLE | FOUR_LEVEL */
    CHECK_EQ(RSMDART_TCR_BYPASS, 0x6); /* BYPASS_DART | BYPASS_DAPF */
    CHECK_EQ(RSMDART_OFF_TCR, 0x1000);
    CHECK_EQ(RSMDART_OFF_TTBR, 0x1400);
    CHECK_EQ(RSMDART_OFF_ERROR, 0x100);
    CHECK_EQ(RSMDART_OFF_ERROR_ADDR_LO, 0x170);
    CHECK_EQ(RSMDART_OFF_ERROR_ADDR_HI, 0x174);
    CHECK_EQ(RSMDART_OFF_ENABLE, 0xc00);
    CHECK_EQ(RSMDART_OFF_TLB_CMD, 0x80);
    CHECK_EQ(RSMDART_BASE + RSMDART_OFF_TCR, 0x2889A1000ULL);
    CHECK_EQ(RSMDART_BASE + RSMDART_OFF_TTBR, 0x2889A1400ULL);
    CHECK_EQ(RSMDART_BASE + RSMDART_OFF_ERROR, 0x2889A0100ULL);
    CHECK_EQ(RSMDART_BASE + RSMDART_OFF_ERROR_ADDR_LO, 0x2889A0170ULL);
}

TEST(region_slots_are_free_and_aligned)
{
    CHECK_EQ(TPA, DBG_REGION_BASE + DBG_RSMDART_OFF);
    CHECK_EQ(PHYS, DBG_REGION_BASE + DBG_RSMDART_BUF_OFF);
    CHECK_EQ(DBG_RSMDART_OFF & 0x3fff, 0);
    CHECK_EQ(DBG_RSMDART_BUF_OFF & 0x3fff, 0);
    CHECK(DBG_RSMDART_BUF_OFF >= DBG_LINK_END);
    CHECK_EQ(DBG_RSMDART_TBL_SIZE, RSMDART_TBL_PAGES * RSMDART_PAGE);
    CHECK(DBG_RSMDART_BUF_OFF + DBG_RSMDART_BUF_SIZE <= DBG_RSMDART_OFF);
    CHECK(DBG_RSMDART_OFF + DBG_RSMDART_TBL_SIZE <= DBG_RSP2_OFF);
    CHECK_EQ(RSMDART_TBL_PAGES * RSMDART_PAGE, 0x14000); /* L0 + L1 + 3 L2 (32 KiB of leaves for 64 MiB, one more page for a start off a 32 MiB boundary) */
}

/* a fake dart: registers by offset, a write log, a TLB command that stays busy for a few reads, an optional PROTECT, an optional fault */
struct fake {
    u32 reg[0x9000 / 4];
    u32 log_off[32], log_val[32], n;
    int busy_reads, busy_left;
    bool protect, fault_all, never_idle;
};

static int f_rd(void *c, u32 off, u32 *v)
{
    struct fake *f = c;

    if (f->fault_all)
        return 1;
    if (off == RSMDART_OFF_TLB_CMD && (f->busy_left > 0 || f->never_idle)) {
        f->busy_left--;
        *v = RSMDART_TLB_BUSY;
        return 0;
    }
    *v = f->reg[off / 4];
    return 0;
}

static int f_wr(void *c, u32 off, u32 v)
{
    struct fake *f = c;

    if (f->fault_all)
        return 1;
    if (f->n < 32) {
        f->log_off[f->n] = off;
        f->log_val[f->n++] = v;
    }
    if (off == RSMDART_OFF_TLB_CMD) {
        f->busy_left = f->busy_reads;
        return 0;
    }
    if (f->protect && (off >= RSMDART_OFF_TCR || off >= RSMDART_OFF_TTBR))
        return 0;
    if (off >= RSMDART_OFF_ENABLE && off < RSMDART_OFF_DISABLE)
        f->reg[off / 4] |= v;
    else if (off >= RSMDART_OFF_DISABLE && off < RSMDART_OFF_DISABLE + 0x20)
        f->reg[(off - RSMDART_OFF_DISABLE + RSMDART_OFF_ENABLE) / 4] &= ~v;
    else
        f->reg[off / 4] = v;
    return 0;
}

TEST(program_translate_orders_writes_and_flushes_last)
{
    static struct fake f;
    struct dbg_rsmdart_saved st = {0};

    memset(&f, 0, sizeof f);
    f.busy_reads = 3;
    f.reg[RSMDART_OFF_TCR / 4] = 0x4;
    f.reg[RSMDART_OFF_TTBR / 4] = 0x1235;
    CHECK_EQ(dbg_rsmdart_program(f_rd, f_wr, &f, &st, 0, dbg_rsmdart_tcr_translate(), dbg_rsmdart_ttbr(TPA), true), 0);
    CHECK_EQ(f.n, 4);
    CHECK_EQ(f.log_off[0], RSMDART_OFF_TTBR);
    CHECK_EQ(f.log_val[0], dbg_rsmdart_ttbr(TPA));
    CHECK_EQ(f.log_off[1], RSMDART_OFF_TCR);
    CHECK_EQ(f.log_val[1], 0x9);
    CHECK_EQ(f.log_off[2], RSMDART_OFF_ENABLE);
    CHECK_EQ(f.log_val[2], 1);
    CHECK_EQ(f.log_off[3], RSMDART_OFF_TLB_CMD);
    CHECK_EQ(f.log_val[3], 0x100); /* FLUSH_SID, sid 0 */
    CHECK(st.valid && st.sid == 0 && st.tcr == 0x4 && st.ttbr == 0x1235 && st.enable_bit == 0);
    CHECK_EQ(f.busy_left, 0); /* it polled until the busy bit cleared */
}

TEST(program_sid_and_bypass_leave_ttbr_alone)
{
    static struct fake f;
    struct dbg_rsmdart_saved st = {0};

    memset(&f, 0, sizeof f);
    f.reg[RSMDART_OFF_TTBR / 4 + 2] = 0x77;
    CHECK_EQ(dbg_rsmdart_program(f_rd, f_wr, &f, &st, 2, RSMDART_TCR_BYPASS, 0, false), 0);
    CHECK_EQ(f.reg[RSMDART_OFF_TCR / 4 + 2], 0x6);
    CHECK_EQ(f.reg[RSMDART_OFF_TTBR / 4 + 2], 0x77);
    CHECK_EQ(f.reg[RSMDART_OFF_ENABLE / 4], 4);
    for (u32 i = 0; i < f.n; i++)
        CHECK(f.log_off[i] != RSMDART_OFF_TTBR + 8);
    CHECK_EQ(f.log_val[f.n - 1], 0x102);
    CHECK_EQ(dbg_rsmdart_program(f_rd, f_wr, &f, &st, 16, RSMDART_TCR_BYPASS, 0, false), RSMDART_E_ARG); /* sid out of range */
    CHECK_EQ(dbg_rsmdart_program(f_rd, f_wr, &f, &st, 15, RSMDART_TCR_BYPASS, 0, false), 0);
    CHECK_EQ(f.reg[RSMDART_OFF_TCR / 4 + 15], 0x6);
}

TEST(restore_writes_the_first_originals_back)
{
    static struct fake f;
    struct dbg_rsmdart_saved st = {0};

    memset(&f, 0, sizeof f);
    f.reg[RSMDART_OFF_TCR / 4] = 0x4;
    f.reg[RSMDART_OFF_TTBR / 4] = 0x1235;
    CHECK_EQ(dbg_rsmdart_restore(f_rd, f_wr, &f, &st), RSMDART_E_ARG);
    CHECK_EQ(dbg_rsmdart_program(f_rd, f_wr, &f, &st, 0, 0x9, dbg_rsmdart_ttbr(TPA), true), 0);
    CHECK_EQ(dbg_rsmdart_program(f_rd, f_wr, &f, &st, 0, RSMDART_TCR_BYPASS, 0, false), 0); /* a second program keeps the first originals */
    CHECK_EQ(st.tcr, 0x4);
    CHECK_EQ(st.ttbr, 0x1235);
    CHECK_EQ(dbg_rsmdart_restore(f_rd, f_wr, &f, &st), 0);
    CHECK_EQ(f.reg[RSMDART_OFF_TCR / 4], 0x4);
    CHECK_EQ(f.reg[RSMDART_OFF_TTBR / 4], 0x1235);
    CHECK_EQ(f.reg[RSMDART_OFF_ENABLE / 4], 0); /* it was off before, it is off again */
    CHECK(!st.valid);
    /* a stream that was already enabled stays enabled */
    memset(&f, 0, sizeof f);
    f.reg[RSMDART_OFF_ENABLE / 4] = 1;
    CHECK_EQ(dbg_rsmdart_program(f_rd, f_wr, &f, &st, 0, 0x9, 0x5, true), 0);
    CHECK_EQ(dbg_rsmdart_restore(f_rd, f_wr, &f, &st), 0);
    CHECK_EQ(f.reg[RSMDART_OFF_ENABLE / 4], 1);
}

TEST(program_reports_protect_fault_and_stuck_tlb)
{
    static struct fake f;
    struct dbg_rsmdart_saved st = {0};

    memset(&f, 0, sizeof f);
    f.protect = true;
    CHECK_EQ(dbg_rsmdart_program(f_rd, f_wr, &f, &st, 0, 0x9, 0x5, true), RSMDART_E_READBACK);
    memset(&f, 0, sizeof f);
    memset(&st, 0, sizeof st);
    f.fault_all = true;
    CHECK_EQ(dbg_rsmdart_program(f_rd, f_wr, &f, &st, 0, 0x9, 0x5, true), RSMDART_E_FAULT);
    CHECK(!st.valid);
    memset(&f, 0, sizeof f);
    f.never_idle = true;
    CHECK_EQ(dbg_rsmdart_program(f_rd, f_wr, &f, &st, 0, 0x9, 0x5, true), RSMDART_E_TLB);
}

TEST(diag_prints_every_word_and_the_saved_originals)
{
    static struct fake f;
    struct dbg_rsmdart_saved st[RSMDART_MAX_SID] = {{0}};
    char buf[4096];
    size_t n;

    memset(&f, 0, sizeof f);
    f.reg[RSMDART_OFF_ERROR / 4] = 0x80000010;
    f.reg[RSMDART_OFF_ERROR_ADDR_HI / 4] = 0x108;
    f.reg[RSMDART_OFF_TCR / 4 + 1] = 0x9;
    f.reg[RSMDART_OFF_TCR / 4 + 15] = 0x1;
    f.reg[RSMDART_OFF_ERROR_MASK / 4] = 0x40;
    f.reg[0x1c4 / 4] = 0xdead;
    f.reg[RSMDART_OFF_REC / 4] = 0x124f;
    f.reg[RSMDART_OFF_REC / 4 + 2] = 0x108;
    f.reg[RSMDART_OFF_PARAMS3 / 4] = 0x002a0000;
    st[0] = (struct dbg_rsmdart_saved){.valid = 1, .sid = 0, .tcr = 4, .ttbr = 0x1235, .enable_bit = 0};
    st[5] = (struct dbg_rsmdart_saved){.valid = 1, .sid = 5, .tcr = 1, .ttbr = 0, .enable_bit = 1};
    n = dbg_rsmdart_format_diag(f_rd, &f, st, buf, sizeof buf);
    CHECK_EQ(n, strlen(buf));
    CHECK(strstr(buf, "rsmdart: base=0x2889a0000 params3=0x002a0000 (va_width=42"));
    CHECK(strstr(buf, "error=0x80000010 error_disable=0x00000040 addr_hi=0x00000108 addr_lo=0x00000000"));
    CHECK(strstr(buf, "rsmdart: sid1 tcr=0x00000009 ttbr=0x00000000"));
    CHECK(strstr(buf, "rsmdart: sid15 tcr=0x00000001"));
    CHECK(strstr(buf, "error_disable=0x00000040"));
    CHECK(strstr(buf, " 1c4=0000dead "));
    CHECK(strstr(buf, "(va_width=42 pa_width=0)"));
    CHECK(strstr(buf, "rsmdart: saved sid5 tcr=0x00000001 ttbr=0x00000000 enabled=1"));
    CHECK(strstr(buf, "rsmdart: rec 0000124f 00000000 00000108 00000000 00000000\n"));
    CHECK(strstr(buf, "rsmdart: rec flags=0x124f iova=0x10800000000 in_aperture=1 "));
    CHECK(strstr(buf, "rsmdart: saved sid0 tcr=0x00000004 ttbr=0x00001235 enabled=0"));
    n = dbg_rsmdart_format_diag(f_rd, &f, NULL, buf, sizeof buf);
    CHECK(!strstr(buf, "saved sid"));
    f.fault_all = true;
    dbg_rsmdart_format_diag(f_rd, &f, NULL, buf, sizeof buf);
    CHECK(strstr(buf, "params3=<fault>"));
    CHECK(strstr(buf, "rec <fault> <fault> <fault> <fault> <fault>"));
    n = dbg_rsmdart_format_diag(f_rd, &f, NULL, buf, 40);
    CHECK_EQ(n, strlen(buf));
    CHECK_EQ(buf[n - 1], '\n');
    CHECK_EQ(dbg_rsmdart_format_diag(f_rd, &f, NULL, buf, 0), 0);
}
