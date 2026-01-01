// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* M2 memory-model prototype: agx_xl_apply (core/agx_ptxlat.c): VidMm's UPDATE_PAGE_TABLE entries (64 KB and 4 KB, one carve-out segment) into one user context's 16 KiB UAT leaves */
#include <stdio.h>
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_ptxlat.h"
#include "agx_chan.h"

static fake_os f;
static struct agx_uat base, cu;
static struct agx_xl_ctx xc;
/* segment 1: GPU-side BaseAddress 0x1000000000, real carve-out at 0x900000000 (64 KB aligned), 256 MiB */
static const struct agx_xl_seg seg[1] = {{0x1000000000ull, 0x900000000ull, 0x10000000ull}};
#define VA0 0x10000000ull

static void setup(void)
{
    fake_os_init(&f);
    CHECK_EQ(agx_uat_init(&base, &f.os), AGX_OK);
    CHECK_EQ(agx_uat_ctx_init(&cu, &base, &f.os), AGX_OK);
    agx_xl_init(&xc, &cu, seg, 1, 1);
}

static uint64_t leaf_pa(uint64_t va)
{
    const unsigned top = va >> 36 & 63, pd = va >> 25 & 2047, pt = va >> 14 & 2047;
    uint64_t pa = 0;
    enum agx_uat_class cls;
    _Bool b1;

    if (!cu.leaf[0][top] || !cu.leaf[0][top][pd] || !agx_uat_pte_decode(cu.leaf[0][top][pd][pt], &pa, &cls, &b1))
        return 0;
    return pa;
}

static struct agx_xl_pte pte64(uint64_t seg_off) /* a valid entry of segment 1 at the given offset, address given as PFN */
{
    return (struct agx_xl_pte){.valid = 1, .segment = 1, .page_addr = (0x1000000000ull + seg_off) >> 12};
}

TEST(a_64kb_entry_becomes_four_uat_leaves_in_the_carveout) {
    struct agx_xl_pte e[2] = {pte64(0x20000), pte64(0x30000)}; /* two consecutive 64 KB pages */
    struct agx_xl_upd u = {.level = 0, .use64k = 1, .first_pte_va = VA0, .num = 2, .e = e};
    struct agx_xl_res r;

    setup();
    CHECK_EQ(agx_xl_apply(&xc, &u, &r), AGX_OK);
    for (unsigned i = 0; i < 8; i++)
        CHECK_EQ(leaf_pa(VA0 + i * 0x4000ull), 0x900020000ull + i * 0x4000ull);
    CHECK_EQ(leaf_pa(VA0 + 8 * 0x4000ull), 0);
    CHECK(xc.n_ent64 == 2 && xc.n_map == 1); /* contiguous in VA and physically: one stretch */
    CHECK_EQ(r.inv_bytes, 0u);               /* invalid -> valid needs no invalidate */
}

TEST(a_valid_entry_over_a_mapped_va_replaces_the_old_leaves_with_an_invalidate_span) {
    struct agx_xl_pte a[1] = {pte64(0x20000)}, b[1] = {pte64(0x50000)};
    struct agx_xl_upd ua = {.level = 0, .use64k = 1, .first_pte_va = VA0, .num = 1, .e = a}, ub = {.level = 0, .use64k = 1, .first_pte_va = VA0, .num = 1, .e = b};
    struct agx_xl_res r;

    setup();
    CHECK_EQ(agx_xl_apply(&xc, &ua, &r), AGX_OK);
    CHECK_EQ(agx_xl_apply(&xc, &ub, &r), AGX_OK); /* VidMm never unmapped the old allocation */
    for (unsigned i = 0; i < 4; i++)
        CHECK_EQ(leaf_pa(VA0 + i * 0x4000ull), 0x900050000ull + i * 0x4000ull);
    CHECK(xc.n_replace == 1 && r.inv_bytes == 0x10000u);
}

TEST(non_contiguous_entries_make_separate_runs_and_invalid_entries_unmap_with_an_invalidate_span) {
    struct agx_xl_pte e[3] = {pte64(0x20000), pte64(0x80000), pte64(0x40000)};
    struct agx_xl_upd u = {.level = 0, .use64k = 1, .first_pte_va = VA0, .num = 3, .e = e};
    struct agx_xl_pte inv[2] = {{0}, {0}};
    struct agx_xl_upd ui = {.level = 0, .use64k = 1, .first_pte_va = VA0 + 0x10000, .num = 2, .e = inv};
    struct agx_xl_res r;

    setup();
    CHECK_EQ(agx_xl_apply(&xc, &u, &r), AGX_OK);
    CHECK_EQ(leaf_pa(VA0 + 0x10000), 0x900080000ull);
    CHECK_EQ(leaf_pa(VA0 + 0x20000), 0x900040000ull);
    CHECK_EQ(agx_xl_apply(&xc, &ui, &r), AGX_OK);
    CHECK_EQ(leaf_pa(VA0), 0x900020000ull);
    CHECK_EQ(leaf_pa(VA0 + 0x10000), 0);
    CHECK_EQ(leaf_pa(VA0 + 0x2c000), 0);
    CHECK(r.inv_va == VA0 + 0x10000 && r.inv_bytes == 0x20000);
    CHECK_EQ(xc.n_unmap, 2u);
}

/* 021: "PB update refused ... gpuva why 5" (AGX_GPUVA_E_LEN): VidMm invalidates 4 KB entries, the UAT leaf is 16 KiB */
static void map4k(unsigned first, unsigned n)
{
    struct agx_xl_pte e[16];
    struct agx_xl_upd u = {.level = 0, .use64k = 0, .first_pte_va = VA0 + first * 0x1000ull, .num = n, .e = e};
    struct agx_xl_res r;

    for (unsigned i = 0; i < n; i++)
        e[i] = pte64(0x20000 + (first + i) * 0x1000ull);
    CHECK_EQ(agx_xl_apply(&xc, &u, &r), AGX_OK);
}

TEST(sixteen_invalid_4kb_entries_unmap_the_four_leaves_without_a_refusal) {
    struct agx_xl_pte inv[16];
    struct agx_xl_upd ui = {.level = 0, .use64k = 0, .first_pte_va = VA0, .num = 16, .e = inv};
    struct agx_xl_res r;

    memset(inv, 0, sizeof inv);
    setup();
    map4k(0, 16);
    CHECK_EQ(leaf_pa(VA0 + 0xc000), 0x900020000ull + 0xc000);
    CHECK_EQ(agx_xl_apply(&xc, &ui, &r), AGX_OK);
    for (unsigned i = 0; i < 4; i++)
        CHECK_EQ(leaf_pa(VA0 + i * 0x4000ull), 0);
    CHECK(xc.n_refused == 0 && xc.n_unmap == 16 && xc.n_unmap_part == 0);
    CHECK(r.inv_va == VA0 && r.inv_bytes == 0x10000);
    ui.repeat = 1;                                    /* a Repeat of one invalid entry over 16 pages: the same run */
    map4k(0, 16);
    CHECK_EQ(agx_xl_apply(&xc, &ui, &r), AGX_OK);
    CHECK_EQ(leaf_pa(VA0), 0);
    CHECK_EQ(xc.n_refused, 0u);
}

TEST(a_partly_invalidated_leaf_is_unmapped_whole_and_the_extra_pages_are_counted) { /* SECFIX1 F5a: the whole leaf goes, a stale translation is never left behind */
    struct agx_xl_pte inv[7];
    struct agx_xl_upd ui = {.level = 0, .use64k = 0, .first_pte_va = VA0 + 0x1000, .num = 7, .e = inv};   /* pages 1..7: leaves 0 and 1 */
    struct agx_xl_res r;

    memset(inv, 0, sizeof inv);
    setup();
    map4k(0, 16);
    CHECK_EQ(agx_xl_apply(&xc, &ui, &r), AGX_OK);
    CHECK_EQ(leaf_pa(VA0), 0);                         /* page 0 was valid, its leaf goes with page 1 */
    CHECK_EQ(leaf_pa(VA0 + 0x4000), 0);
    CHECK_EQ(leaf_pa(VA0 + 0x8000), 0x900020000ull + 0x8000);
    CHECK(xc.n_refused == 0 && xc.n_unmap_part == 1);
}

TEST(upper_levels_are_only_counted_and_the_address_may_be_a_byte_address) {
    struct agx_xl_pte e[1] = {pte64(0x20000)};
    struct agx_xl_upd up = {.level = 1, .use64k = 0, .first_pte_va = VA0, .num = 1, .e = e};
    struct agx_xl_upd u = {.level = 0, .use64k = 1, .first_pte_va = VA0, .num = 1, .e = e};

    setup();
    CHECK_EQ(agx_xl_apply(&xc, &up, NULL), AGX_OK);
    CHECK_EQ(xc.n_upd_upper, 1u);
    agx_xl_init(&xc, &cu, seg, 1, 0); /* byte address */
    e[0].page_addr = 0x1000020000ull;
    e[0].page_addr = 0x1000020000ull;
    CHECK_EQ(agx_xl_apply(&xc, &u, NULL), AGX_OK);
    CHECK_EQ(leaf_pa(VA0), 0x900020000ull);
}

TEST(every_refusal_names_its_reason_and_the_entry) {
    struct agx_xl_res r;
    struct agx_xl_pte good = pte64(0x20000), bad_seg = pte64(0x20000), out = pte64(0x10000000), zero = {.valid = 1, .zero = 1}, large = good;
    struct agx_xl_pte e[2];
    struct agx_xl_upd u = {.level = 0, .use64k = 1, .first_pte_va = VA0, .num = 1, .e = &good};

    setup();
    CHECK_EQ(agx_xl_apply(&xc, &u, &r), AGX_OK);
    u.first_pte_va = 0;
    CHECK_EQ(agx_xl_apply(&xc, &u, &r), AGX_EINVAL);
    CHECK_EQ(r.why, AGX_XL_E_ARG);
    u.first_pte_va = VA0 + 0x100000;
    bad_seg.segment = 3;
    u.e = &bad_seg;
    CHECK_EQ(agx_xl_apply(&xc, &u, &r), AGX_EINVAL);
    CHECK_EQ(r.why, AGX_XL_E_SEGMENT);
    u.e = &out; /* offset 0x10000000 + 64 KB is past the end of the segment */
    CHECK_EQ(agx_xl_apply(&xc, &u, &r), AGX_EINVAL);
    CHECK_EQ(r.why, AGX_XL_E_SEGMENT);
    large.large_page = 1;
    u.e = &large;
    CHECK_EQ(agx_xl_apply(&xc, &u, &r), AGX_EINVAL);
    CHECK_EQ(r.why, AGX_XL_E_LARGE);
    u.e = &zero; /* zero + valid: treated as invalid, reported */
    CHECK_EQ(agx_xl_apply(&xc, &u, &r), AGX_OK);
    CHECK(r.why == AGX_XL_E_ZERO && xc.n_zero == 1);
    e[0] = good;
    e[1] = (struct agx_xl_pte){0};
    u.e = e;
    u.num = 8;
    u.repeat = 1; /* repeat of a valid entry: refused */
    CHECK_EQ(agx_xl_apply(&xc, &u, &r), AGX_EINVAL);
    CHECK_EQ(r.why, AGX_XL_E_REPEAT);
    CHECK_EQ(leaf_pa(VA0 + 0x100000), 0); /* nothing written by the refusals */
}

TEST(a_4kb_update_is_applied_only_when_it_is_a_whole_16kib_leaf) {
    struct agx_xl_pte e[4];
    struct agx_xl_upd u = {.level = 0, .use64k = 0, .first_pte_va = VA0, .num = 4, .e = e};
    struct agx_xl_res r;

    setup();
    for (unsigned i = 0; i < 4; i++)
        e[i] = (struct agx_xl_pte){.valid = 1, .segment = 1, .page_addr = (0x1000000000ull + 0x4000 + i * 0x1000) >> 12};
    CHECK_EQ(agx_xl_apply(&xc, &u, &r), AGX_OK);
    CHECK_EQ(leaf_pa(VA0), 0x900004000ull);
    u.first_pte_va = VA0 + 0x4000 + 0x1000; /* starts inside a leaf */
    u.num = 3;
    CHECK_EQ(agx_xl_apply(&xc, &u, &r), AGX_OK);        /* agx-int3: no whole leaf in it: skipped and counted, not refused */
    CHECK(xc.n_map_part == 3 && xc.n_refused == 0);
    CHECK_EQ(leaf_pa(VA0 + 0x4000), 0); /* the partial leaf stays unmapped: a clean fault, not a wrong picture */
    u.first_pte_va = VA0 + 0x8000;
    u.num = 4;
    e[2].page_addr += 0x10; /* the third 4 KB page is not physically consecutive */
    CHECK_EQ(agx_xl_apply(&xc, &u, &r), AGX_EINVAL);
    CHECK(r.gpuva.why == AGX_GPUVA_E_PFN_SPLIT);
    CHECK_EQ(xc.n_ent4k, 11u);
}

/* agx-int3: M2-PREP 70.1 "PB update refused ... gpuva why 5" once per process: VidMm's own single 4 KB entry (start=16 num=1 at a 64 KB aligned VA) */
TEST(a_single_4kb_valid_entry_is_skipped_and_counted_not_refused) {
    struct agx_xl_pte e[1] = {pte64(0x20000)};
    struct agx_xl_upd u = {.level = 0, .use64k = 0, .first_pte_va = VA0 + 0x10000, .num = 1, .e = e};
    struct agx_xl_res r;

    setup();
    CHECK_EQ(agx_xl_apply(&xc, &u, &r), AGX_OK);
    CHECK(xc.n_refused == 0 && xc.n_map == 1 && xc.n_map_part == 1 && r.why == AGX_XL_OK);
    CHECK_EQ(leaf_pa(VA0 + 0x10000), 0);
}

TEST(a_valid_run_with_partial_edges_maps_its_whole_leaves_at_the_right_addresses) {
    struct agx_xl_pte e[7];
    struct agx_xl_upd u = {.level = 0, .use64k = 0, .first_pte_va = VA0 + 0x1000, .num = 7, .e = e};   /* pages 1..7: leaf 0 partly, leaf 1 whole */
    struct agx_xl_res r;

    setup();
    for (unsigned i = 0; i < 7; i++)
        e[i] = pte64(0x20000 + (1 + i) * 0x1000ull);
    CHECK_EQ(agx_xl_apply(&xc, &u, &r), AGX_OK);
    CHECK_EQ(leaf_pa(VA0), 0);
    CHECK_EQ(leaf_pa(VA0 + 0x4000), 0x900020000ull + 0x4000);
    CHECK_EQ(leaf_pa(VA0 + 0x8000), 0);
    CHECK(xc.n_refused == 0 && xc.n_map_part == 3);
    /* the tail partial: pages 4..10 = leaf 1 whole, leaf 2 partly (pages 8..10) */
    setup();
    u.first_pte_va = VA0 + 0x4000;
    u.num = 7;
    for (unsigned i = 0; i < 7; i++)
        e[i] = pte64(0x20000 + (4 + i) * 0x1000ull);
    CHECK_EQ(agx_xl_apply(&xc, &u, &r), AGX_OK);
    CHECK_EQ(leaf_pa(VA0 + 0x4000), 0x900020000ull + 0x4000);
    CHECK_EQ(leaf_pa(VA0 + 0x8000), 0);
    CHECK(xc.n_refused == 0 && xc.n_map_part == 3);
}

TEST(the_driver_windows_stay_out_of_the_vidmm_map) {
    struct agx_xl_pte e = pte64(0x20000);
    struct agx_xl_upd u = {.level = 0, .use64k = 1, .first_pte_va = AGX_KSM_GPU_R6_BASE + 0x1000000, .num = 1, .e = &e};
    struct agx_xl_res r;

    setup();
    CHECK_EQ(agx_xl_apply(&xc, &u, &r), AGX_EINVAL);
    CHECK(r.why == AGX_XL_E_GPUVA && r.gpuva.why == AGX_GPUVA_E_RESERVED);
}

/* CACHEMAP: the default class of a process stays GPU_RW (0x308); agx_xl_set_user_cached switches the mappings made afterwards (and the replay's class) to GPU_RW_CACHED, only AttrIndx differs */
static uint64_t leaf_pte(uint64_t va)
{
    return cu.leaf[0][va >> 36 & 63][va >> 25 & 2047][va >> 14 & 2047];
}

TEST(cachemap_default_class_is_uncached_gpu_rw) {
    struct agx_xl_pte e = pte64(0x20000);
    struct agx_xl_upd u = {.level = 0, .use64k = 1, .first_pte_va = VA0, .num = 1, .e = &e};
    struct agx_xl_res r;

    setup();
    CHECK_EQ(xc.cls, AGX_UAT_CLASS_GPU_RW);
    CHECK_EQ(agx_xl_apply(&xc, &u, &r), AGX_OK);
    CHECK_EQ(leaf_pte(VA0) >> 2 & 7, 2); /* AttrIndx 2: uncached, flags 0x308 */
    CHECK_EQ(leaf_pte(VA0), agx_uat_pte_encode(0x900020000ull, AGX_UAT_CLASS_GPU_RW, false));
}

TEST(cachemap_user_cached_maps_attrindx_0_and_back) {
    struct agx_xl_pte e = pte64(0x20000);
    struct agx_xl_upd u = {.level = 0, .use64k = 1, .first_pte_va = VA0, .num = 1, .e = &e};
    struct agx_xl_res r;

    setup();
    CHECK_EQ(agx_xl_set_user_cached(&xc, 1), AGX_UAT_CLASS_GPU_RW_CACHED);
    CHECK_EQ(agx_xl_apply(&xc, &u, &r), AGX_OK);
    CHECK_EQ(leaf_pte(VA0) >> 2 & 7, 0); /* AttrIndx 0: cacheable, flags 0x300 */
    CHECK_EQ(leaf_pte(VA0), agx_uat_pte_encode(0x900020000ull, AGX_UAT_CLASS_GPU_RW_CACHED, false));
    CHECK_EQ(leaf_pa(VA0), 0x900020000ull);
    CHECK_EQ(agx_xl_set_user_cached(&xc, 0), AGX_UAT_CLASS_GPU_RW);
}
