// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dcpx_hide.c: the hide plan applied to the guest's stage 2 tables, and the check that nothing of it stays mapped. */
#include <string.h>
#include "dbg_test.h"
#include "dcpx/dcpx_hide.h"

#define DRAM EL2_S2_DRAM_BASE
#define MB   0x100000ull
#define TBLSZ 0x4000ull /* a DART table page */

static struct el2_s2 s;
static struct dcpx_hide_plan plan;
static struct dcpx_hide_fail fail;

static void flush(void)
{
}

static void init(void)
{
    el2_s2_init(&s, flush);
    memset(&plan, 0, sizeof plan);
    memset(&fail, 0, sizeof fail);
}

static void rng(u64 pa, u64 len, u8 kind)
{
    CHECK(plan.nrng < DCPX_HIDE_MAX_RNG);
    plan.rng[plan.nrng++] = (struct dcpx_hide_rng){pa, len, kind, 0};
}

static void tbl(u64 pa)
{
    CHECK(plan.ntbl < DCPX_HIDE_MAX_TABLES);
    plan.tbl[plan.ntbl++] = (struct dcpx_hide_tbl){pa, 2, 0};
}

static bool mapped(u64 ipa)
{
    return el2_s2_ipa_mapped(&s, ipa);
}

TEST(a_plan_of_blocks_pages_and_register_pages_leaves_nothing_mapped)
{
    u64 pool = DRAM + 0x40000000ull, t = DRAM + 0xb000000ull, reg = 0x2b2e00000ull;

    init();
    plan.ok = true;
    rng(pool, 4 * MB, DCPX_HR_DRAM_BLOCK);
    rng(t, TBLSZ, DCPX_HR_DRAM_PAGE);
    tbl(t);
    rng(reg, 0x4000, DCPX_HR_MMIO_PAGE);
    CHECK_EQ(dcpx_hide_apply(&s, &plan, 0, &fail), 0);
    CHECK_EQ(fail.why, DCPX_HF_NONE);
    for (u64 a = pool; a < pool + 4 * MB; a += 0x1000)
        CHECK(!mapped(a));
    for (u64 a = t; a < t + TBLSZ; a += 0x1000)
        CHECK(!mapped(a));
    for (u64 a = reg; a < reg + 0x4000; a += 0x1000)
        CHECK(!mapped(a));
    /* the neighbours stay as they were */
    CHECK(mapped(pool - 0x1000));
    CHECK(mapped(pool + 4 * MB));
    CHECK(mapped(t - 0x1000));
    CHECK(mapped(t + TBLSZ));
    CHECK(mapped(reg - 0x1000));
    CHECK(mapped(reg + 0x4000));
}

TEST(a_reserved_range_leaf_page_in_the_plan_is_unmapped_and_its_neighbours_stay)
{
    u64 rsv = DRAM + 0x30000000ull + 0x4000;

    init();
    plan.ok = true;
    rng(rsv, TBLSZ, DCPX_HR_DRAM_PAGE); /* the page dcpx_hide_build adds for a leaf into an iBoot reserved range the guest still maps */
    CHECK(mapped(rsv));
    CHECK_EQ(dcpx_hide_apply(&s, &plan, 0, &fail), 0);
    for (u64 a = rsv; a < rsv + TBLSZ; a += 0x1000)
        CHECK(!mapped(a));
    CHECK(mapped(rsv - 0x1000));
    CHECK(mapped(rsv + TBLSZ));
    /* applying again (the range is unmapped already, e.g. a carveout the TZ map removed) is a no-op, not a failure */
    CHECK_EQ(dcpx_hide_apply(&s, &plan, 0, &fail), 0);
}

TEST(a_multi_page_range_is_unmapped_page_by_page_and_asked_again)
{
    u64 r = DRAM + 0x30000000ull + 0x40000; /* 300 pages of 16 KiB, as the builder merges contiguous carveout leaf pages */

    init();
    plan.ok = true;
    rng(r, 300 * TBLSZ, DCPX_HR_DRAM_PAGE);
    for (u64 a = r; a < r + 300 * TBLSZ; a += 0x1000)
        CHECK(mapped(a));
    CHECK_EQ(dcpx_hide_apply(&s, &plan, 0, &fail), 0);
    for (u64 a = r; a < r + 300 * TBLSZ; a += 0x1000)
        CHECK(!mapped(a));
    CHECK(mapped(r - 0x1000));
    CHECK(mapped(r + 300 * TBLSZ));
}

TEST(an_empty_plan_is_fine_and_a_missing_or_failed_plan_is_not)
{
    init();
    plan.ok = true;
    CHECK_EQ(dcpx_hide_apply(&s, &plan, 0, &fail), 0);
    CHECK_EQ(dcpx_hide_apply(&s, NULL, 0, &fail), -1);
    CHECK_EQ(fail.why, DCPX_HF_PLAN);
    plan.ok = false;
    memset(&fail, 0, sizeof fail);
    CHECK_EQ(dcpx_hide_apply(&s, &plan, 0, &fail), -1);
    CHECK_EQ(fail.why, DCPX_HF_PLAN);
}

TEST(a_block_range_that_is_not_whole_blocks_fails_at_its_index_and_names_it)
{
    u64 pool = DRAM + 0x40000000ull;

    init();
    plan.ok = true;
    rng(pool, 4 * MB, DCPX_HR_DRAM_BLOCK);
    rng(pool + 0x20000000ull + 0x1000, 2 * MB, DCPX_HR_DRAM_BLOCK); /* unaligned */
    CHECK_EQ(dcpx_hide_apply(&s, &plan, 0, &fail), -1);
    CHECK_EQ(fail.why, DCPX_HF_UNMAP);
    CHECK_EQ(fail.idx, 1);
    CHECK_EQ(fail.kind, DCPX_HR_DRAM_BLOCK);
    CHECK_EQ(fail.pa, pool + 0x20000000ull + 0x1000);
}

TEST(a_table_page_the_ranges_do_not_cover_is_found_mapped)
{
    /* the builder lists every table page as a range; a plan that does not is caught by the second look */
    u64 pool = DRAM + 0x40000000ull, t = DRAM + 0xb000000ull;

    init();
    plan.ok = true;
    rng(pool, 2 * MB, DCPX_HR_DRAM_BLOCK);
    tbl(t);
    CHECK_EQ(dcpx_hide_apply(&s, &plan, 0, &fail), -1);
    CHECK_EQ(fail.why, DCPX_HF_MAPPED);
    CHECK_EQ(fail.idx, plan.nrng); /* after the ranges */
    CHECK_EQ(fail.kind, 0xff);
    CHECK_EQ(fail.pa, t);
}

TEST(a_table_page_inside_a_hidden_block_is_unmapped_and_passes)
{
    u64 pool = DRAM + 0x40000000ull;

    init();
    plan.ok = true;
    rng(pool, 4 * MB, DCPX_HR_DRAM_BLOCK);
    tbl(pool + 0x10000);
    CHECK_EQ(dcpx_hide_apply(&s, &plan, 0, &fail), 0);
}

TEST(a_block_unmapped_before_is_not_an_error_for_a_page_range)
{
    u64 pool = DRAM + 0x40000000ull;

    init();
    CHECK(el2_s2_unmap(&s, pool, 2 * MB));
    plan.ok = true;
    rng(pool + 0x1000, 0x4000, DCPX_HR_DRAM_PAGE);
    CHECK_EQ(dcpx_hide_apply(&s, &plan, 0, &fail), 0);
}

TEST(no_table_left_for_a_split_is_a_failure_of_that_range)
{
    /* each register page in its own 2 MiB block needs one split table; the static pool holds EL2_S2_POOL_TABLES */
    init();
    plan.ok = true;
    for (u32 i = 0; i < EL2_S2_POOL_TABLES + 1; i++)
        rng(0x300000000ull + i * 2 * MB, 0x1000, DCPX_HR_MMIO_PAGE);
    CHECK_EQ(dcpx_hide_apply(&s, &plan, 0, &fail), -1);
    CHECK_EQ(fail.why, DCPX_HF_UNMAP);
    CHECK_EQ(fail.idx, EL2_S2_POOL_TABLES);
    CHECK_EQ(fail.kind, DCPX_HR_MMIO_PAGE);
}

TEST(an_unaligned_or_zero_length_register_range_is_refused)
{
    init();
    plan.ok = true;
    rng(0x2b2e00800ull, 0x1000, DCPX_HR_MMIO_PAGE);
    CHECK_EQ(dcpx_hide_apply(&s, &plan, 0, &fail), -1);
    CHECK_EQ(fail.why, DCPX_HF_UNMAP);
    init();
    plan.ok = true;
    rng(0x2b2e00000ull, 0, DCPX_HR_MMIO_PAGE);
    CHECK_EQ(dcpx_hide_apply(&s, &plan, 0, &fail), -1);
    CHECK_EQ(fail.why, DCPX_HF_UNMAP);
    init();
    plan.ok = true;
    rng(DRAM + 0x1000, 0x1000, DCPX_HR_MMIO_PAGE); /* a "register page" in DRAM */
    CHECK_EQ(dcpx_hide_apply(&s, &plan, 0, &fail), -1);
    CHECK_EQ(fail.why, DCPX_HF_UNMAP);
}

TEST(an_unknown_kind_is_refused)
{
    init();
    plan.ok = true;
    rng(DRAM + 0x40000000ull, 2 * MB, 9);
    CHECK_EQ(dcpx_hide_apply(&s, &plan, 0, &fail), -1);
    CHECK_EQ(fail.why, DCPX_HF_UNMAP);
}

TEST(a_session_latched_now_that_the_plan_does_not_hold_refuses_before_anything_is_unmapped)
{
    u64 pool = DRAM + 0x40000000ull;

    init();
    plan.ok = true;
    plan.latched = 0x1;
    rng(pool, 4 * MB, DCPX_HR_DRAM_BLOCK);
    CHECK_EQ(dcpx_hide_apply(&s, &plan, 0x3, &fail), -1); /* session 1 latched after the plan was built */
    CHECK_EQ(fail.why, DCPX_HF_PLAN);
    CHECK(mapped(pool));
    CHECK_EQ(dcpx_hide_apply(&s, &plan, 0x1, &fail), 0);
    CHECK(!mapped(pool));
}

TEST(the_table_pages_the_guest_mapped_before_the_hide_are_counted)
{
    u64 pool = DRAM + 0x40000000ull, t = DRAM + 0xb000000ull;

    init();
    plan.ok = true;
    rng(pool, 2 * MB, DCPX_HR_DRAM_BLOCK);
    rng(t, TBLSZ, DCPX_HR_DRAM_PAGE);
    tbl(t);
    tbl(pool + 0x10000); /* inside the pool: mapped before as well */
    CHECK_EQ(dcpx_hide_apply(&s, &plan, 0, &fail), 0);
    CHECK_EQ(fail.tbl_mapped_before, 8); /* two 16 KiB pages, 4 KiB each */
    /* a plan whose pages were unmapped before counts none */
    init();
    CHECK(el2_s2_unmap(&s, pool, 2 * MB));
    plan.ok = true;
    rng(t, TBLSZ, DCPX_HR_DRAM_PAGE);
    tbl(pool + 0x10000);
    CHECK_EQ(dcpx_hide_apply(&s, &plan, 0, &fail), 0);
    CHECK_EQ(fail.tbl_mapped_before, 0);
}
