// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of agx_reserve: the pure planner for the iBoot gfx-* DRAM regions (design 8.4). */
#include "agx_test.h"
#include "agx_reserve.h"
#include <string.h>

/* macOS-run values: design 8.4, RE section 1, RU sec 3 item 2 [PROVEN for the macOS run]; the 2026-11-04 runtime ADT
 * gives the same names and values at the top of RAM except gfx-data 0x10002520000 (HWQ-A9). Both fit: no busy range
 * of a real launch comes near them. */
static void fixture(struct agx_range r[AGX_RSV_DRAM_REGIONS])
{
    static const char *const names[AGX_RSV_DRAM_REGIONS] = {
        "gfx-handoff", "gfx-shared", "gfx-shared-l2", "gpu-region", "gfx-data", "gfx-data-shared-ro", "gfx-data-shared-rw", "gfx1-data",
    };
    memset(r, 0, sizeof(struct agx_range) * AGX_RSV_DRAM_REGIONS);
    for (int i = 0; i < AGX_RSV_DRAM_REGIONS; i++)
        r[i].name = names[i];
    r[0].base = 0x10bfff20000ull; r[0].size = 0x4000;
    r[1].base = 0x10bfff28000ull; r[1].size = 0x80000;
    r[2].base = 0x10bfff24000ull; r[2].size = 0x4000;
    r[3].base = 0x10bfffa8000ull; r[3].size = 0x4000;
    r[4].base = 0x100024f4000ull; r[4].size = 0xc0000;
    /* 5, 6 absent */
    r[7].base = 0x100025bc000ull; r[7].size = 0xb4000;
}

TEST(macos_fixture_reserves_six_regions)
{
    struct agx_range r[AGX_RSV_DRAM_REGIONS], busy[2] = {
        { 0x10000000000ull, 0x1000000, "uefi" },
        { 0x1005e200000ull, 0x800000, "framebuffer" },
    };
    struct agx_rsv_plan p;
    fixture(r);
    CHECK_EQ(agx_plan_reserve(r, busy, 2, &p), AGX_RSV_OK);
    CHECK_EQ(p.n, 6);
    CHECK(p.bad_region == 0 && p.bad_owner == 0);
    CHECK_EQ(p.out[0].base, 0x10bfff20000ull);
    CHECK_STR(p.out[0].name, "gfx-handoff");
    CHECK_STR(p.out[1].name, "gfx-shared");
    CHECK_EQ(p.out[1].size, 0x80000);
    CHECK_STR(p.out[2].name, "gfx-shared-l2");
    CHECK_STR(p.out[3].name, "gpu-region");
    CHECK_STR(p.out[4].name, "gfx-data");
    CHECK_STR(p.out[5].name, "gfx1-data");
    CHECK_EQ(p.out[5].base, 0x100025bc000ull);
    CHECK_EQ(p.out[5].size, 0xb4000);
    CHECK_EQ(agx_rsv_describe(&p, (char[8]){0}, 8), 0);
}

TEST(absent_regions_reserve_nothing)
{
    struct agx_range r[AGX_RSV_DRAM_REGIONS];
    struct agx_rsv_plan p;
    memset(r, 0, sizeof r);
    CHECK_EQ(agx_plan_reserve(r, 0, 0, &p), AGX_RSV_OK);
    CHECK_EQ(p.n, 0);
    /* a misaligned base on an absent (size 0) region is not looked at */
    r[3].base = 0x123;
    CHECK_EQ(agx_plan_reserve(r, 0, 0, &p), AGX_RSV_OK);
    CHECK_EQ(p.n, 0);
}

TEST(overlap_with_the_framebuffer_names_both)
{
    struct agx_range r[AGX_RSV_DRAM_REGIONS], busy[1] = { { 0x100024f0000ull, 0x10000, "framebuffer" } };
    struct agx_rsv_plan p;
    fixture(r);
    CHECK_EQ(agx_plan_reserve(r, busy, 1, &p), AGX_RSV_OVERLAP);
    CHECK_STR(p.bad_region, "gfx-data");
    CHECK_STR(p.bad_owner, "framebuffer");
    CHECK_EQ(p.n, 0); /* no partial list on an error */
    /* adjacent (touching) is not an overlap */
    busy[0].base = 0x100024f0000ull; busy[0].size = 0x4000;
    CHECK_EQ(agx_plan_reserve(r, busy, 1, &p), AGX_RSV_OK);
}

TEST(overlap_between_two_regions_is_an_error)
{
    struct agx_range r[AGX_RSV_DRAM_REGIONS];
    struct agx_rsv_plan p;
    fixture(r);
    r[2].base = 0x10bfff2c000ull; /* inside gfx-shared (0x10bfff28000 + 0x80000) */
    CHECK_EQ(agx_plan_reserve(r, 0, 0, &p), AGX_RSV_OVERLAP);
    CHECK_STR(p.bad_region, "gfx-shared-l2");
    CHECK_STR(p.bad_owner, "gfx-shared");
    CHECK_EQ(p.n, 0);
}

TEST(misaligned_region_is_an_error)
{
    struct agx_range r[AGX_RSV_DRAM_REGIONS];
    struct agx_rsv_plan p;
    fixture(r);
    r[3].base += 0x1000;
    CHECK_EQ(agx_plan_reserve(r, 0, 0, &p), AGX_RSV_ALIGN);
    CHECK_STR(p.bad_region, "gpu-region");
    CHECK(p.bad_owner == 0);
    fixture(r);
    r[7].size = 0xb4001;
    CHECK_EQ(agx_plan_reserve(r, 0, 0, &p), AGX_RSV_ALIGN);
    CHECK_STR(p.bad_region, "gfx1-data");
}

TEST(describe_prints_the_launch_line)
{
    struct agx_range r[AGX_RSV_DRAM_REGIONS], busy[1] = { { 0x100024f0000ull, 0x10000, "framebuffer" } };
    struct agx_rsv_plan p;
    char b[96];
    fixture(r);
    CHECK_EQ(agx_plan_reserve(r, busy, 1, &p), AGX_RSV_OVERLAP);
    u32 n = agx_rsv_describe(&p, b, sizeof b);
    CHECK_STR(b, "agx: region gfx-data overlaps framebuffer");
    CHECK_EQ(n, strlen(b));
    fixture(r);
    r[3].base += 0x1000;
    CHECK_EQ(agx_plan_reserve(r, 0, 0, &p), AGX_RSV_ALIGN);
    n = agx_rsv_describe(&p, b, sizeof b);
    CHECK_STR(b, "agx: region gpu-region misaligned");
    CHECK_EQ(n, strlen(b));
    /* truncation keeps the NUL; cap 0 writes nothing */
    char s[10];
    n = agx_rsv_describe(&p, s, sizeof s);
    CHECK_EQ(n, 9);
    CHECK_EQ(s[9], 0);
    CHECK_EQ(agx_rsv_describe(&p, 0, 0), 0);
}

/* T20 review I-1: a range that wraps past 2^64 is refused, in a region and in a busy entry. */
TEST(wrapping_range_is_refused)
{
    struct agx_range r[AGX_RSV_DRAM_REGIONS], busy[1] = { { 0xffffffffffffc000ull, 0x8000, "heap" } };
    struct agx_rsv_plan p;
    char b[96];
    fixture(r);
    r[3].base = 0xffffffffffffc000ull; r[3].size = 0x8000;
    CHECK_EQ(agx_plan_reserve(r, 0, 0, &p), AGX_RSV_RANGE);
    CHECK_STR(p.bad_region, "gpu-region");
    agx_rsv_describe(&p, b, sizeof b);
    CHECK_STR(b, "agx: region gpu-region wraps");
    fixture(r);
    CHECK_EQ(agx_plan_reserve(r, busy, 1, &p), AGX_RSV_RANGE);
    CHECK_STR(p.bad_owner, "heap");
    CHECK_EQ(agx_plan_reserve(0, 0, 0, &p), AGX_RSV_RANGE);
    CHECK_EQ(agx_plan_reserve(r, 0, 1, &p), AGX_RSV_RANGE); /* nbusy without a busy array */
}

/* F-4 of the write-path review: the AGX_GUEST persistent pool against the gfx regions, the zero-copy buffer and the EL2-owned ranges. Numbers of the WinPE run: window end 0x10b68a00000, 30 MiB zero-copy buffer, pool 0x10b56c00000+0x10000000. */
TEST(pool_clear_of_everything_on_the_real_layout)
{
    struct agx_range r[AGX_RSV_DRAM_REGIONS + 2];
    const char *who = 0;
    const u64 pool = 0x10b56c00000ull, psz = 0x10000000ull;

    fixture(r);
    r[AGX_RSV_DRAM_REGIONS] = (struct agx_range){ 0x10b66c00000ull, 0x1e00000, "zero-copy buffer" }; /* directly above the pool: touching */
    r[AGX_RSV_DRAM_REGIONS + 1] = (struct agx_range){ 0x10a00000000ull, 0x4000, "el2 heap" };
    CHECK_EQ(agx_pool_check(pool, psz, r, AGX_RSV_DRAM_REGIONS + 2, &who), AGX_POOL_OK);
    CHECK_EQ(agx_pool_check(pool, 0, r, AGX_RSV_DRAM_REGIONS + 2, &who), AGX_POOL_OK); /* no pool: nothing to check */
}

TEST(pool_overlapping_a_gfx_region_is_named)
{
    struct agx_range r[AGX_RSV_DRAM_REGIONS];
    const char *who = 0;

    fixture(r);
    r[4].base = 0x10b56c00000ull + 0x1000000; /* gfx-data inside the pool (a different ADT) */
    CHECK_EQ(agx_pool_check(0x10b56c00000ull, 0x10000000ull, r, AGX_RSV_DRAM_REGIONS, &who), AGX_POOL_OVERLAP);
    CHECK_STR(who, "gfx-data");
}

TEST(pool_overlapping_the_zero_copy_buffer_is_named)
{
    struct agx_range o[1] = { { 0x10b66bff000ull, 0x1e01000, "zero-copy buffer" } }; /* one page of overlap at the pool's top */
    const char *who = 0;

    CHECK_EQ(agx_pool_check(0x10b56c00000ull, 0x10000000ull, o, 1, &who), AGX_POOL_OVERLAP);
    CHECK_STR(who, "zero-copy buffer");
}

TEST(pool_check_refuses_wrapping_ranges)
{
    struct agx_range o[1] = { { ~0ull - 0x1000, 0x4000, "wrapper" } };
    const char *who = 0;

    CHECK_EQ(agx_pool_check(0x10b56c00000ull, 0x10000000ull, o, 1, &who), AGX_POOL_WRAP);
    CHECK_STR(who, "wrapper");
    CHECK_EQ(agx_pool_check(~0ull - 0x1000, 0x4000, o, 0, &who), AGX_POOL_WRAP);
    CHECK_STR(who, "pool");
}
