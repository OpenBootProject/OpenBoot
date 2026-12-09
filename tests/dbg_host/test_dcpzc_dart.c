// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* test_dcpzc_dart.c: the 3-level DART table math of the zero-copy GOP against an in-memory fake of the
 * page-table pool. Leaf and index values are the ones probe 2a read from iBoot's tables on the M5 Pro. */
#include <string.h>
#include "dbg_test.h"
#include "dcp_zc_dart.h"

#define PG       0x4000ull
#define POOL_PA  0x80000000ull /* fake table pool: NPAGES 16 KiB pages from here */
#define NPAGES   64
#define FB_IOVA  0x10010000000ull
#define FB_PAGES 1885
#define FB_PA    0x10bd15f4000ull

struct fake {
    u8 mem[NPAGES * PG];
    u32 next;  /* next free page of the pool; page 0 is the L0 table */
    u32 limit; /* alloc_table fails from this page on */
    u32 writes;
    u64 forced; /* f_alloc_forced returns this */
};

static u64 f_rd(void *ctx, u64 pa)
{
    struct fake *f = ctx;
    u64 v;

    memcpy(&v, f->mem + (pa - POOL_PA), 8);
    return v;
}

static void f_wr(void *ctx, u64 pa, u64 v)
{
    struct fake *f = ctx;

    memcpy(f->mem + (pa - POOL_PA), &v, 8);
    f->writes++;
}

static u64 f_alloc(void *ctx)
{
    struct fake *f = ctx;

    if (f->next >= f->limit)
        return 0;
    return POOL_PA + (u64)f->next++ * PG;
}

static u64 f_alloc_forced(void *ctx)
{
    struct fake *f = ctx;

    return f->forced;
}

static struct fake fk;
static struct dcpzc_pt_ops ops = {f_rd, f_wr, f_alloc, &fk};
static struct dcpzc_pt_ops ops_forced = {f_rd, f_wr, f_alloc_forced, &fk};

static void reset(u32 limit)
{
    memset(&fk, 0, sizeof fk);
    fk.next = 1;
    fk.limit = limit;
}

TEST(leaf_matches_probe_2a_values)
{
    CHECK_EQ(dcpzc_leaf(FB_PA, false), 0x000fff10bd15f401ull);
    CHECK_EQ(dcpzc_leaf(FB_PA, true), 0x000fff10bd15f403ull);
}

TEST(idx_of_iova_0x10002528000_matches_probe_walk)
{
    /* probe 2a: L0[16] -> L1[1] -> L2 slot 0x14a ((0x2528000 >> 14) & 0x7ff) */
    CHECK_EQ(dcpzc_idx(0x10002528000ull, 0), 16);
    CHECK_EQ(dcpzc_idx(0x10002528000ull, 1), 1);
    CHECK_EQ(dcpzc_idx(0x10002528000ull, 2), 0x14a);
}

TEST(map_range_writes_1885_leaves_and_allocates_one_l2)
{
    u32 tabs = 99;
    u64 pte;

    reset(NPAGES);
    CHECK_EQ(dcpzc_map_range(&ops, POOL_PA, FB_IOVA, FB_PA, FB_PAGES, true, &tabs), 0);
    /* 0x10010000000 - 1<<40 = 0x10000000: L1 index 8, and 1885 pages fit one 2048-slot L2; the
     * L1 table is new too */
    CHECK_EQ(tabs, 2);
    CHECK_EQ(fk.next, 3);
    for (u32 i = 0; i < FB_PAGES; i++) {
        CHECK_EQ(dcpzc_lookup(&ops, POOL_PA, FB_IOVA + i * PG, &pte), 0);
        if (pte != dcpzc_leaf(FB_PA + i * PG, true))
            CHECK_EQ(pte, dcpzc_leaf(FB_PA + i * PG, true));
    }
    CHECK_EQ(dcpzc_lookup(&ops, POOL_PA, FB_IOVA + FB_PAGES * PG, &pte), 1);
    /* the table pointers are iBoot's form: PA>>14<<10 | 1 */
    CHECK_EQ(f_rd(&fk, POOL_PA + 8 * 16), ((POOL_PA + PG) >> 4) | 1);
    CHECK_EQ(fk.writes, 2 + FB_PAGES);
}

TEST(map_range_spans_two_l2_tables)
{
    u32 tabs;

    reset(NPAGES);
    /* 2048 slots per L2: starting 4 slots before the end of one needs a second L2 */
    CHECK_EQ(dcpzc_map_range(&ops, POOL_PA, FB_IOVA + 2044 * PG, FB_PA, 8, false, &tabs), 0);
    CHECK_EQ(tabs, 3); /* L1 + two L2 */
}

TEST(map_range_refuses_when_any_page_mapped_and_writes_nothing)
{
    u32 tabs = 0;
    u64 pte;

    reset(NPAGES);
    CHECK_EQ(dcpzc_map_range(&ops, POOL_PA, FB_IOVA + 100 * PG, FB_PA, 1, false, &tabs), 0);
    u32 w = fk.writes, used = fk.next;
    CHECK_EQ(dcpzc_map_range(&ops, POOL_PA, FB_IOVA, FB_PA, FB_PAGES, true, &tabs), -1);
    CHECK_EQ(fk.writes, w);
    CHECK_EQ(fk.next, used);
    CHECK_EQ(dcpzc_lookup(&ops, POOL_PA, FB_IOVA, &pte), 1);
}

TEST(map_range_refuses_when_pool_exhausted)
{
    u32 tabs = 0;

    reset(2); /* L0 plus one table: the L1 fits, the L2 does not */
    CHECK_EQ(dcpzc_map_range(&ops, POOL_PA, FB_IOVA, FB_PA, FB_PAGES, true, &tabs), -1);
    CHECK_EQ(fk.writes, 0); /* not even the L1 pointer */
}

TEST(map_range_refuses_misaligned_or_empty)
{
    u32 tabs;

    reset(NPAGES);
    CHECK_EQ(dcpzc_map_range(&ops, POOL_PA, FB_IOVA + 0x1000, FB_PA, 1, false, &tabs), -1);
    CHECK_EQ(dcpzc_map_range(&ops, POOL_PA, FB_IOVA, FB_PA + 0x1000, 1, false, &tabs), -1);
    CHECK_EQ(dcpzc_map_range(&ops, POOL_PA, FB_IOVA, FB_PA, 0, false, &tabs), -1);
    CHECK_EQ(fk.writes, 0);
}

TEST(lookup_reports_a_bad_table_entry)
{
    u64 pte;

    reset(NPAGES);
    f_wr(&fk, POOL_PA + 8 * 16, 0x4000); /* non-zero, not valid */
    CHECK_EQ(dcpzc_lookup(&ops, POOL_PA, FB_IOVA, &pte), -1);
    f_wr(&fk, POOL_PA + 8 * 16, (POOL_PA + PG) >> 4 | 1 | (1ull << 40)); /* sp_end bit set */
    CHECK_EQ(dcpzc_lookup(&ops, POOL_PA, FB_IOVA, &pte), -1);
}

TEST(range_free_true_above_iboot_run_false_inside)
{
    u32 tabs;

    reset(NPAGES);
    /* probe 2a: the iBoot run holding the FB, 7345 pages from 0x10002528000 */
    CHECK_EQ(dcpzc_map_range(&ops, POOL_PA, 0x10002528000ull, FB_PA, 7345, false, &tabs), 0);
    CHECK(dcpzc_range_free(&ops, POOL_PA, FB_IOVA, FB_PAGES));
    CHECK(!dcpzc_range_free(&ops, POOL_PA, 0x10002528000ull + 7344 * PG, 1));
    CHECK(!dcpzc_range_free(&ops, POOL_PA, 0x10002528000ull - 2 * PG, 3)); /* last page inside */
    CHECK(dcpzc_range_free(&ops, POOL_PA, 0x10002528000ull + 7345 * PG, 10));
}

TEST(map_range_into_iboots_live_tables_takes_one_new_table_and_writes_1886)
{
    u32 tabs = 99;
    u64 pte;

    /* the hardware case: iBoot's L0 entry of the 0x100xxxxxxxx region already points at an L1
     * (here pool page 1); only the L2 for L1 slot 8 is new */
    reset(NPAGES);
    f_wr(&fk, POOL_PA + 8 * 16, ((POOL_PA + PG) >> 4) | 1);
    fk.next = 2;
    fk.writes = 0;
    CHECK_EQ(dcpzc_map_range(&ops, POOL_PA, FB_IOVA, FB_PA, FB_PAGES, true, &tabs), 0);
    CHECK_EQ(tabs, 1);
    CHECK_EQ(fk.next, 3);
    CHECK_EQ(fk.writes, 1 + FB_PAGES);
    CHECK_EQ(f_rd(&fk, POOL_PA + PG + 8 * 8), ((POOL_PA + 2 * PG) >> 4) | 1);
    CHECK_EQ(dcpzc_lookup(&ops, POOL_PA, FB_IOVA + (FB_PAGES - 1) * PG, &pte), 0);
    CHECK_EQ(pte, dcpzc_leaf(FB_PA + (FB_PAGES - 1) * PG, true));
}

TEST(map_range_refuses_a_bad_table_page_and_writes_nothing)
{
    u32 tabs = 0;
    u64 bad[] = {0, POOL_PA + 0x1000, POOL_PA + 1, 1ull << 44, (1ull << 44) + PG, ~0ull & ~(PG - 1)};

    for (u32 i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        reset(NPAGES);
        fk.forced = bad[i];
        CHECK_EQ(dcpzc_map_range(&ops_forced, POOL_PA, FB_IOVA, FB_PA, FB_PAGES, true, &tabs), -1);
        CHECK_EQ(fk.writes, 0);
    }
    /* a pool that hands out the same page twice (L1 and L2 both needed) */
    reset(NPAGES);
    fk.forced = POOL_PA + PG;
    CHECK_EQ(dcpzc_map_range(&ops_forced, POOL_PA, FB_IOVA, FB_PA, 1, true, &tabs), -1);
    CHECK_EQ(fk.writes, 0);
}

TEST(map_range_refuses_a_range_needing_more_than_the_table_cap)
{
    u32 tabs = 0;

    reset(NPAGES);
    /* 17 full L2 tables plus the L1: 18 > DCPZC_MAX_TABLES */
    CHECK_EQ(dcpzc_map_range(&ops, POOL_PA, FB_IOVA, FB_PA, 17 * 2048, false, &tabs), -1);
    CHECK_EQ(fk.writes, 0);
    CHECK_EQ(fk.next, 1);
}

TEST(map_range_refuses_an_iova_the_walk_cannot_represent)
{
    u32 tabs = 0;

    reset(NPAGES);
    /* bit 47 is above the 3-level walk: it would alias to FB_IOVA */
    CHECK_EQ(dcpzc_map_range(&ops, POOL_PA, FB_IOVA | (1ull << 47), FB_PA, 1, false, &tabs), -1);
    /* a range that starts inside but ends past 1<<47 */
    CHECK_EQ(dcpzc_map_range(&ops, POOL_PA, (1ull << 47) - PG, FB_PA, 2, false, &tabs), -1);
    /* a wrap of the 64-bit IOVA arithmetic */
    CHECK_EQ(dcpzc_map_range(&ops, POOL_PA, ~0ull & ~(PG - 1), FB_PA, 2, false, &tabs), -1);
    CHECK_EQ(fk.writes, 0);
    CHECK_EQ(fk.next, 1);
}

TEST(map_range_refuses_a_pa_the_leaf_cannot_encode)
{
    u32 tabs = 0;

    reset(NPAGES);
    /* the leaf holds PA bits 43:4: 1<<44 would encode as PA 0 */
    CHECK_EQ(dcpzc_map_range(&ops, POOL_PA, FB_IOVA, 1ull << 44, 1, false, &tabs), -1);
    CHECK_EQ(dcpzc_map_range(&ops, POOL_PA, FB_IOVA, (1ull << 44) - PG, 2, false, &tabs), -1);
    CHECK_EQ(dcpzc_map_range(&ops, POOL_PA, FB_IOVA, ~0ull & ~(PG - 1), 2, false, &tabs), -1);
    CHECK_EQ(fk.writes, 0);
    CHECK_EQ(fk.next, 1);
    /* the last representable page is fine */
    CHECK_EQ(dcpzc_map_range(&ops, POOL_PA, FB_IOVA, (1ull << 44) - PG, 1, false, &tabs), 0);
}

TEST(lookup_and_range_free_treat_an_unrepresentable_iova_as_not_free)
{
    u64 pte;

    reset(NPAGES);
    CHECK_EQ(dcpzc_lookup(&ops, POOL_PA, FB_IOVA | (1ull << 47), &pte), -1);
    CHECK(!dcpzc_range_free(&ops, POOL_PA, FB_IOVA | (1ull << 47), 1));
    CHECK(!dcpzc_range_free(&ops, POOL_PA, (1ull << 47) - PG, 2));
    CHECK(dcpzc_range_free(&ops, POOL_PA, (1ull << 47) - PG, 1));
}

TEST(one_table_needed_refuses_a_misaligned_table_page)
{
    u32 tabs = 0;

    /* iBoot's L1 exists, only the L2 is new: need == 1, so the duplicate check cannot decide */
    reset(NPAGES);
    f_wr(&fk, POOL_PA + 8 * 16, ((POOL_PA + PG) >> 4) | 1);
    fk.writes = 0;
    fk.forced = POOL_PA + 2 * PG + 0x1000;
    CHECK_EQ(dcpzc_map_range(&ops_forced, POOL_PA, FB_IOVA, FB_PA, 1, true, &tabs), -1);
    fk.forced = POOL_PA + 2 * PG + 1;
    CHECK_EQ(dcpzc_map_range(&ops_forced, POOL_PA, FB_IOVA, FB_PA, 1, true, &tabs), -1);
    CHECK_EQ(fk.writes, 0);
    fk.forced = POOL_PA + 2 * PG; /* the same case with an aligned page works */
    CHECK_EQ(dcpzc_map_range(&ops_forced, POOL_PA, FB_IOVA, FB_PA, 1, true, &tabs), 0);
    CHECK_EQ(tabs, 1);
}

TEST(one_table_needed_refuses_a_table_page_at_or_above_1_shl_44)
{
    u32 tabs = 0;

    reset(NPAGES);
    f_wr(&fk, POOL_PA + 8 * 16, ((POOL_PA + PG) >> 4) | 1);
    fk.writes = 0;
    fk.forced = 1ull << 44; /* aligned, would be encoded as page 0 */
    CHECK_EQ(dcpzc_map_range(&ops_forced, POOL_PA, FB_IOVA, FB_PA, 1, true, &tabs), -1);
    fk.forced = (1ull << 44) + PG;
    CHECK_EQ(dcpzc_map_range(&ops_forced, POOL_PA, FB_IOVA, FB_PA, 1, true, &tabs), -1);
    fk.forced = ~0ull & ~(PG - 1);
    CHECK_EQ(dcpzc_map_range(&ops_forced, POOL_PA, FB_IOVA, FB_PA, 1, true, &tabs), -1);
    CHECK_EQ(fk.writes, 0);
}

TEST(unmap_range_clears_exactly_the_leaves_it_mapped_and_a_remap_reuses_the_tables)
{
    u32 tabs = 0;
    u64 pte;

    reset(NPAGES);
    CHECK_EQ(dcpzc_map_range(&ops, POOL_PA, FB_IOVA, FB_PA, FB_PAGES, true, &tabs), 0);
    CHECK_EQ(tabs, 2);
    fk.writes = 0;
    CHECK_EQ(dcpzc_unmap_range(&ops, POOL_PA, FB_IOVA, FB_PA, FB_PAGES, true), 0);
    CHECK_EQ(fk.writes, FB_PAGES);
    CHECK(dcpzc_range_free(&ops, POOL_PA, FB_IOVA, FB_PAGES));
    CHECK_EQ(dcpzc_lookup(&ops, POOL_PA, FB_IOVA, &pte), 1);
    /* the same slot again: no new table */
    CHECK_EQ(dcpzc_map_range(&ops, POOL_PA, FB_IOVA, FB_PA, FB_PAGES, true, &tabs), 0);
    CHECK_EQ(tabs, 0);
}

TEST(unmap_range_refuses_a_leaf_it_did_not_write_and_writes_nothing)
{
    reset(NPAGES);
    CHECK_EQ(dcpzc_map_range(&ops, POOL_PA, FB_IOVA, FB_PA, 4, true, NULL), 0);
    fk.writes = 0;
    /* other PA, other cache flag, one page past the range (unmapped), misaligned, zero pages */
    CHECK_EQ(dcpzc_unmap_range(&ops, POOL_PA, FB_IOVA, FB_PA + PG, 4, true), -1);
    CHECK_EQ(dcpzc_unmap_range(&ops, POOL_PA, FB_IOVA, FB_PA, 4, false), -1);
    CHECK_EQ(dcpzc_unmap_range(&ops, POOL_PA, FB_IOVA, FB_PA, 5, true), -1);
    CHECK_EQ(dcpzc_unmap_range(&ops, POOL_PA, FB_IOVA + 0x1000, FB_PA, 4, true), -1);
    CHECK_EQ(dcpzc_unmap_range(&ops, POOL_PA, FB_IOVA, FB_PA, 0, true), -1);
    CHECK_EQ(fk.writes, 0);
    CHECK(!dcpzc_range_free(&ops, POOL_PA, FB_IOVA, 4));
}

TEST(unmap_range_refuses_a_range_with_no_tables)
{
    reset(NPAGES);
    fk.writes = 0;
    CHECK_EQ(dcpzc_unmap_range(&ops, POOL_PA, FB_IOVA, FB_PA, 1, true), -1);
    CHECK_EQ(fk.writes, 0);
}
