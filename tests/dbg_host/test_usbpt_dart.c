// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* usbpt_dart.c: the identity DART table over a RAM window with EL2-owned holes, checked through the hardware walk.
 * Four levels (TTBR -> L0 -> L1 -> L2 -> 16K leaf), the T8110 form with TCR FOUR_LEVEL set, as Linux io-pgtable-dart.c builds it for ias 42. */
#include "dbg_test.h"
#include "usbpt_dart.h"
#include <stdlib.h>
#include <string.h>

#define B 0x10000000000ULL
#define PA0 0x8000000000ULL
/* Gate P1 run 2: the window the M5 reports */
#define WB 0x10110000000ULL
#define WS 0xa58a00000ULL

static struct usbpt_dart_plan p;
static u64 pa;

static void *table(const struct usbpt_range *h, u32 n, u64 base, u64 size)
{
    CHECK(usbpt_dart_plan(base, size, h, n, &p) == 0);
    void *buf = aligned_alloc(USBPT_DART_PAGE, p.bytes);
    CHECK(usbpt_dart_build(&p, h, n, buf, p.bytes, PA0) == 0);
    return buf;
}

/* Independent oracle: the walk exactly as Linux io-pgtable-dart.c indexes it (dart_get_index: iova >> (level * bits_per_level + ilog2(8)),
 * bits_per_level = pg_shift - ilog2(8) = 11, pg_shift 14, data->levels 4, tbl_bits 0), reading the table through the TTBR value the hardware gets. */
static bool linux_walk(const void *buf, u64 buf_pa, u64 ttbr, u64 iova, u64 *out)
{
    const int pg_shift = 14, bpl = pg_shift - 3;
    u64 root = ((ttbr >> 2) << 14);
    if (!(ttbr & 1) || root != buf_pa || (iova >> (4 * bpl + 3)))
        return false;
    u64 tbl = root;
    for (int level = 3; level >= 1; level--) {
        u64 e = ((const u64 *)((const u8 *)buf + (tbl - buf_pa)))[(iova >> (level * bpl + 3)) & ((1 << bpl) - 1)];
        if (!(e & 1))
            return false;
        u64 next = (e & 0x3ffffffc00ULL) << 4;
        if (level == 1) {
            *out = next | (iova & 0x3fff);
            return true;
        }
        tbl = next;
    }
    return false;
}

TEST(dart_pte_format)
{
    /* leaf: T8110 PTE with the whole-page subpage field (END 0xfff at 51:40, START 0); table pointer: bare, as Linux dart_install_table and iBoot write it */
    CHECK(usbpt_dart_pte(0x10000004000ULL) == ((0xfffULL << 40) | ((0x10000004000ULL >> 4) & 0x3ffffffc00ULL) | 1));
    CHECK(usbpt_dart_tbl(0x10000004000ULL) == (((0x10000004000ULL >> 4) & 0x3ffffffc00ULL) | 1));
    CHECK((usbpt_dart_tbl(0x10000004000ULL) >> 38) == 0);
}

TEST(dart_table_entries_bare)
{
    /* the L0 and L1 entries are bare table pointers, the L2 entries keep the leaf form */
    void *buf = table(NULL, 0, B, 0x4000000);
    const u64 *l0 = buf, *l1 = (const u64 *)((const u8 *)buf + USBPT_DART_PAGE), *l2 = (const u64 *)((const u8 *)buf + 2 * USBPT_DART_PAGE);
    CHECK(l0[(B >> 36) & 0x7ff] == (((PA0 + USBPT_DART_PAGE) >> 4 & 0x3ffffffc00ULL) | 1));
    CHECK(l1[(B >> 25) & 0x7ff] == (((PA0 + 2 * USBPT_DART_PAGE) >> 4 & 0x3ffffffc00ULL) | 1));
    CHECK(l2[0] == (0xfffULL << 40 | (B >> 4 & 0x3ffffffc00ULL) | 1));
    CHECK(usbpt_dart_walk(buf, p.bytes, PA0, B, &pa) && pa == B);
    CHECK(linux_walk(buf, PA0, usbpt_dart_ttbr(PA0), B, &pa) && pa == B);
    free(buf);
}

TEST(dart_walk_bounded)
{
    /* a table pointer that leaves the buffer is refused: shrink the size under the last L2 page, and aim an L1 entry past the end */
    void *buf = table(NULL, 0, B, 0x4000000);
    u64 last = B + 0x4000000 - 0x4000;
    CHECK(usbpt_dart_walk(buf, p.bytes, PA0, last, &pa) && pa == last);
    CHECK(!usbpt_dart_walk(buf, p.bytes - USBPT_DART_PAGE, PA0, last, &pa));
    CHECK(usbpt_dart_walk(buf, p.bytes - USBPT_DART_PAGE, PA0, B, &pa)); /* the first L2 page is still inside */
    CHECK(!usbpt_dart_walk(buf, 0, PA0, B, &pa));
    u64 *l1 = (u64 *)((u8 *)buf + USBPT_DART_PAGE);
    l1[(B >> 25) & 0x7ff] = usbpt_dart_tbl(PA0 + p.bytes + 8 * USBPT_DART_PAGE);
    CHECK(!usbpt_dart_walk(buf, p.bytes, PA0, B, &pa));
    free(buf);
}

TEST(dart_levels_match_linux)
{
    /* io-pgtable-dart.c dart_alloc_pgtable for 16K pages, ias 42: bits_per_level 11, va_bits 28, levels 3 (+ the table level = 4), tbl_bits 0 */
    const int pg_shift = 14, bpl = pg_shift - 3, va_bits = 42 - pg_shift;
    int levels = (va_bits + bpl - 1) / bpl;
    CHECK(bpl == 11 && levels == 3 && va_bits - bpl * levels < 0);
    CHECK(USBPT_DART_IDX_BITS == bpl);
    CHECK(USBPT_DART_L2_SHIFT == 1 * bpl + 3); /* iova[24:14] */
    CHECK(USBPT_DART_L1_SHIFT == 2 * bpl + 3); /* iova[35:25] */
    CHECK(USBPT_DART_L0_SHIFT == 3 * bpl + 3); /* iova[46:36], the hardware's 42-bit VA width ends it at bit 41 */
    CHECK(USBPT_DART_VA_BITS == 42);
    CHECK(USBPT_DART_ENTRIES == (1u << bpl));
}

TEST(dart_tcr_ttbr)
{
    /* apple-dart.c: DART_T8110_TCR_TRANSLATE_ENABLE BIT(0), DART_T8110_TCR_FOUR_LEVEL BIT(3); TTBR = VALID BIT(0) | (pa >> 14) << 2 */
    CHECK(USBPT_DART_TCR_TRANSLATE == 1 && USBPT_DART_TCR_FOUR_LEVEL == 8);
    CHECK(USBPT_DART_TCR == 9);
    CHECK(usbpt_dart_ttbr(0x8000004000ULL) == ((0x8000004000ULL >> 14) << 2 | 1));
    CHECK(usbpt_dart_ttbr(PA0) == (PA0 >> 12 | 1));
}

TEST(dart_identity)
{
    CHECK(usbpt_dart_plan(B, 0x4000000, NULL, 0, &p) == 0 && p.l1_count == 1 && p.l2_count == 2 && p.bytes == 4 * 0x4000);
    void *buf = table(NULL, 0, B, 0x4000000);
    for (u64 a = B; a < B + 0x4000000; a += 0x4000) {
        CHECK(usbpt_dart_walk(buf, p.bytes, PA0, a, &pa) && pa == a);
        CHECK(linux_walk(buf, PA0, usbpt_dart_ttbr(PA0), a, &pa) && pa == a);
    }
    CHECK(!usbpt_dart_walk(buf, p.bytes, PA0, B - 0x4000, &pa));
    CHECK(!usbpt_dart_walk(buf, p.bytes, PA0, B + 0x4000000, &pa));
    free(buf);
}

TEST(dart_measured_window)
{
    /* the M5 window: base 0x10110000000 size 0xa58a00000, 1325 L2 tables, one L1, one L0 */
    CHECK(usbpt_dart_plan(WB, WS, NULL, 0, &p) == 0);
    CHECK(p.l1_count == 1 && p.l2_count == 1325);
    CHECK(p.bytes == (2 + 1325) * 0x4000ULL && p.bytes == 21741568ULL && p.bytes <= (24ULL << 20));
    CHECK(WB >> USBPT_DART_L0_SHIFT == 0x10 && (WB + WS - 1) >> USBPT_DART_L0_SHIFT == 0x10);
    void *buf = table(NULL, 0, WB, WS);
    u64 in[] = {WB, WB + 0x4000, WB + WS / 2 - WS / 2 % 0x4000, WB + 0x2000000, WB + WS - 0x4000};
    for (int i = 0; i < 5; i++) {
        CHECK(usbpt_dart_walk(buf, p.bytes, PA0, in[i], &pa) && pa == in[i]);
        CHECK(linux_walk(buf, PA0, usbpt_dart_ttbr(PA0), in[i], &pa) && pa == in[i]);
        CHECK(usbpt_dart_walk(buf, p.bytes, PA0, in[i] + 0x123, &pa) && pa == in[i] + 0x123);
    }
    u64 out[] = {WB - 0x4000, WB + WS, WB + WS + 0x4000, WB ^ (1ULL << 36), WB | (1ULL << 41), WB & ~(1ULL << 40), WB | (1ULL << 42),
                WB | (1ULL << 47), WB | (1ULL << 63)}; /* bits 47 and up alias onto the 11-bit L0 index unless the walk refuses them */
    for (int i = 0; i < 9; i++) {
        CHECK(!usbpt_dart_walk(buf, p.bytes, PA0, out[i], &pa));
        CHECK(!linux_walk(buf, PA0, usbpt_dart_ttbr(PA0), out[i], &pa));
    }
    /* the first L0 entry used is index 0x10 and nothing else is */
    const u64 *l0 = buf;
    for (u32 i = 0; i < USBPT_DART_ENTRIES; i++)
        CHECK(((l0[i] & 1) != 0) == (i == 0x10));
    free(buf);
}

TEST(dart_two_slices)
{
    /* a window across a 64 GiB boundary needs two L1 pages under one L0 */
    u64 base = B + (64ULL << 30) - 0x2000000, size = 0x4000000;
    CHECK(usbpt_dart_plan(base, size, NULL, 0, &p) == 0 && p.l1_count == 2 && p.l2_count == 2 && p.bytes == 5 * 0x4000);
    void *buf = table(NULL, 0, base, size);
    for (u64 a = base; a < base + size; a += 0x4000) {
        CHECK(usbpt_dart_walk(buf, p.bytes, PA0, a, &pa) && pa == a);
        CHECK(linux_walk(buf, PA0, usbpt_dart_ttbr(PA0), a, &pa) && pa == a);
    }
    CHECK(!usbpt_dart_walk(buf, p.bytes, PA0, base - 0x4000, &pa) && !usbpt_dart_walk(buf, p.bytes, PA0, base + size, &pa));
    free(buf);
}

TEST(dart_hole_round)
{
    struct usbpt_range h[] = {{B + 0x5000, 0x1000}, {B + 0x17fff, 2}};
    void *buf = table(h, 2, B, 0x4000000);
    CHECK(usbpt_dart_walk(buf, p.bytes, PA0, B, &pa));
    CHECK(!usbpt_dart_walk(buf, p.bytes, PA0, B + 0x4000, &pa));
    CHECK(usbpt_dart_walk(buf, p.bytes, PA0, B + 0x8000, &pa));
    CHECK(usbpt_dart_walk(buf, p.bytes, PA0, B + 0x10000, &pa));
    CHECK(!usbpt_dart_walk(buf, p.bytes, PA0, B + 0x14000, &pa));
    CHECK(!usbpt_dart_walk(buf, p.bytes, PA0, B + 0x18000, &pa));
    CHECK(usbpt_dart_walk(buf, p.bytes, PA0, B + 0x1c000, &pa));
    CHECK(p.hole_pages == 3 && p.mapped_pages == 0x4000000 / 0x4000 - 3);
    free(buf);
}

TEST(dart_hole_outside_ignored)
{
    struct usbpt_range h[] = {{B - 0x10000, 0x8000}, {B + 0x4000000, 0x4000}};
    CHECK(usbpt_dart_plan(B, 0x4000000, h, 2, &p) == 0 && p.hole_pages == 0 && p.mapped_pages == 0x4000000 / 0x4000);
}

TEST(dart_big_window)
{
    u64 size = 48ULL << 30;
    CHECK(usbpt_dart_plan(B, size, NULL, 0, &p) == 0 && p.l1_count == 1 && p.l2_count == 1536 && p.bytes == 0x1800000 + 2 * 0x4000);
    void *buf = table(NULL, 0, B, size);
    u64 at[] = {B, B + size / 2, B + size - 0x4000};
    for (int i = 0; i < 3; i++) {
        CHECK(usbpt_dart_walk(buf, p.bytes, PA0, at[i], &pa) && pa == at[i]);
        CHECK(linux_walk(buf, PA0, usbpt_dart_ttbr(PA0), at[i], &pa) && pa == at[i]);
        /* IOVA bits below 42 are all significant now: the old 36-bit alias must not translate */
        CHECK(!usbpt_dart_walk(buf, p.bytes, PA0, at[i] & 0xfffffffffULL, &pa));
        CHECK(!usbpt_dart_walk(buf, p.bytes, PA0, at[i] | (1ULL << 42), &pa));
    }
    free(buf);
    CHECK(usbpt_dart_plan(B + 0x4000, 0x2000000, NULL, 0, &p) == 0 && p.l2_count == 2);
}

TEST(dart_refuse_align)
{
    CHECK(usbpt_dart_plan(B + 1, 0x4000, NULL, 0, &p) == USBPT_DART_E_ALIGN);
    CHECK(usbpt_dart_plan(B, 0x4001, NULL, 0, &p) == USBPT_DART_E_ALIGN);
    CHECK(usbpt_dart_plan(B, 0, NULL, 0, &p) == USBPT_DART_E_ALIGN);
}

TEST(dart_refuse_window)
{
    CHECK(usbpt_dart_plan(B, (64ULL << 30) + 0x4000, NULL, 0, &p) == USBPT_DART_E_WINDOW);
    CHECK(usbpt_dart_plan(B + 0x4000, 64ULL << 30, NULL, 0, &p) == 0 && p.l1_count == 2); /* no aliasing any more: an L0 entry per 64 GiB */
    CHECK(usbpt_dart_plan(B, 64ULL << 30, NULL, 0, &p) == 0);
    /* the DART's 42-bit VA width is the end of the window */
    CHECK(usbpt_dart_plan((1ULL << 42) - 0x4000, 0x4000, NULL, 0, &p) == 0);
    CHECK(usbpt_dart_plan((1ULL << 42) - 0x4000, 0x8000, NULL, 0, &p) == USBPT_DART_E_WINDOW);
    CHECK(usbpt_dart_plan(1ULL << 42, 0x4000, NULL, 0, &p) == USBPT_DART_E_WINDOW);
}

TEST(dart_refuse_no_pages)
{
    struct usbpt_range h[] = {{B - 0x4000, 0x4000000 + 0x8000}};
    CHECK(usbpt_dart_plan(B, 0x4000000, h, 1, &p) == USBPT_DART_E_NO_PAGES);
}

TEST(dart_refuse_buf_holes)
{
    struct usbpt_range h[USBPT_DART_MAX_HOLES + 1] = {{0}};
    static u8 buf[4 * 0x4000] __attribute__((aligned(0x4000)));
    CHECK(usbpt_dart_plan(B, 0x4000000, NULL, 0, &p) == 0);
    CHECK(usbpt_dart_build(&p, NULL, 0, buf, p.bytes - 1, PA0) == USBPT_DART_E_BUF);
    CHECK(usbpt_dart_plan(B, 0x4000000, h, USBPT_DART_MAX_HOLES + 1, &p) == USBPT_DART_E_HOLES);
}

/* nine unaligned EL2 ranges, named after their owners */
static const struct usbpt_range s2[] = {
    {B + 0x100, 0x2000},   /* vcpu reservation */
    {B + 0x40100, 0x3000}, /* s2 tables */
    {B + 0x80010, 0x100},  /* vans mediator */
    {B + 0xc0010, 0x100},  /* nvme mediator */
    {B + 0x100010, 0x8000}, /* input stacks */
    {B + 0x140010, 0x4000}, /* input rings */
    {B + 0x180010, 0x20},  /* vgic pages */
    {B + 0x1c0000, 0x10000}, /* debug region */
    {B + 0x200000, 0x4000}, /* table pages */
};
#define RINGS 5

static u32 round_holes(struct usbpt_range *d, int skip)
{
    u32 n = 0;
    for (u32 i = 0; i < 9; i++) {
        if ((int)i == skip)
            continue;
        d[n].base = s2[i].base & ~0x3fffULL;
        d[n].size = ((s2[i].base + s2[i].size + 0x3fff) & ~0x3fffULL) - d[n].base;
        n++;
    }
    return n;
}

TEST(dart_holes_cover)
{
    struct usbpt_range d[9];
    u32 n = round_holes(d, -1);
    CHECK(usbpt_dart_holes_cover(s2, 9, d, n) == 0);
    n = round_holes(d, RINGS);
    CHECK(usbpt_dart_holes_cover(s2, 9, d, n) == 1 + RINGS);
    n = round_holes(d, -1);
    d[1].size -= 0x4000; /* one page short of the s2 tables' rounded end */
    CHECK(usbpt_dart_holes_cover(s2, 9, d, n) == 2);
}

TEST(dart_launch_check)
{
    struct usbpt_range d[9];
    u32 n = round_holes(d, -1);
    void *buf = table(d, n, B, 0x1000000);
    CHECK(usbpt_dart_mapped_in(buf, p.bytes, PA0, s2, 9) == 0);
    free(buf);
    n = round_holes(d, RINGS);
    buf = table(d, n, B, 0x1000000);
    CHECK(usbpt_dart_mapped_in(buf, p.bytes, PA0, &s2[RINGS], 1) == 2);
    free(buf);
}

/* The second DART instance (dart-usb<N> reg[0]) of a port: Gate drd2 HSE (r6) found its fault record there with the guest's IOVA, the instance having no
 * table. The helper installs the identity table on a stream that has none and refuses one that has. */
struct fake_dart {
    u32 reg[0x4000 / 4];
    u32 log[16][2];
    u32 n;
};

static u32 fd_rd(void *c, u32 off) { return ((struct fake_dart *)c)->reg[off / 4]; }
static void fd_wr(void *c, u32 off, u32 v)
{
    struct fake_dart *d = c;
    d->reg[off / 4] = v;
    d->log[d->n][0] = off;
    d->log[d->n++][1] = v;
}

TEST(dart_sid_install)
{
    struct fake_dart d;
    u64 tpa = 0x1000f000000ULL;

    memset(&d, 0, sizeof d);
    d.reg[0x1000 / 4] = 1; /* what the unprogrammed instance reads: TCR 1, TTBR garbage with the valid bit clear */
    d.reg[0x1400 / 4] = 0x2c6de9e8;
    CHECK_EQ(usbpt_dart_sid_install(fd_rd, fd_wr, &d, 0, tpa), 0);
    CHECK_EQ(d.n, 4);
    CHECK_EQ(d.log[0][0], 0x1400);
    CHECK_EQ(d.log[0][1], usbpt_dart_ttbr(tpa));
    CHECK_EQ(d.log[1][0], 0x1000);
    CHECK_EQ(d.log[1][1], USBPT_DART_TCR);
    CHECK_EQ(d.log[2][0], 0xc00);
    CHECK_EQ(d.log[2][1], 1);
    CHECK_EQ(d.log[3][0], 0x80);
    CHECK_EQ(d.log[3][1], 0x100);
    CHECK(usbpt_dart_sid_ok(fd_rd, &d, 0, tpa));
    CHECK(!usbpt_dart_sid_ok(fd_rd, &d, 0, tpa + 0x4000));
    /* stream 1 of the same instance: TTBR 0x1404, TCR 0x1004, enable bit 1, flush 0x101 */
    d.n = 0;
    CHECK_EQ(usbpt_dart_sid_install(fd_rd, fd_wr, &d, 1, tpa), 0);
    CHECK_EQ(d.log[0][0], 0x1404);
    CHECK_EQ(d.log[1][0], 0x1004);
    CHECK_EQ(d.log[2][1], 2);
    CHECK_EQ(d.log[3][1], 0x101);
}

TEST(dart_sid_install_never_modifies)
{
    struct fake_dart d;

    memset(&d, 0, sizeof d);
    d.reg[0x1404 / 4] = 0x1000f001; /* a valid TTBR already there */
    CHECK_EQ(usbpt_dart_sid_install(fd_rd, fd_wr, &d, 1, 0x1000f000000ULL), USBPT_DART_E_BUSY);
    CHECK_EQ(d.n, 0);
    memset(&d, 0, sizeof d);
    d.reg[0xc00 / 4] = 1; /* stream enabled without a valid TTBR */
    CHECK_EQ(usbpt_dart_sid_install(fd_rd, fd_wr, &d, 0, 0x1000f000000ULL), USBPT_DART_E_BUSY);
    CHECK_EQ(d.n, 0);
    CHECK_EQ(usbpt_dart_sid_install(fd_rd, fd_wr, &d, 16, 0x1000f000000ULL), USBPT_DART_E_ALIGN);
    CHECK_EQ(d.n, 0);
}

TEST(dart_sid_free_reads_both_conditions)
{
    struct fake_dart d;

    memset(&d, 0, sizeof d);
    CHECK(usbpt_dart_sid_free(fd_rd, &d, 1));
    d.reg[0x1404 / 4] = 1;
    CHECK(!usbpt_dart_sid_free(fd_rd, &d, 1));
    CHECK(usbpt_dart_sid_free(fd_rd, &d, 0));
    d.reg[0xc00 / 4] = 1;
    CHECK(!usbpt_dart_sid_free(fd_rd, &d, 0));
    CHECK(!usbpt_dart_sid_free(fd_rd, &d, 16));
    CHECK_EQ(d.n, 0);
}
