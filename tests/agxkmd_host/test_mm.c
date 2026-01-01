// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <stdio.h>
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_mm.h"
#include "agx_rtkit.h"
#include "fake_uat_walk.h"

#define PA0 0x800004000ULL /* 16 KiB aligned, below 2^42 */
#define PG AGX_UAT_PAGE

static fake_os f;
static struct agx_uat u;
static struct agx_mm mm;

static void setup(void)
{
    fake_os_init(&f);
    f.low_pa = 2; /* table PAs fit the 42-bit field (and 41 bits, so an L3 page links into the shared L2, AU4-4), so the walker can compare them */
    CHECK_EQ(agx_uat_init(&u, &f.os), AGX_OK);
    u.gptbat[0] = agx_uat_ttb(&u, 0);
    u.gptbat[1] = agx_uat_ttb1(&u, 0);
    CHECK_EQ(agx_mm_init(&mm, &f.os, &u), AGX_OK);
}

/* ---- AU4-4 fixture: slot-2 maps (FW8, FW9) go through the shared L2 ---- */
/* a fake shared-L2 page (gfx-shared-l2-region-base); the PA is the M5 ADT value [PROVEN ioreg 12271], a label here */
static uint64_t shl2_page[AGX_UAT_SHL2_ENTRIES] __attribute__((aligned(0x4000)));
#define SHL2_PA 0x10bfff24000ULL

static void with_shl2(void)
{
    f.low_pa = 2; /* L3 pages must be linkable: PA below 2^41 */
    memset(shl2_page, 0, sizeof shl2_page);
    u.shl2 = shl2_page;
    u.shl2_pa = SHL2_PA;
}

static bool shl2_all_zero(void)
{
    for (unsigned i = 0; i < AGX_UAT_SHL2_ENTRIES; i++)
        if (shl2_page[i])
            return false;
    return true;
}

/* every alloc_coherent call counts; one may be made to fail, as in test_rtkit.c */
static unsigned nallocs, fail_from_alloc; /* fail_from_alloc: 1-based number of the first call that fails, 0 = never */
static void *(*real_alloc)(agx_os *, size_t, size_t, uint64_t *);

static void *spy_alloc(agx_os *os, size_t bytes, size_t align, uint64_t *out_pa)
{
    nallocs++;
    if (fail_from_alloc && nallocs >= fail_from_alloc)
        return NULL;
    return real_alloc(os, bytes, align, out_pa);
}

static void spy_allocs(void)
{
    real_alloc = f.os.alloc_coherent;
    f.os.alloc_coherent = spy_alloc;
    nallocs = 0;
    fail_from_alloc = 0;
}

static bool mapped(uint64_t va, uint64_t *pa, uint64_t *leaf)
{
    return fake_uat_walk(&u, 0, va, pa, leaf);
}

TEST(mm_band_alloc_first_fit_16k) {
    uint64_t a, b, c, d, e, pa;

    setup();
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, PG, AGX_UAT_CLASS_FW, 1, &a), AGX_OK);
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0 + PG, 2 * PG, AGX_UAT_CLASS_FW, 2, &b), AGX_OK);
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0 + 3 * PG, PG, AGX_UAT_CLASS_FW, 3, &c), AGX_OK);
    CHECK_EQ(a, AGX_MM_SEGMENT_BASE);
    CHECK_EQ(b, a + PG); /* back to back */
    CHECK_EQ(c, b + 2 * PG);
    CHECK_EQ(mm.n, 3);
    /* free the middle one before the firmware is live: the hole is reused, first fit */
    CHECK_EQ(agx_mm_unmap(&mm, b), AGX_OK);
    CHECK(!mapped(b, &pa, NULL));
    CHECK(!mapped(b + PG, &pa, NULL));
    CHECK(mapped(a, &pa, NULL) && mapped(c, &pa, NULL)); /* the neighbours stay */
    CHECK_EQ(mm.n, 2);
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0 + 8 * PG, PG, AGX_UAT_CLASS_FW, 4, &d), AGX_OK);
    CHECK_EQ(d, b); /* fits the 2-page hole, taking its start */
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0 + 9 * PG, 2 * PG, AGX_UAT_CLASS_FW, 5, &e), AGX_OK);
    CHECK_EQ(e, c + PG); /* the 1-page rest of the hole is too small: after the last extent */
    CHECK_EQ(mm.n, 4);
    /* the list is sorted by va and its entries do not overlap */
    for (unsigned i = 1; i < mm.n; i++)
        CHECK(mm.ext[i - 1].va + mm.ext[i - 1].len <= mm.ext[i].va);
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0 + 12 * PG, PG, AGX_UAT_CLASS_FW, 6, &a), AGX_OK);
    CHECK_EQ(a, b + PG); /* the rest of the hole */
}

TEST(mm_map_rounds_len_up_and_records_the_extent) {
    uint64_t va, pa;

    setup();
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, 1, AGX_UAT_CLASS_SHARED_RW, 7, &va), AGX_OK);
    CHECK_EQ(va, AGX_MM_SEGMENT_BASE);
    CHECK_EQ(mm.ext[0].len, PG);
    CHECK_EQ(mm.ext[0].va, va);
    CHECK_EQ(mm.ext[0].pa, PA0);
    CHECK_EQ(mm.ext[0].owner, 7);
    CHECK_EQ(mm.ext[0].cls, AGX_UAT_CLASS_SHARED_RW);
    CHECK_EQ(mm.ext[0].band, AGX_MM_BAND_SEGMENT);
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0 + PG, PG + 1, AGX_UAT_CLASS_FW, 8, &va), AGX_OK);
    CHECK_EQ(va, AGX_MM_SEGMENT_BASE + PG);
    CHECK_EQ(mm.ext[1].len, 2 * PG);
    CHECK(mapped(va + PG, &pa, NULL)); /* both pages of the rounded length are mapped */
    CHECK_EQ(pa, PA0 + 2 * PG);
    CHECK(!mapped(va + 2 * PG, &pa, NULL));
}

TEST(mm_map_installs_class_a_leaf) {
    uint64_t va, pa, leaf;

    setup();
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, 2 * PG, AGX_UAT_CLASS_FW, 1, &va), AGX_OK);
    CHECK(mapped(va, &pa, &leaf));
    CHECK_EQ(pa, PA0);
    CHECK_EQ(leaf, 0x0080000000000c0bULL | PA0); /* D:1185 [PROVEN], bank 0 */
    CHECK(mapped(va + PG, &pa, &leaf));
    CHECK_EQ(leaf, 0x0080000000000c0bULL | (PA0 + PG));
    /* another class and band: the leaf follows the class the caller named */
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0 + 2 * PG, PG, AGX_UAT_CLASS_SHARED_RW, 2, &va), AGX_OK);
    CHECK(mapped(va, &pa, &leaf));
    CHECK_EQ(leaf, 0x00c0000000000c43ULL | (PA0 + 2 * PG)); /* D:1187 */
}

TEST(mm_unmap_refused_after_fw_live) {
    uint64_t va, pa;

    setup();
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, 2 * PG, AGX_UAT_CLASS_FW, 1, &va), AGX_OK);
    u.fw_live = true;
    CHECK_EQ(agx_mm_unmap(&mm, va), AGX_EUNRESOLVED);
    CHECK(strstr(f.last_log, "unmap refused while the firmware is live") != NULL);
    CHECK_EQ(mm.n, 1); /* still recorded */
    CHECK(mapped(va, &pa, NULL) && mapped(va + PG, &pa, NULL));
    CHECK_EQ(agx_mm_unmap(&mm, va + PG), AGX_EINVAL); /* not the start of an extent: EINVAL comes first */
    /* growing still works, and never reuses a live VA */
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0 + 4 * PG, PG, AGX_UAT_CLASS_FW, 2, &pa), AGX_OK);
    CHECK_EQ(pa, va + 2 * PG);
}

TEST(mm_unmap_of_an_unknown_va_is_einval) {
    uint64_t va;

    setup();
    CHECK_EQ(agx_mm_unmap(&mm, AGX_MM_SEGMENT_BASE), AGX_EINVAL); /* empty list */
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, 2 * PG, AGX_UAT_CLASS_FW, 1, &va), AGX_OK);
    CHECK_EQ(agx_mm_unmap(&mm, va + PG), AGX_EINVAL);
    CHECK_EQ(agx_mm_unmap(&mm, va - PG), AGX_EINVAL);
    CHECK_EQ(mm.n, 1);
    CHECK_EQ(agx_mm_unmap(&mm, va), AGX_OK);
    CHECK_EQ(agx_mm_unmap(&mm, va), AGX_EINVAL); /* a second unmap */
}

/* AU4-4 (renamed from mm_bands_never_overlap_firmware_private_vm_or_aperture9): range 9 is a band now (FW9), the reserved ranges are the
 * firmware's private VM and the HOSTPTR window; the firmware-visible bands lie in slot 2, the segment band in bank 0 */
TEST(mm_bands_never_overlap_firmware_private_vm_or_hostptr) {
    for (unsigned b = 0; b < AGX_MM_BANDS; b++) {
        uint64_t base = agx_mm_band_base((enum agx_mm_band)b), end = agx_mm_band_end((enum agx_mm_band)b);

        CHECK(end > base);
        CHECK_EQ(base & (PG - 1), 0);
        CHECK_EQ(end & (PG - 1), 0);
        CHECK_EQ(agx_mm_overlaps_reserved(base, end - base), b == AGX_MM_BAND_HOSTPTR);
        if (b == AGX_MM_BAND_SEGMENT)
            CHECK(end - 1 < (1ULL << 42)); /* bank 0: VA bit 42 clear, GPU-only memory */
        else
            CHECK(agx_fwcpu_va_ok(base, end - base)); /* firmware-visible: TTBR1 slot 2 */
        for (unsigned c = 0; c < b; c++) /* bands are disjoint */
            CHECK(end <= agx_mm_band_base((enum agx_mm_band)c) || base >= agx_mm_band_end((enum agx_mm_band)c));
    }
    /* the predicate itself, at the edges of both reserved ranges */
    CHECK(agx_mm_overlaps_reserved(AGX_MM_HOSTPTR_BASE, PG));
    CHECK(agx_mm_overlaps_reserved(AGX_MM_HOSTPTR_BASE - PG, 2 * PG));
    CHECK(agx_mm_overlaps_reserved(AGX_MM_HOSTPTR_BASE + AGX_MM_HOSTPTR_SIZE - PG, PG));
    CHECK(!agx_mm_overlaps_reserved(AGX_MM_HOSTPTR_BASE + AGX_MM_HOSTPTR_SIZE, PG));
    CHECK(!agx_mm_overlaps_reserved(AGX_MM_HOSTPTR_BASE - PG, PG));
    CHECK(agx_mm_overlaps_reserved(AGX_MM_FWPRIV_BASE, PG));
    CHECK(agx_mm_overlaps_reserved(AGX_MM_FWPRIV_BASE + AGX_MM_FWPRIV_SIZE - PG, PG));
    CHECK(!agx_mm_overlaps_reserved(AGX_MM_FWPRIV_BASE + AGX_MM_FWPRIV_SIZE, PG));
    CHECK(!agx_mm_overlaps_reserved(AGX_MM_FWPRIV_BASE - PG, PG));
    CHECK(agx_mm_overlaps_reserved(0, ~0ULL)); /* a range that wraps past 2^64 covers both */
    CHECK(agx_mm_overlaps_reserved(AGX_MM_FWPRIV_BASE - PG, ~0ULL)); /* wraps */
    CHECK(!agx_mm_overlaps_reserved(AGX_MM_FWPRIV_BASE, 0)); /* empty */
    CHECK(!agx_mm_overlaps_reserved(AGX_MM_SEGMENT_BASE, AGX_MM_SEGMENT_SIZE));
    CHECK(!agx_mm_overlaps_reserved(0xfffffffffffff000ULL, 0x1000)); /* the last page of the address space is neither */
}

/* AU4-4: the RTKit and fwinit constants against the bands (was: the bank-0 RTKIT band == AGX_RTKIT_BUF_VA_BASE, FW band from 0xf00000000) */
TEST(mm_band_bases_match_rtkit_and_bringup_constants) {
    CHECK_EQ(AGX_RTKIT_BUF_VA_BASE, AGX_MM_FW9_RTKIT_BASE);
    CHECK_EQ(AGX_RTKIT_BUF_VA_END, agx_mm_band_end(AGX_MM_BAND_FW9));
    CHECK_EQ(agx_mm_band_base(AGX_MM_BAND_FW8), AGX_MM_FW8_BASE);
    CHECK_EQ(agx_mm_band_base(AGX_MM_BAND_FW9), AGX_MM_FW9_BASE);
    CHECK_EQ(agx_mm_band_end(AGX_MM_BAND_FW8), AGX_MM_FW9_BASE);
    CHECK_EQ(agx_mm_band_base(AGX_MM_BAND_SEGMENT), AGX_MM_SEGMENT_BASE);
    CHECK_EQ(agx_mm_band_end(AGX_MM_BAND_SEGMENT), AGX_MM_SEGMENT_BASE + 0x40000000ULL); /* 1 GiB */
    CHECK_EQ(AGX_MM_SEGMENT_BASE, 0x1000000000ULL);
    CHECK_EQ(agx_mm_band_base(AGX_MM_BANDS), 0); /* unknown band */
    CHECK_EQ(agx_mm_band_end(AGX_MM_BANDS), 0);
}

TEST(mm_full_band_is_enomem) {
    uint64_t va = 0, pa;
    unsigned allocs;

    setup();
    /* the whole segment band in one extent */
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, AGX_MM_SEGMENT_SIZE, AGX_UAT_CLASS_FW, 1, &va), AGX_OK);
    CHECK_EQ(va, AGX_MM_SEGMENT_BASE);
    CHECK(mapped(AGX_MM_SEGMENT_BASE + AGX_MM_SEGMENT_SIZE - PG, &pa, NULL));
    allocs = f.live_allocs;
    va = 0x1234;
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, PG, AGX_UAT_CLASS_FW, 2, &va), AGX_ENOMEM);
    CHECK_EQ(va, 0x1234); /* untouched on failure */
    CHECK_EQ(mm.n, 1);
    CHECK_EQ(f.live_allocs, allocs); /* nothing mapped */
    CHECK(!mapped(AGX_MM_SEGMENT_BASE + AGX_MM_SEGMENT_SIZE, &pa, NULL)); /* and nothing leaked into the next band */
    /* a request bigger than the band cannot fit either, even in an empty band */
    setup();
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, AGX_MM_SEGMENT_SIZE + PG, AGX_UAT_CLASS_FW, 1, &va), AGX_ENOMEM);
    CHECK_EQ(mm.n, 0);
    /* other bands are independent of a full one (AU4-4: FW8, through the shared L2, was the bank-0 FW band) */
    with_shl2();
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_FW8, PA0, PG, AGX_UAT_CLASS_FWBUF_RO, 1, &va), AGX_OK);
    CHECK_EQ(va, AGX_MM_FW8_MAP_BASE); /* A8-MM: the part of FW8 above the fwinit bump allocator (was the band base) */
}

/* AU4-4: gart records 8 and 9 are back to back, so a full FW8 must not spill into FW9 (was: the bank-0 FW band below the segment band) */
TEST(mm_full_band_below_a_used_band_is_enomem_not_a_wrapped_gap) {
    uint64_t va = 0x55;

    setup();
    with_shl2();
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_FW9, PA0, PG, AGX_UAT_CLASS_SHARED_RW, 1, &va), AGX_OK); /* an extent in the band above */
    CHECK_EQ(va, AGX_MM_FW9_MAP_BASE); /* A8-MM (was the band base) */
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE, PA0, AGX_MM_FW8_SIZE, AGX_UAT_CLASS_FWBUF_RO, 2), AGX_OK); /* the whole FW8 band */
    CHECK_EQ(mm.n, 2);
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_FW8, PA0, PG, AGX_UAT_CLASS_FWBUF_RO, 3, &va), AGX_ENOMEM); /* never placed in range 9 */
    CHECK_EQ(mm.n, 2);
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_FW9, PA0, PG, AGX_UAT_CLASS_SHARED_RW, 4, &va), AGX_OK);
    CHECK_EQ(va, AGX_MM_FW9_MAP_BASE + PG);
    CHECK_EQ(mm.ext[0].band, AGX_MM_BAND_FW8); /* sorted by va: FW8 extent first */
}

TEST(mm_full_extent_table_is_enomem_and_maps_nothing) {
    uint64_t va, pa;

    setup();
    for (unsigned i = 0; i < AGX_MM_MAX_EXT; i++)
        CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, PG, AGX_UAT_CLASS_FW, i, &va), AGX_OK);
    CHECK_EQ(mm.n, AGX_MM_MAX_EXT);
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, PG, AGX_UAT_CLASS_FW, 999, &va), AGX_ENOMEM);
    CHECK(!mapped(AGX_MM_SEGMENT_BASE + (uint64_t)AGX_MM_MAX_EXT * PG, &pa, NULL)); /* no leaf was written for the refused map */
    /* freeing one makes room again */
    CHECK_EQ(agx_mm_unmap(&mm, AGX_MM_SEGMENT_BASE + 5 * PG), AGX_OK);
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, PG, AGX_UAT_CLASS_FW, 999, &va), AGX_OK);
    CHECK_EQ(va, AGX_MM_SEGMENT_BASE + 5 * PG);
}

TEST(mm_rejects_bad_arguments_and_leaves_no_trace) {
    uint64_t va = 0x77, pa;

    setup();
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BANDS, PA0, PG, AGX_UAT_CLASS_FW, 1, &va), AGX_EINVAL);
    CHECK_EQ(agx_mm_map(&mm, (enum agx_mm_band)-1, PA0, PG, AGX_UAT_CLASS_FW, 1, &va), AGX_EINVAL);
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, 0, AGX_UAT_CLASS_FW, 1, &va), AGX_EINVAL);
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, ~0ULL, AGX_UAT_CLASS_FW, 1, &va), AGX_EINVAL); /* rounding up would wrap */
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0 + 0x100, PG, AGX_UAT_CLASS_FW, 1, &va), AGX_EINVAL); /* pa not 16 KiB aligned */
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, 1ULL << 42, PG, AGX_UAT_CLASS_FW, 1, &va), AGX_EINVAL); /* pa outside the 42-bit field */
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, PG, AGX_UAT_CLASS_COUNT, 1, &va), AGX_EINVAL);
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, PG, AGX_UAT_CLASS_FW, 1, NULL), AGX_EINVAL);
    CHECK_EQ(va, 0x77);
    CHECK_EQ(mm.n, 0);
    CHECK(!mapped(AGX_MM_SEGMENT_BASE, &pa, NULL));
    CHECK_EQ(agx_mm_init(NULL, &f.os, &u), AGX_EINVAL);
    CHECK_EQ(agx_mm_init(&mm, NULL, &u), AGX_EINVAL);
    CHECK_EQ(agx_mm_init(&mm, &f.os, NULL), AGX_EINVAL);
    CHECK_EQ(agx_mm_unmap(NULL, AGX_MM_SEGMENT_BASE), AGX_EINVAL);
}

TEST(mm_map_failure_before_live_releases_the_va_and_clears_the_leaves) {
    uint64_t va, pa, leaf_va = AGX_MM_SEGMENT_BASE + 0x2000000 - PG; /* last page of a 32 MiB leaf table: the next page needs a new one */

    setup();
    /* fill the band up to the last page of a leaf table so a two-page map straddles the boundary */
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, 0x2000000 - PG, AGX_UAT_CLASS_FW, 1, &va), AGX_OK);
    spy_allocs();
    fail_from_alloc = 1; /* the leaf table of the second page */
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, 2 * PG, AGX_UAT_CLASS_FW, 2, &va), AGX_ENOMEM);
    CHECK_EQ(mm.n, 1); /* not recorded */
    CHECK(!mapped(leaf_va, &pa, NULL)); /* the first page was mapped and cleared again */
    fail_from_alloc = 0;
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, 2 * PG, AGX_UAT_CLASS_FW, 3, &va), AGX_OK);
    CHECK_EQ(va, leaf_va); /* the VA was released and is handed out again */
}

TEST(mm_map_failure_while_live_keeps_the_va_reserved) {
    uint64_t va, pa, leaf_va = AGX_MM_SEGMENT_BASE + 0x2000000 - PG;

    setup();
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, 0x2000000 - PG, AGX_UAT_CLASS_FW, 1, &va), AGX_OK);
    u.fw_live = true;
    spy_allocs();
    fail_from_alloc = 1;
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, 2 * PG, AGX_UAT_CLASS_FW, 2, &va), AGX_ENOMEM);
    CHECK(mapped(leaf_va, &pa, NULL)); /* the first page's leaf could not be cleared (D-11) */
    CHECK_EQ(mm.n, 2); /* so the range stays reserved ... */
    CHECK_EQ(mm.ext[1].va, leaf_va);
    CHECK_EQ(mm.ext[1].len, 2 * PG);
    CHECK_EQ(mm.ext[1].owner, AGX_MM_OWNER_LEAKED);
    fail_from_alloc = 0;
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0 + 4 * PG, PG, AGX_UAT_CLASS_FW, 3, &va), AGX_OK);
    CHECK_EQ(va, leaf_va + 2 * PG); /* ... and is never handed out again over the live leaf */
    CHECK_EQ(agx_mm_unmap(&mm, leaf_va), AGX_EUNRESOLVED);
}

TEST(mm_map_never_overwrites_a_live_leaf) {
    uint64_t va, pa, leaf;

    setup();
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, PG, AGX_UAT_CLASS_FW, 1, &va), AGX_OK);
    u.fw_live = true;
    /* a corrupted extent list that forgets the extent must not let the UAT leaf be replaced (agx_uat_map guard, review T3 L-1) */
    mm.n = 0;
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0 + 8 * PG, PG, AGX_UAT_CLASS_FW, 2, &pa), AGX_EUNRESOLVED);
    CHECK(mapped(va, &pa, &leaf));
    CHECK_EQ(pa, PA0); /* the old translation is intact */
    CHECK_EQ(mm.n, 0);
}

/* ---- FR2-R1 (final-review "what is next" item 4, T14 M-1): ranges that bring-up and agx_rtkit map themselves are recorded in agx_mm
 * before the first agx_mm_map, so a later agx_mm_map in the RTKIT or FW band can never pick their VA. agx_mm_register records an extent
 * for a range somebody else maps; it touches neither the UAT nor a device register. */

TEST(mm_register_records_a_range_it_does_not_map_and_agx_mm_map_goes_around_it) {
    uint64_t va, pa;
    size_t writes;

    setup();
    writes = f.nwrites;
    spy_allocs();
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_SEGMENT, AGX_MM_SEGMENT_BASE, PA0, 3 * PG, AGX_UAT_CLASS_FW, 9), AGX_OK);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_SEGMENT, AGX_MM_SEGMENT_BASE + 3 * PG, PA0 + 3 * PG, PG, AGX_UAT_CLASS_FW, 9), AGX_OK); /* adjacent */
    CHECK_EQ(mm.n, 2);
    CHECK_EQ(mm.ext[0].va, AGX_MM_SEGMENT_BASE);
    CHECK_EQ(mm.ext[0].pa, PA0);
    CHECK_EQ(mm.ext[0].len, 3 * PG);
    CHECK_EQ(mm.ext[0].cls, AGX_UAT_CLASS_FW);
    CHECK_EQ(mm.ext[0].owner, 9);
    CHECK_EQ(mm.ext[0].band, AGX_MM_BAND_SEGMENT); /* AU4-4: the bank-0 FW band is gone */
    CHECK_EQ(f.nwrites, writes); /* no device write */
    CHECK_EQ(nallocs, 0);        /* no UAT table allocated */
    CHECK(!mapped(AGX_MM_SEGMENT_BASE, &pa, NULL)); /* and nothing mapped: the caller owns the mapping */
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0 + 8 * PG, PG, AGX_UAT_CLASS_FW, 1, &va), AGX_OK);
    CHECK_EQ(va, AGX_MM_SEGMENT_BASE + 4 * PG); /* after the registered ranges, never over them */
}

TEST(mm_register_keeps_the_list_sorted_and_a_later_map_fills_the_hole_between_ranges) {
    uint64_t va;

    setup();
    with_shl2(); /* AU4-4: FW9 maps through the shared L2 (was the bank-0 RTKIT and FW bands) */
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW9, AGX_MM_FW9_MAP_BASE + 4 * PG, PA0, PG, AGX_UAT_CLASS_SHARED_RW, 2), AGX_OK);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW9, AGX_MM_FW9_MAP_BASE, PA0 + PG, PG, AGX_UAT_CLASS_SHARED_RW, 2), AGX_OK); /* lower VA, later */
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE, PA0 + 2 * PG, PG, AGX_UAT_CLASS_SHARED_RW, 1), AGX_OK);
    CHECK_EQ(mm.n, 3);
    for (unsigned i = 1; i < mm.n; i++)
        CHECK(mm.ext[i - 1].va + mm.ext[i - 1].len <= mm.ext[i].va);
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_FW9, PA0 + 8 * PG, 3 * PG, AGX_UAT_CLASS_SHARED_RW, 3, &va), AGX_OK);
    CHECK_EQ(va, AGX_MM_FW9_MAP_BASE + PG); /* the 3-page hole between the two registered ranges */
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_FW9, PA0 + 12 * PG, PG, AGX_UAT_CLASS_SHARED_RW, 4, &va), AGX_OK);
    CHECK_EQ(va, AGX_MM_FW9_MAP_BASE + 5 * PG);
}

TEST(mm_register_refuses_overlap_a_foreign_band_misalignment_and_bad_arguments_and_records_nothing) {
    setup();
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE + 2 * PG, PA0, 2 * PG, AGX_UAT_CLASS_FWBUF_RO, 1), AGX_OK);
    CHECK_EQ(mm.n, 1);
    /* overlap: same start, inside, one page of the head, one page of the tail */
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE + 2 * PG, PA0, PG, AGX_UAT_CLASS_FWBUF_RO, 2), AGX_EINVAL);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE + 3 * PG, PA0, PG, AGX_UAT_CLASS_FWBUF_RO, 2), AGX_EINVAL);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE + PG, PA0, 2 * PG, AGX_UAT_CLASS_FWBUF_RO, 2), AGX_EINVAL);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE + 3 * PG, PA0, 2 * PG, AGX_UAT_CLASS_FWBUF_RO, 2), AGX_EINVAL);
    /* not wholly inside the named band: the other band, straddling the end, below the base */
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW9, AGX_MM_FW8_BASE + 8 * PG, PA0, PG, AGX_UAT_CLASS_FWBUF_RO, 2), AGX_EINVAL);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW9_BASE - PG, PA0, 2 * PG, AGX_UAT_CLASS_FWBUF_RO, 2), AGX_EINVAL);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE - PG, PA0, PG, AGX_UAT_CLASS_FWBUF_RO, 2), AGX_EINVAL);
    /* alignment, length, pa field, class, band, NULL */
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE + 8 * PG + 0x1000, PA0, PG, AGX_UAT_CLASS_FWBUF_RO, 2), AGX_EINVAL);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE + 8 * PG, PA0 + 0x1000, PG, AGX_UAT_CLASS_FWBUF_RO, 2), AGX_EINVAL);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE + 8 * PG, PA0, PG + 0x1000, AGX_UAT_CLASS_FWBUF_RO, 2), AGX_EINVAL);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE + 8 * PG, PA0, 0, AGX_UAT_CLASS_FWBUF_RO, 2), AGX_EINVAL);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE + 8 * PG, 1ULL << 42, PG, AGX_UAT_CLASS_FWBUF_RO, 2), AGX_EINVAL);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE + 8 * PG, PA0, PG, AGX_UAT_CLASS_COUNT, 2), AGX_EINVAL);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BANDS, AGX_MM_FW8_BASE + 8 * PG, PA0, PG, AGX_UAT_CLASS_FWBUF_RO, 2), AGX_EINVAL);
    CHECK_EQ(agx_mm_register(NULL, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE + 8 * PG, PA0, PG, AGX_UAT_CLASS_FWBUF_RO, 2), AGX_EINVAL);
    CHECK_EQ(mm.n, 1);
}

TEST(mm_register_into_a_full_table_is_enomem) {
    setup();
    for (unsigned i = 0; i < AGX_MM_MAX_EXT; i++)
        CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_SEGMENT, AGX_MM_SEGMENT_BASE + (uint64_t)i * PG, PA0, PG, AGX_UAT_CLASS_FW, i), AGX_OK);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_SEGMENT, AGX_MM_SEGMENT_BASE + (uint64_t)AGX_MM_MAX_EXT * PG, PA0, PG, AGX_UAT_CLASS_FW, 1), AGX_ENOMEM);
    CHECK_EQ(mm.n, AGX_MM_MAX_EXT);
}

TEST(mm_forget_drops_an_extent_without_touching_the_uat_and_leak_marks_it_permanent) {
    uint64_t va, pa;
    size_t writes;

    setup();
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, 2 * PG, AGX_UAT_CLASS_FW, 1, &va), AGX_OK);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_SEGMENT, va + 2 * PG, PA0 + 2 * PG, PG, AGX_UAT_CLASS_FW, 2), AGX_OK);
    writes = f.nwrites;
    spy_allocs();
    CHECK_EQ(agx_mm_leak(&mm, va + 2 * PG), AGX_OK);
    CHECK_EQ(mm.ext[1].owner, AGX_MM_OWNER_LEAKED);
    CHECK_EQ(agx_mm_leak(&mm, va + PG), AGX_EINVAL); /* not the start of an extent */
    CHECK_EQ(agx_mm_forget(&mm, va), AGX_OK);
    CHECK_EQ(mm.n, 1);
    CHECK(mapped(va, &pa, NULL)); /* forget is bookkeeping only: the leaf is still there */
    CHECK_EQ(f.nwrites, writes);
    CHECK_EQ(nallocs, 0);
    CHECK_EQ(agx_mm_forget(&mm, va), AGX_EINVAL); /* already gone */
    CHECK_EQ(agx_mm_forget(&mm, va + 2 * PG + PG), AGX_EINVAL);
    CHECK_EQ(agx_mm_forget(NULL, va), AGX_EINVAL);
    CHECK_EQ(agx_mm_leak(NULL, va), AGX_EINVAL);
    /* the forgotten range is free again for agx_mm_map (the two pages at the base); the leaked extent stays taken */
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0 + 8 * PG, 3 * PG, AGX_UAT_CLASS_FW, 3, &pa), AGX_OK);
    CHECK_EQ(pa, AGX_MM_SEGMENT_BASE + 3 * PG); /* three pages do not fit the two-page hole, and the leaked page is skipped */
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0 + 12 * PG, 2 * PG, AGX_UAT_CLASS_FW, 4, &pa), AGX_OK);
    CHECK_EQ(pa, AGX_MM_SEGMENT_BASE); /* the hole of the forgotten extent */
}

/* ---- Plan AU4-4 (U-13b, U-13c): the firmware-visible bands are the kext gart records 8..11 in TTBR1 slot 2 ---- */

TEST(bands_are_kext_gart_records_8_to_11) {
    /* kext __const <kext address> + 0x20 * (r - 8) [PROVEN]: 8 {0xfffffc2000000000, 0xc0000000}, 9 {0xfffffc20c0000000, 0xc0000000},
     * 10 {0xfffffc2180000000, 0x1400000}, 11 {0xfffffc2181400000, 0x4000000} */
    static const struct { enum agx_mm_band b; uint64_t base, size; } rec[] = {
        {AGX_MM_BAND_FW8, 0xfffffc2000000000ULL, 0xc0000000ULL},
        {AGX_MM_BAND_FW9, 0xfffffc20c0000000ULL, 0xc0000000ULL},
        {AGX_MM_BAND_REGWIN, 0xfffffc2180000000ULL, 0x1400000ULL},
        {AGX_MM_BAND_HOSTPTR, 0xfffffc2181400000ULL, 0x4000000ULL},
    };

    for (unsigned i = 0; i < sizeof rec / sizeof rec[0]; i++) {
        CHECK_EQ(agx_mm_band_base(rec[i].b), rec[i].base);
        CHECK_EQ(agx_mm_band_end(rec[i].b), rec[i].base + rec[i].size);
        CHECK(agx_fwcpu_va_ok(rec[i].base, rec[i].size)); /* every one lies in the firmware CPU's slot 2 */
        if (i)
            CHECK_EQ(agx_mm_band_base(rec[i].b), agx_mm_band_end(rec[i - 1].b)); /* the records are back to back */
    }
    CHECK_EQ(AGX_MM_FW8_BASE, 0xfffffc2000000000ULL);
    CHECK_EQ(AGX_MM_FW9_BASE, 0xfffffc20c0000000ULL);
    CHECK_EQ(AGX_MM_REGWIN_BASE, 0xfffffc2180000000ULL);
    CHECK_EQ(AGX_MM_HOSTPTR_BASE, 0xfffffc2181400000ULL); /* = 0x2850 +0x28, the firmware's host-pointer window (design round-4 A.4) */
    /* the RTKit buffers take the upper part of range 9, the fw init buffers the lower (driver policy) */
    CHECK_EQ(AGX_RTKIT_BUF_VA_BASE, AGX_MM_FW9_RTKIT_BASE);
    CHECK_EQ(AGX_RTKIT_BUF_VA_END, agx_mm_band_end(AGX_MM_BAND_FW9));
    CHECK(AGX_MM_FW9_RTKIT_BASE > AGX_MM_FW9_BASE && AGX_MM_FW9_RTKIT_BASE < agx_mm_band_end(AGX_MM_BAND_FW9));
    CHECK_EQ(AGX_MM_FW9_RTKIT_BASE & (PG - 1), 0);
    /* the reserved ranges: the firmware's private window and the host-pointer window; the allocatable bands touch neither */
    CHECK(agx_mm_overlaps_reserved(AGX_MM_HOSTPTR_BASE, PG));
    CHECK(agx_mm_overlaps_reserved(AGX_MM_FWPRIV_BASE, PG));
    CHECK(!agx_mm_overlaps_reserved(AGX_MM_FW8_BASE, agx_mm_band_end(AGX_MM_BAND_REGWIN) - AGX_MM_FW8_BASE));
    CHECK(!agx_mm_overlaps_reserved(AGX_MM_SEGMENT_BASE, AGX_MM_SEGMENT_SIZE));
    CHECK_EQ(agx_mm_band_base(AGX_MM_BANDS), 0);
    CHECK_EQ(agx_mm_band_end(AGX_MM_BANDS), 0);
}

TEST(register_in_fw8_and_fw9_only_inside_band) {
    uint64_t pa, e8 = agx_mm_band_end(AGX_MM_BAND_FW8), e9 = agx_mm_band_end(AGX_MM_BAND_FW9);

    setup();
    with_shl2();
    spy_allocs();
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE, PA0, PG, AGX_UAT_CLASS_FWBUF_RO, 1), AGX_OK);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW9, AGX_MM_FW9_BASE, PA0, PG, AGX_UAT_CLASS_SHARED_RW, 1), AGX_OK);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW9, e9 - PG, PA0, PG, AGX_UAT_CLASS_SHARED_RW, 1), AGX_OK); /* the last page of range 9 */
    /* the other band, straddling an end, below a base, a bank-0 VA */
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW9_BASE + PG, PA0, PG, AGX_UAT_CLASS_FWBUF_RO, 2), AGX_EINVAL);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW9, AGX_MM_FW8_BASE + PG, PA0, PG, AGX_UAT_CLASS_SHARED_RW, 2), AGX_EINVAL);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, e8 - PG, PA0, 2 * PG, AGX_UAT_CLASS_FWBUF_RO, 2), AGX_EINVAL);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW9, e9 - PG, PA0, 2 * PG, AGX_UAT_CLASS_SHARED_RW, 2), AGX_EINVAL);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE - PG, PA0, PG, AGX_UAT_CLASS_FWBUF_RO, 2), AGX_EINVAL);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, 0xf00000000ULL, PA0, PG, AGX_UAT_CLASS_FWBUF_RO, 2), AGX_EINVAL);
    CHECK_EQ(mm.n, 3);
    /* register maps nothing and allocates nothing: not a leaf, not a shared-L2 entry */
    CHECK_EQ(nallocs, 0);
    CHECK(!mapped(AGX_MM_FW8_BASE, &pa, NULL));
    CHECK(shl2_all_zero());
}

TEST(regwin_and_hostptr_never_allocated) {
    uint64_t va = 0x99;

    setup();
    with_shl2();
    spy_allocs();
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_REGWIN, PA0, PG, AGX_UAT_CLASS_FW_MMIO, 1, &va), AGX_EINVAL);
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_HOSTPTR, PA0, PG, AGX_UAT_CLASS_SHARED_RW, 1, &va), AGX_EINVAL);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_HOSTPTR, AGX_MM_HOSTPTR_BASE, PA0, PG, AGX_UAT_CLASS_SHARED_RW, 1), AGX_EINVAL);
    CHECK_EQ(va, 0x99);
    CHECK_EQ(mm.n, 0);
    /* region 17's window is recorded by whoever maps it (registered only), never handed out by agx_mm_map */
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_REGWIN, AGX_MM_REGWIN_BASE, 0x2300000000ULL, 0x24000, AGX_UAT_CLASS_FW_MMIO, 1), AGX_OK);
    CHECK_EQ(mm.n, 1);
    CHECK_EQ(nallocs, 0);
    CHECK(shl2_all_zero());
}

TEST(segment_band_unchanged) {
    uint64_t va, pa, leaf;

    CHECK_EQ(AGX_MM_SEGMENT_BASE, 0x1000000000ULL);
    CHECK_EQ(AGX_MM_SEGMENT_SIZE, 0x40000000ULL);
    CHECK_EQ(agx_mm_band_base(AGX_MM_BAND_SEGMENT), 0x1000000000ULL);
    CHECK_EQ(agx_mm_band_end(AGX_MM_BAND_SEGMENT), 0x1040000000ULL);
    setup();
    with_shl2();
    /* still bank 0 below 2^42, still the driver's own ctx-0 tables, never the shared L2 */
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_SEGMENT, PA0, PG, AGX_UAT_CLASS_SHARED_RW, 1, &va), AGX_OK);
    CHECK_EQ(va, AGX_MM_SEGMENT_BASE);
    CHECK(mapped(va, &pa, &leaf));
    CHECK_EQ(leaf, 0x00c0000000000c43ULL | PA0); /* D:1187, bank 0 */
    CHECK(shl2_all_zero());
}

/* ---- FR3-LOWS L-A (final-review-3): StartDevice must not wipe the extents of a firmware that is live ---- */

/* agx_mm_init clears the whole table, which is right on a first start. After an earlier run went fw_live, StopDevice kept the buffers
 * (D-11) and a second StartDevice on the same adapter must keep the FW and RTKit extents: with them cleared, the next agx_mm_map would
 * hand out a VA that lies over a live firmware mapping. */
TEST(mm_start_keeps_the_extents_of_a_live_firmware_and_a_later_register_still_sees_them) {
    struct agx_mm_ext before[3];
    size_t writes;

    setup();
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE, PA0, 2 * PG, AGX_UAT_CLASS_FW, AGX_MM_OWNER_BRINGUP), AGX_OK);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW9, AGX_MM_FW9_BASE, PA0 + 4 * PG, PG, AGX_UAT_CLASS_FW, AGX_MM_OWNER_BRINGUP), AGX_OK);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW9, AGX_MM_FW9_RTKIT_BASE, PA0 + 8 * PG, 4 * PG, AGX_UAT_CLASS_FW, AGX_MM_OWNER_RTKIT), AGX_OK);
    CHECK_EQ(mm.n, 3);
    memcpy(before, mm.ext, sizeof before);
    u.fw_live = true; /* the earlier run went live; StopDevice kept every buffer */
    writes = f.nwrites;
    spy_allocs();
    CHECK_EQ(agx_mm_start(&mm, &f.os, &u), AGX_OK);
    CHECK_EQ(mm.n, 3);
    CHECK_MEM(mm.ext, before, sizeof before); /* the three extents are as they were */
    CHECK(mm.os == &f.os && mm.uat == &u);
    CHECK_EQ(f.nwrites, writes);
    CHECK_EQ(nallocs, 0);
    /* the kept extents still refuse an overlapping record */
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE + PG, PA0 + 16 * PG, PG, AGX_UAT_CLASS_FW, 9), AGX_EINVAL);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW9, AGX_MM_FW9_RTKIT_BASE + 2 * PG, PA0 + 16 * PG, PG, AGX_UAT_CLASS_FW, 9), AGX_EINVAL);
    CHECK_EQ(mm.n, 3);
}

TEST(mm_start_clears_like_init_while_the_firmware_is_not_live) {
    setup();
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE, PA0, PG, AGX_UAT_CLASS_FW, AGX_MM_OWNER_BRINGUP), AGX_OK);
    CHECK_EQ(mm.n, 1);
    CHECK(!u.fw_live);
    CHECK_EQ(agx_mm_start(&mm, &f.os, &u), AGX_OK); /* an earlier run that never went live: bring-up forgot or never recorded, a clear is right */
    CHECK_EQ(mm.n, 0);
    CHECK(mm.os == &f.os && mm.uat == &u);
    /* a zeroed struct on a first start */
    memset(&mm, 0xa5, sizeof mm);
    CHECK_EQ(agx_mm_start(&mm, &f.os, &u), AGX_OK);
    CHECK_EQ(mm.n, 0);
    CHECK(mm.os == &f.os && mm.uat == &u);
}

/* fw_live with a table that was never bound to this uat: there is nothing to keep and a clean table would be a lie about live mappings.
 * Fail closed, change nothing. */
TEST(mm_start_refuses_a_live_firmware_whose_table_is_not_bound_to_this_uat) {
    struct agx_uat other;
    struct agx_mm zero;

    setup();
    CHECK_EQ(agx_uat_init(&other, &f.os), AGX_OK);
    u.fw_live = true;
    memset(&zero, 0, sizeof zero);
    CHECK_EQ(agx_mm_start(&zero, &f.os, &u), AGX_EPOLICY); /* never initialised */
    CHECK(zero.os == NULL && zero.uat == NULL && zero.n == 0);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE, PA0, PG, AGX_UAT_CLASS_FW, 1), AGX_OK);
    mm.uat = &other; /* bound to a different uat */
    CHECK_EQ(agx_mm_start(&mm, &f.os, &u), AGX_EPOLICY);
    CHECK_EQ(mm.n, 1);
    CHECK(mm.uat == &other);
}

TEST(mm_start_refuses_null_arguments_and_changes_nothing) {
    setup();
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE, PA0, PG, AGX_UAT_CLASS_FW, 1), AGX_OK);
    CHECK_EQ(agx_mm_start(NULL, &f.os, &u), AGX_EINVAL);
    CHECK_EQ(agx_mm_start(&mm, NULL, &u), AGX_EINVAL);
    CHECK_EQ(agx_mm_start(&mm, &f.os, NULL), AGX_EINVAL);
    CHECK_EQ(mm.n, 1);
}

/* A8-MM (final-review-4 L-2): agx_fwinit_alloc (T2, CFG, RECORD, BLOCK from the FW8 base; T1, E4 from the FW9 base) and agx_rtkit (buffers from
 * AGX_MM_FW9_RTKIT_BASE) pick their VAs without asking agx_mm. An agx_mm_map in FW8 or FW9 that ran before their registration used to take
 * exactly those VAs, so the maintainer's agx_mm_register failed and its ladder stopped (rtkit: every later buffer request failed). The VAs the
 * owners take first must stay registrable after any agx_mm_map. */
TEST(mm_map_in_fw8_and_fw9_never_takes_the_first_va_of_the_fwinit_or_rtkit_bump_allocators) {
    uint64_t v8, v9;

    setup();
    with_shl2();
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_FW8, PA0, PG, AGX_UAT_CLASS_FWBUF_RO, 1, &v8), AGX_OK);
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_FW9, PA0 + PG, PG, AGX_UAT_CLASS_SHARED_RW, 1, &v9), AGX_OK);
    /* the first VA each owner takes (agx_fwinit_alloc range 8 and range 9 with params.va8_base / va9_base = 0, agx_rtkit buf_va_next = 0) */
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE, PA0 + 2 * PG, PG, AGX_UAT_CLASS_FWBUF_RW, AGX_MM_OWNER_BRINGUP), AGX_OK);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW9, AGX_MM_FW9_BASE, PA0 + 3 * PG, PG, AGX_UAT_CLASS_SHARED_RW, AGX_MM_OWNER_BRINGUP), AGX_OK);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW9, AGX_MM_FW9_RTKIT_BASE, PA0 + 4 * PG, PG, AGX_UAT_CLASS_SHARED_RW, AGX_MM_OWNER_RTKIT), AGX_OK);
    /* the parts the bump allocators own are exactly what agx_mm_map leaves alone: the map windows lie above fwinit's and below rtkit's part */
    CHECK_EQ(v8, AGX_MM_FW8_MAP_BASE);
    CHECK_EQ(v9, AGX_MM_FW9_MAP_BASE);
    CHECK(AGX_MM_FW8_MAP_BASE > AGX_MM_FW8_BASE && AGX_MM_FW9_MAP_BASE > AGX_MM_FW9_BASE && AGX_MM_FW9_MAP_BASE + PG <= AGX_MM_FW9_RTKIT_BASE);
    /* a window cannot spill into the RTKit part of FW9 however many ranges are wanted: fill it with registered ranges and the next map is ENOMEM */
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW9, AGX_MM_FW9_MAP_BASE + PG, PA0, AGX_MM_FW9_RTKIT_BASE - AGX_MM_FW9_MAP_BASE - PG,
                             AGX_UAT_CLASS_SHARED_RW, 3), AGX_OK);
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_FW9, PA0 + 5 * PG, PG, AGX_UAT_CLASS_SHARED_RW, 4, &v9), AGX_ENOMEM);
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW9, AGX_MM_FW9_RTKIT_BASE + PG, PA0 + 6 * PG, PG, AGX_UAT_CLASS_SHARED_RW, AGX_MM_OWNER_RTKIT), AGX_OK);
}

/* A8-MM: a recorded extent that starts below the map window but reaches into it (the whole FW8 band registered) is gone around, not overlapped */
TEST(mm_map_window_goes_around_an_extent_that_starts_below_it) {
    uint64_t va;

    setup();
    with_shl2();
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW8, AGX_MM_FW8_BASE, PA0, AGX_MM_FWBUMP_SIZE + 2 * PG, AGX_UAT_CLASS_FWBUF_RO, 1), AGX_OK);
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_FW8, PA0, PG, AGX_UAT_CLASS_FWBUF_RO, 2, &va), AGX_OK);
    CHECK_EQ(va, AGX_MM_FW8_MAP_BASE + 2 * PG);
}

/* A8-MM: the fwinit bump allocator refuses a base that would reach into agx_mm_map's window (see test_fwinit.c for the bad-base table) */
TEST(mm_fw_map_windows_start_where_the_fwinit_part_ends) {
    CHECK_EQ(AGX_MM_FW8_MAP_BASE, AGX_MM_FW8_BASE + AGX_MM_FWBUMP_SIZE);
    CHECK_EQ(AGX_MM_FW9_MAP_BASE, AGX_MM_FW9_BASE + AGX_MM_FWBUMP_SIZE);
}

/* A8-MM fix1 (M-1): an FW9 extent registered below the map window that runs past the window end leaves no room: ENOMEM, never rtkit's part */
TEST(mm_map_window_full_when_a_low_extent_runs_past_the_window_end) {
    uint64_t va = 0, pa, leaf;
    unsigned n;

    setup();
    with_shl2();
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW9, AGX_MM_FW9_MAP_BASE - PG, PA0, AGX_MM_FW9_RTKIT_BASE - AGX_MM_FW9_MAP_BASE + 2 * PG,
                             AGX_UAT_CLASS_SHARED_RW, 1), AGX_OK);
    n = mm.n;
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_FW9, PA0 + 8 * PG, PG, AGX_UAT_CLASS_SHARED_RW, 2, &va), AGX_ENOMEM);
    CHECK_EQ(mm.n, n);
    CHECK(!fake_uat_walk(&u, 0, AGX_MM_FW9_RTKIT_BASE + PG, &pa, &leaf));
}

/* agx-p1: a reservation is one extent, maps nothing, is skipped by the next map and by the next reservation, and is forgotten like any extent */
TEST(mm_reserve_records_one_extent_without_mapping_and_later_maps_go_around_it) {
    uint64_t r1, r2, va;

    setup();
    with_shl2();
    CHECK_EQ(agx_mm_reserve(&mm, AGX_MM_BAND_FW9, 0x10001, 7, &r1), AGX_OK);
    CHECK_EQ(r1, AGX_MM_FW9_MAP_BASE);
    CHECK_EQ(mm.n, 1u);
    CHECK_EQ(mm.ext[0].len, 0x14000u); /* rounded to 16 KiB */
    CHECK(!mapped(r1, NULL, NULL));
    CHECK_EQ(agx_mm_reserve(&mm, AGX_MM_BAND_FW9, 0x4000, 7, &r2), AGX_OK);
    CHECK_EQ(r2, r1 + 0x14000);
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_FW9, 0x800000000ull, 0x4000, AGX_UAT_CLASS_FWBUF_RW, 7, &va), AGX_OK);
    CHECK_EQ(va, r2 + 0x4000);
    CHECK_EQ(agx_mm_forget(&mm, r1), AGX_OK);
    CHECK_EQ(mm.n, 2u);
    CHECK_EQ(agx_mm_reserve(&mm, AGX_MM_BAND_REGWIN, 0x4000, 7, &va), AGX_EINVAL);
    CHECK_EQ(agx_mm_reserve(&mm, AGX_MM_BAND_FW9, 0, 7, &va), AGX_EINVAL);
    while (mm.n < AGX_MM_MAX_EXT)
        CHECK_EQ(agx_mm_reserve(&mm, AGX_MM_BAND_FW9, 0x4000, 7, &va), AGX_OK);
    CHECK_EQ(agx_mm_reserve(&mm, AGX_MM_BAND_FW9, 0x4000, 7, &va), AGX_ENOMEM);
}
