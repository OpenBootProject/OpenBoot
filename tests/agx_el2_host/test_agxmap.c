// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of el2_agx_map: the bounded per-GPU allow list and its validation against the TrustZone and
 * deny sets (S1-B). Pure: no ADT, no MMIO. The fixture values are the PROVEN M5 Pro ones (adt-t6050.bin
 * and the 2026-11-04 runtime ADT; runtime top of normal RAM 0x10bc89f8000). */
#include "agx_test.h"
#include "el2_agx_map.h"
#include <string.h>

void *adt; /* adt_shim's blob; unused by these tests */

#define DRAM_LO  0x10000000000ULL
#define DRAM_END 0x10c00000000ULL
#define TOP      0x10bc89f8000ULL

/* region-id-2, the ANS TZ region (hardware: a load is a synchronous external abort). It and its guard
 * band leave every map before the deny loop and no keep can rescue them. */
static const struct tz_region tz_ans[] = {
    { 0x10bd9a60000ULL, 0x25800000ULL, 2, TZ_SRC_ID, TZ_OK, "" },
};
/* One kept (allowed) deny entry — the framebuffer — and two denied ones: a small above-top carve-out the
 * GPU claims in some tests, and an unrelated neighbour that must stay denied. */
static const struct tz_deny deny_set[] = {
    { 0x10bd15f4000ULL, 0x72c4000ULL, 14, true,  "framebuffer" },
    { 0x10bfff20000ULL, 0x4000,       56, false, ""            }, /* gfx-handoff's entry */
    { 0x10bd0000000ULL, 0x10000,      90, false, ""            }, /* unrelated, stays denied */
};

static u32 blockers_of(const struct tz_region *tz, u32 ntz, struct agx_range *out, u32 max)
{
    return el2_agx_blockers(tz, ntz, TOP, out, max);
}

TEST(add_validates_bounds_alignment_and_wrap_before_registering)
{
    struct el2_agx_map m = {0};

    CHECK_EQ(el2_agx_map_add(&m, 0x10050000000ULL, 0x4000, NULL, 0, NULL, 0), EL2_AGX_MAP_OK);
    CHECK_EQ(m.n, 1);
    /* zero, misalignment (the stage-2 granule is 4 KiB), wrap: nothing registered */
    CHECK_EQ(el2_agx_map_add(&m, 0x10050010000ULL, 0, NULL, 0, NULL, 0), EL2_AGX_MAP_INVAL);
    CHECK_EQ(el2_agx_map_add(&m, 0x10050010800ULL, 0x4000, NULL, 0, NULL, 0), EL2_AGX_MAP_INVAL);
    CHECK_EQ(el2_agx_map_add(&m, 0x10050014000ULL, 0x4001, NULL, 0, NULL, 0), EL2_AGX_MAP_INVAL);
    CHECK_EQ(el2_agx_map_add(&m, 0xffffffffffffc000ULL, 0x8000, NULL, 0, NULL, 0), EL2_AGX_MAP_INVAL);
    /* outside the DRAM window on both sides */
    CHECK_EQ(el2_agx_map_add(&m, DRAM_LO - 0x4000, 0x4000, NULL, 0, NULL, 0), EL2_AGX_MAP_RANGE);
    CHECK_EQ(el2_agx_map_add(&m, DRAM_END - 0x4000, 0x8000, NULL, 0, NULL, 0), EL2_AGX_MAP_RANGE);
    CHECK_EQ(el2_agx_map_add(NULL, 0x10050010000ULL, 0x4000, NULL, 0, NULL, 0), EL2_AGX_MAP_INVAL);
    CHECK_EQ(m.n, 1); /* every refusal left the map alone */
}

TEST(add_refuses_tz_regions_guard_bands_and_partial_deny_claims)
{
    struct el2_agx_map m = {0};
    struct agx_range blockers[4];
    u32 nb = blockers_of(tz_ans, 1, blockers, 4);

    CHECK_EQ(nb, 2); /* the region and its band */
    CHECK_EQ(blockers[1].base, 0x10bd9a20000ULL);
    CHECK_EQ(blockers[1].size, 16 * 0x4000ULL);
    /* the TZ region itself and a page inside its guard band: refused */
    CHECK_EQ(el2_agx_map_add(&m, 0x10bd9a60000ULL, 0x4000, blockers, nb, NULL, 0), EL2_AGX_MAP_BLOCK);
    CHECK_EQ(el2_agx_map_add(&m, 0x10bd9a20000ULL, 0x4000, blockers, nb, NULL, 0), EL2_AGX_MAP_BLOCK);
    /* a partial claim of a deny-set entry keeps nothing: the entry would expose memory the GPU did not
     * claim (checked against an empty map, so the deny rule is what fires) */
    CHECK_EQ(el2_agx_map_add(&m, 0x10bfff1f000ULL, 0x4000, blockers, nb, deny_set, 3), EL2_AGX_MAP_BLOCK);
    CHECK_EQ(el2_agx_map_add(&m, 0x10bfff21000ULL, 0x4000, blockers, nb, deny_set, 3), EL2_AGX_MAP_BLOCK);
    /* a full claim of a deny-set entry is the mechanism (gfx-handoff registers its own carve-out) */
    CHECK_EQ(el2_agx_map_add(&m, 0x10bfff20000ULL, 0x4000, blockers, nb, deny_set, 3), EL2_AGX_MAP_OK);
    /* an allowed (kept) entry is not a blocker: the framebuffer pages may be claimed */
    CHECK_EQ(el2_agx_map_add(&m, 0x10bd15f4000ULL, 0x4000, blockers, nb, deny_set, 3), EL2_AGX_MAP_OK);
    CHECK_EQ(m.n, 2);
}

TEST(add_is_idempotent_busy_and_bounded)
{
    struct el2_agx_map m = {0};

    CHECK_EQ(el2_agx_map_add(&m, 0x10050000000ULL, 0x4000, NULL, 0, NULL, 0), EL2_AGX_MAP_OK);
    CHECK_EQ(el2_agx_map_add(&m, 0x10050000000ULL, 0x4000, NULL, 0, NULL, 0), EL2_AGX_MAP_OK); /* no duplicate */
    CHECK_EQ(m.n, 1);
    /* an overlap with a live entry is refused: replace is del() then add() (adjacent is fine) */
    CHECK_EQ(el2_agx_map_add(&m, 0x10050002000ULL, 0x4000, NULL, 0, NULL, 0), EL2_AGX_MAP_BUSY);
    CHECK_EQ(el2_agx_map_add(&m, 0x10050000000ULL, 0x8000, NULL, 0, NULL, 0), EL2_AGX_MAP_BUSY);
    CHECK_EQ(el2_agx_map_add(&m, 0x10050004000ULL, 0x4000, NULL, 0, NULL, 0), EL2_AGX_MAP_OK);
    CHECK_EQ(m.n, 2);
    /* the table is bounded */
    while (m.n < EL2_AGX_MAP_MAX)
        CHECK_EQ(el2_agx_map_add(&m, 0x10050010000ULL + m.n * 0x10000ULL, 0x4000, NULL, 0, NULL, 0), EL2_AGX_MAP_OK);
    CHECK_EQ(el2_agx_map_add(&m, 0x10050100000ULL, 0x4000, NULL, 0, NULL, 0), EL2_AGX_MAP_FULL);
}

TEST(del_revokes_before_reuse_and_nothing_else)
{
    struct el2_agx_map m = {0};

    CHECK_EQ(el2_agx_map_add(&m, 0x10050000000ULL, 0x4000, NULL, 0, NULL, 0), EL2_AGX_MAP_OK);
    CHECK_EQ(el2_agx_map_add(&m, 0x10050004000ULL, 0x4000, NULL, 0, NULL, 0), EL2_AGX_MAP_OK);
    CHECK(el2_agx_map_covers(&m, 0x10050000000ULL, 0x8000));
    /* not an exact live entry: unknown, partial, and already-free ranges change nothing */
    CHECK_EQ(el2_agx_map_del(&m, 0x10050020000ULL, 0x4000), EL2_AGX_MAP_INVAL);
    CHECK_EQ(el2_agx_map_del(&m, 0x10050000000ULL, 0x8000), EL2_AGX_MAP_INVAL);
    CHECK_EQ(el2_agx_map_del(&m, 0x10050004000ULL, 0x4000), EL2_AGX_MAP_OK); /* revoked before reuse */
    CHECK(!el2_agx_map_covers(&m, 0x10050000000ULL, 0x8000));
    CHECK(el2_agx_map_covers(&m, 0x10050000000ULL, 0x4000)); /* the neighbour entry survives */
    CHECK_EQ(el2_agx_map_del(&m, 0x10050004000ULL, 0x4000), EL2_AGX_MAP_INVAL); /* double free */
    CHECK_EQ(el2_agx_map_del(NULL, 0, 0), EL2_AGX_MAP_INVAL);
}

TEST(covers_walks_entries_and_refuses_empty_wrapping_and_unregistered)
{
    struct el2_agx_map m = {0};

    CHECK_EQ(el2_agx_map_add(&m, 0x10050000000ULL, 0x4000, NULL, 0, NULL, 0), EL2_AGX_MAP_OK);
    CHECK_EQ(el2_agx_map_add(&m, 0x10050004000ULL, 0x4000, NULL, 0, NULL, 0), EL2_AGX_MAP_OK);
    CHECK(el2_agx_map_covers(&m, 0x10050000000ULL, 0x8000));   /* spans both entries */
    CHECK(el2_agx_map_covers(&m, 0x10050001000ULL, 0x2000));   /* a window inside a page is fine */
    CHECK_EQ(el2_agx_map_add(&m, 0x1005000c000ULL, 0x4000, NULL, 0, NULL, 0), EL2_AGX_MAP_OK);
    CHECK(!el2_agx_map_covers(&m, 0x10050004000ULL, 0x10000)); /* the 0x8000..0xc000 page is a gap */
    CHECK(!el2_agx_map_covers(&m, 0x10050000000ULL, 0));       /* empty */
    CHECK(!el2_agx_map_covers(&m, 0xffffffffffffc000ULL, 0x8000)); /* wraps */
    CHECK(!el2_agx_map_covers(NULL, 0x10050000000ULL, 0x4000));
    m.n = 0;
    CHECK(!el2_agx_map_covers(&m, 0x10050000000ULL, 0x4000)); /* nothing registered: no mapping before validation */
}

TEST(keep_claims_only_fully_covered_entries_and_is_idempotent)
{
    struct tz_deny d[] = {
        { 0x10bd15f4000ULL, 0x72c4000ULL, 14, true,  "framebuffer" },
        { 0x10bfff20000ULL, 0x4000,       56, false, ""            },
        { 0x10bfff24000ULL, 0x4000,       217, false, ""           },
        { 0x10bd0000000ULL, 0x10000,      90, false, ""            },
    };
    struct el2_agx_map m = {0};

    /* one registration claiming two whole entries */
    CHECK_EQ(el2_agx_map_add(&m, 0x10bfff20000ULL, 0x8000, NULL, 0, d, 4), EL2_AGX_MAP_OK);
    CHECK_EQ(el2_agx_map_keep(d, 4, &m), 2);
    CHECK(d[1].allowed && d[2].allowed);
    CHECK_STR(d[1].why, "gpu allow");
    CHECK(d[0].allowed);  /* the framebuffer was kept before and stays kept */
    CHECK(!d[3].allowed); /* the unrelated carve-out stays denied */
    CHECK_EQ(el2_agx_map_keep(d, 4, &m), 0); /* second pass keeps nothing */
    /* a claim that does not cover the entry whole keeps nothing (add() refuses it; this is the backstop) */
    {
        struct el2_agx_map partial = { .n = 1, .e = { { 0x10bd0000000ULL, 0x4000 } } };

        CHECK_EQ(el2_agx_map_keep(d, 4, &partial), 0);
        CHECK(!d[3].allowed);
    }
    CHECK_EQ(el2_agx_map_keep(NULL, 4, &m), 0);
    CHECK_EQ(el2_agx_map_keep(d, 4, NULL), 0);
}

/* Every UAT page level (agx_uat.h) registers the same way: the 16 KiB pages the walker reads, from the
 * GPTBAT through both bank roots, the PDE and leaf tables, the shared-L2 L3 page to the handoff page.
 * EL2 registers at the 4 KiB stage-2 granule, so a page-exact window covers any sub-page the policy is
 * asked about; what is not 4 KiB aligned is not a valid registration. */
TEST(every_uat_level_page_registers_and_covers)
{
    static const struct {
        const char *level;
        u64 base;
    } pages[] = {
        { "gptbat",       0x10050000000ULL },
        { "root bank 0",  0x10050004000ULL },
        { "root bank 1",  0x10050008000ULL },
        { "pde table",    0x1005000c000ULL },
        { "leaf table",   0x10050010000ULL },
        { "shared-l2 l3", 0x10050014000ULL },
        { "handoff page", 0x10050018000ULL },
    };
    struct el2_agx_map m = {0};

    for (u32 i = 0; i < sizeof pages / sizeof pages[0]; i++) {
        CHECK_EQ(el2_agx_map_add(&m, pages[i].base, 0x4000, NULL, 0, NULL, 0), EL2_AGX_MAP_OK);
        CHECK(el2_agx_map_covers(&m, pages[i].base, 0x4000));
        CHECK(el2_agx_map_covers(&m, pages[i].base + 0x1000, 0x1000));
        /* not 4 KiB aligned: refused, whatever level it belongs to */
        CHECK_EQ(el2_agx_map_add(&m, pages[i].base + 0x800, 0x4000, NULL, 0, NULL, 0), EL2_AGX_MAP_INVAL);
    }
    CHECK_EQ(m.n, sizeof pages / sizeof pages[0]);
    CHECK(el2_agx_map_covers(&m, 0x10050000000ULL, 7 * 0x4000ULL));
}

/* The the analysis RTKit-buffer rule as a GPU-local regression: a buffer request is answered only with pages
 * the map covers; a pre-allocated page in a TZ region or an unregistered page is refused, exactly the
 * rtkit.c behaviour for a buffer mmu_el2_readable() denies (rtkit_handle_buffer_request). */
TEST(rtkit_buffer_pages_are_accepted_only_registered)
{
    struct agx_range blockers[4];
    u32 nb = blockers_of(tz_ans, 1, blockers, 4);
    struct el2_agx_map m = {0};
    /* the KMD's answer: driver-allocated guest RAM below the top */
    const u64 buf = 0x10060000000ULL;

    CHECK_EQ(el2_agx_map_add(&m, buf, 0x4000, blockers, nb, NULL, 0), EL2_AGX_MAP_OK);
    CHECK(el2_agx_map_covers(&m, buf, 0x4000)); /* the reply may name the buffer */
    /* a pre-allocated page inside the ANS TZ region is refused, not faulted on */
    CHECK_EQ(el2_agx_map_add(&m, 0x10bd9a60000ULL, 0x4000, blockers, nb, NULL, 0), EL2_AGX_MAP_BLOCK);
    CHECK(!el2_agx_map_covers(&m, 0x10bd9a60000ULL, 0x4000));
    /* an unregistered page (whatever the firmware asked for) is not mapped before validation */
    CHECK(!el2_agx_map_covers(&m, 0x10070000000ULL, 0x4000));
    /* replace: revoke the old buffer before its pages can be reused, then register the new one */
    CHECK_EQ(el2_agx_map_del(&m, buf, 0x4000), EL2_AGX_MAP_OK);
    CHECK(!el2_agx_map_covers(&m, buf, 0x4000));
    CHECK_EQ(el2_agx_map_add(&m, 0x10060010000ULL, 0x8000, blockers, nb, NULL, 0), EL2_AGX_MAP_OK);
    CHECK(el2_agx_map_covers(&m, 0x10060010000ULL, 0x8000));
}
