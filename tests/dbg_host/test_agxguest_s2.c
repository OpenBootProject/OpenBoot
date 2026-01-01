// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Task H, design 7 check 2: the launch-time self-check walks the BUILT stage-2 tables (el2_s2_ipa_mapped) for the ranges that must stay hidden, with the
 * pure walk logic of agx_guest.c (agx_guest_s2_selfcheck). Here the tables are the real builder's (el2_stage2.c) on the M5 Pro ANS / SART values and a
 * fake ADT, the ranges are collected through the same report callbacks el2_guest.c uses (el2_s2_unmap_ans_report, el2_s2_unmap_usbpt_dart_report). */
#include "dbg_test.h"
#include "el2_stage2.h"
#include "agx_guest.h"
#include "fake_adt.h"
#include <string.h>

static struct el2_s2 s;

static void flush(void)
{
}

static void init(void)
{
    el2_s2_init(&s, flush);
}

static bool mapped(void *ctx, u64 ipa)
{
    return el2_s2_ipa_mapped(ctx, ipa);
}

#define MAXR 16
struct seen {
    struct agx_gate_range r[MAXR];
    u32 n;
};

static void collect(void *ctx, u64 base, u64 size, const char *shared)
{
    struct seen *w = ctx;

    (void)shared;
    if (w->n < MAXR)
        w->r[w->n++] = (struct agx_gate_range){base, size, "ans-sart"};
}

/* below DRAM only el2_s2_unmap_page exists (el2_s2_unmap_range is DRAM-only): the pages of [base, base + size), true when none failed */
static bool unmap_pages(struct el2_s2 *t, u64 base, u64 size)
{
    for (u64 ipa = base & ~0xfffULL; ipa < base + size; ipa += 0x1000)
        if (el2_s2_unmap_page(t, ipa) < 0)
            return false;
    return true;
}

static const struct fake_adt_node ans_nodes[] = {
    {"ans", 8, {{0x419600000ULL, 0x88000}, {0x419050000ULL, 0x4000}, {0x41dcc0000ULL, 0x60010}, {0x41b000000ULL, 0x18000},
                {0x41db90000ULL, 0xc000}, {0x41dd47c00ULL, 0x4000}, {0x45dcc0000ULL, 0x10000}, {0x41dc50000ULL, 0xc000}}},
    {"sart-ans", 1, {{0x41dd44000ULL, 0x4000}}},
};

TEST(selfcheck_is_clean_after_the_real_unmap_of_the_ans_and_sart_pages)
{
    struct seen w = {0};
    u64 ipa = 5;

    init();
    CHECK(el2_s2_unmap_ans_report(&s, fake_adt_set(ans_nodes, 2), collect, &w) != EL2_S2_ANS_FAILED);
    CHECK_EQ(w.n, 9);
    CHECK_EQ(agx_guest_s2_selfcheck(w.r, w.n, mapped, &s, &ipa), 0);
    CHECK_EQ(ipa, 0);
}

TEST(selfcheck_finds_a_range_the_tables_still_map)
{
    struct seen w = {0};
    u64 ipa = 0;
    struct el2_s2 fresh;

    init();
    CHECK(el2_s2_unmap_ans_report(&s, fake_adt_set(ans_nodes, 2), collect, &w) != EL2_S2_ANS_FAILED);
    /* the same ranges against tables that never unmapped them: the first range, its first page */
    el2_s2_init(&fresh, flush);
    CHECK_EQ(agx_guest_s2_selfcheck(w.r, w.n, mapped, &fresh, &ipa), 1);
    CHECK_EQ(ipa, w.r[0].base);
    /* only the first range unmapped (the plan said all nine): the self-check names the second */
    el2_s2_init(&fresh, flush);
    CHECK(unmap_pages(&fresh, w.r[0].base, w.r[0].size));
    CHECK_EQ(agx_guest_s2_selfcheck(w.r, w.n, mapped, &fresh, &ipa), 2);
    CHECK_EQ(ipa, w.r[1].base);
}

TEST(selfcheck_catches_one_page_left_in_the_middle_of_a_range)
{
    struct agx_gate_range r[1] = {{0x419600000ULL, 0x88000, "ans reg 0"}};
    u64 ipa = 0;
    int rc;

    init();
    CHECK(unmap_pages(&s, 0x419600000ULL, 0x40000));
    CHECK(unmap_pages(&s, 0x419641000ULL, 0x47000)); /* skips the page at 0x419640000 */
    rc = agx_guest_s2_selfcheck(r, 1, mapped, &s, &ipa);
    CHECK_EQ(rc, 1);
    CHECK_EQ(ipa, 0x419640000ULL);
    CHECK(unmap_pages(&s, 0x419640000ULL, 0x1000));
    CHECK_EQ(agx_guest_s2_selfcheck(r, 1, mapped, &s, &ipa), 0);
}

TEST(selfcheck_on_the_usb_dart_pages_through_the_report_variant)
{
    static const struct fake_adt_node usb[] = {
        {"dart-usb1", 4, {{0x502f00000ULL, 0x4000}, {0x502f04000ULL, 0x4000}, {0x502f08000ULL, 0x4000}, {0x502f0c000ULL, 0x4000}}},
    };
    struct seen w = {0};
    u64 ipa = 0;
    u32 pages;

    init();
    pages = el2_s2_unmap_usbpt_dart_report(&s, fake_adt_set(usb, 1), 1u << 1, collect, &w);
    CHECK(pages != EL2_S2_ANS_FAILED && pages > 0);
    CHECK_EQ(w.n, 2); /* reg[0] and reg[1] only: reg[2], reg[3] are the shared blocks */
    CHECK_EQ(agx_guest_s2_selfcheck(w.r, w.n, mapped, &s, &ipa), 0);
    CHECK(mapped(&s, 0x502f08000ULL)); /* reg[2] stays mapped */
    /* the plain variant is the report variant with no callback: same pages */
    init();
    CHECK_EQ(el2_s2_unmap_usbpt_dart(&s, fake_adt_set(usb, 1), 1u << 1), pages);
    /* a port that is not in the mask: nothing unmapped, nothing reported */
    memset(&w, 0, sizeof w);
    init();
    CHECK_EQ(el2_s2_unmap_usbpt_dart_report(&s, fake_adt_set(usb, 1), 0, collect, &w), 0);
    CHECK_EQ(w.n, 0);
}

TEST(selfcheck_on_a_dram_range_unmapped_whole_blocks_and_pages)
{
    /* the RAM media / rehearsal overlay shape: DRAM, unmapped through el2_s2_unmap */
    struct agx_gate_range r[1] = {{EL2_S2_DRAM_BASE + 0x10000000ULL, 0x4200000, "obmedia ram"}};
    u64 ipa = 0;

    init();
    CHECK_EQ(agx_guest_s2_selfcheck(r, 1, mapped, &s, &ipa), 1); /* mapped by default (DRAM identity map) */
    CHECK(el2_s2_unmap(&s, r[0].base, r[0].size));
    CHECK_EQ(agx_guest_s2_selfcheck(r, 1, mapped, &s, &ipa), 0);
    CHECK(mapped(&s, r[0].base - 0x1000));
    CHECK(mapped(&s, r[0].base + r[0].size));
}
