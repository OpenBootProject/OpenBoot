// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The guest's stage-2 tables and the execute-never vector page are pure functions of plain memory. */
#include "dbg_test.h"
#include "el2_stage2.h"
#include "fake_adt.h"
#include <string.h>

#define DRAM       EL2_S2_DRAM_BASE
#define DESC_MASK  0x3ULL
#define TABLE_ADDR 0x0000fffffffff000ULL
#define XN         (1ULL << 54)
#define NORMAL_WB  (0xfULL << 2)
#define DEVICE_NGNRE (0x1ULL << 2)
#define MEMATTR    (0xfULL << 2)

static struct el2_s2 s;
static u32 flushes;
static u64 *watch; /* the entry the next flush finds */
static u64 watch_seen;

static void flush(void)
{
    if (!flushes++ && watch)
        watch_seen = *watch;
}

static void init(void)
{
    flushes = 0;
    watch = NULL;
    el2_s2_init(&s, flush);
}

static u64 *table(u64 desc)
{
    return (u64 *)(uintptr_t)(desc & TABLE_ADDR);
}

TEST(map_is_identity_device_below_dram_write_back_in_it) {
    u64 *device, *dram, *last;

    init();
    CHECK_EQ(el2_s2_init(&s, flush), (u64)(uintptr_t)s.l1);
    /* L1 is only tables; each L2 entry is a 2 MiB identity block. */
    CHECK_EQ(s.l1[0] & DESC_MASK, 3);
    if ((s.l1[0] & DESC_MASK) != 3)
        return;
    device = table(s.l1[3]);
    CHECK_EQ(device[0] & DESC_MASK, 1);
    CHECK_EQ(device[0] & TABLE_ADDR, 3ULL << 30);
    CHECK_EQ(device[0] & MEMATTR, DEVICE_NGNRE);
    CHECK(device[0] & XN);
    dram = table(s.l1[DRAM >> 30]);
    CHECK_EQ(dram[0] & TABLE_ADDR, DRAM);
    CHECK_EQ(dram[1] & TABLE_ADDR, DRAM + (1 << 21));
    CHECK_EQ(dram[0] & MEMATTR, NORMAL_WB);
    CHECK_EQ(dram[0] & XN, 0);
    last = table(s.l1[(EL2_S2_DRAM_END - 1) >> 30]);
    CHECK_EQ(last[0] & DESC_MASK, 1);
    /* nothing above DRAM or at the top of the 2 TiB */
    CHECK_EQ(s.l1[EL2_S2_DRAM_END >> 30], 0);
    CHECK_EQ(s.l1[EL2_S2_L1_ENTRIES - 1], 0);
    CHECK_EQ(s.pool_used, 0);
    CHECK_EQ(flushes, 0);
}

/* The GOP shadow of the M5 launch: [0x1005E200000, 0x10060000000), 15 blocks of 2 MiB. */
#define SHADOW         (DRAM + 0x5e200000)
#define SHADOW_SIZE    0x1e00000ULL
#define FWB_DEVICE     (0x0ULL << 2) /* Device-nGnRnE */
#define FWB_FORCE_WB   (0x6ULL << 2)
#define FWB_STAGE1     (0x7ULL << 2)

static u64 *block_of(u64 ipa)
{
    return &table(s.l1[ipa >> 30])[(ipa >> 21) & 511];
}

TEST(force_wb_recodes_every_block_and_forces_the_range) {
    u64 dram_before, dev_before;

    init();
    dram_before = *block_of(DRAM);
    dev_before = *block_of(3ULL << 30);
    CHECK(el2_s2_force_wb(&s, SHADOW, SHADOW_SIZE));
    for (u64 ipa = SHADOW; ipa < SHADOW + SHADOW_SIZE; ipa += 1 << 21) {
        CHECK_EQ(*block_of(ipa) & MEMATTR, FWB_FORCE_WB);
        CHECK_EQ(*block_of(ipa) & ~MEMATTR, (dram_before & ~MEMATTR & ~TABLE_ADDR) | ipa);
    }
    CHECK_EQ(*block_of(DRAM) & ~MEMATTR, dram_before & ~MEMATTR);
    CHECK_EQ(*block_of(DRAM) & MEMATTR, FWB_STAGE1);
    CHECK_EQ(*block_of(SHADOW - (1 << 21)) & MEMATTR, FWB_STAGE1);
    CHECK_EQ(*block_of(SHADOW + SHADOW_SIZE) & MEMATTR, FWB_STAGE1);
    CHECK_EQ(*block_of(EL2_S2_DRAM_END - (1 << 21)) & MEMATTR, FWB_STAGE1);
    CHECK_EQ(*block_of(0) & MEMATTR, FWB_DEVICE);
    CHECK_EQ(*block_of(3ULL << 30) & ~MEMATTR, dev_before & ~MEMATTR);
    CHECK_EQ(*block_of(DRAM - (1 << 21)) & MEMATTR, FWB_DEVICE);
    /* blocks only: no table, and the caller flushes */
    CHECK_EQ(s.pool_used, 0);
    CHECK_EQ(flushes, 0);
}

TEST(force_wb_refused_unaligned_empty_outside_dram_or_after_a_split) {
    init();
    CHECK(!el2_s2_force_wb(&s, SHADOW + 0x1000, SHADOW_SIZE));
    CHECK(!el2_s2_force_wb(&s, SHADOW, SHADOW_SIZE - 0x1000));
    CHECK(!el2_s2_force_wb(&s, SHADOW, 0));
    CHECK(!el2_s2_force_wb(&s, DRAM - (1 << 21), 2 << 21));
    CHECK(!el2_s2_force_wb(&s, EL2_S2_DRAM_END - (1 << 21), 2 << 21));
    /* only tables just built: a split page would keep the encoding of the old meaning */
    CHECK(el2_s2_set_xn(&s, DRAM + 0x1000, true));
    CHECK(!el2_s2_force_wb(&s, SHADOW, SHADOW_SIZE));
    CHECK_EQ(*block_of(SHADOW) & MEMATTR, NORMAL_WB);
    CHECK_EQ(*block_of(DRAM + (1 << 21)) & MEMATTR, NORMAL_WB);
    CHECK_EQ(*block_of(0) & MEMATTR, DEVICE_NGNRE);
}

#define NC_RANGE      (DRAM + 0x5e200000 + 0x1e00000) /* the 4 MiB DCP pool, after the shadow */
#define NC_SIZE       (2ULL << 21)
#define FWB_NC        (0x5ULL << 2) /* Normal non-cacheable under FWB, and without it */

TEST(force_nc_sets_normal_nc_on_whole_blocks) {
    u64 dram_before, edge_before;

    init();
    CHECK(el2_s2_force_wb(&s, SHADOW, SHADOW_SIZE));
    dram_before = *block_of(DRAM);
    edge_before = *block_of(SHADOW);
    CHECK(el2_s2_force_nc(&s, SHADOW + (1 << 21), NC_SIZE));
    for (u64 ipa = SHADOW + (1 << 21); ipa < SHADOW + (1 << 21) + NC_SIZE; ipa += 1 << 21) {
        CHECK_EQ(*block_of(ipa) & MEMATTR, FWB_NC);
        CHECK_EQ(*block_of(ipa) & ~MEMATTR & ~TABLE_ADDR, (edge_before & ~MEMATTR & ~TABLE_ADDR));
        CHECK_EQ(*block_of(ipa) & TABLE_ADDR, ipa);
    }
    CHECK_EQ(*block_of(SHADOW) & MEMATTR, FWB_FORCE_WB);
    CHECK_EQ(*block_of(SHADOW + (3 << 21)) & MEMATTR, FWB_FORCE_WB);
    CHECK_EQ(*block_of(DRAM), dram_before);
    CHECK_EQ(s.pool_used, 0);
    CHECK_EQ(flushes, 0);
}

TEST(force_nc_refuses_unaligned) {
    u64 before;

    init();
    before = *block_of(NC_RANGE);
    CHECK(!el2_s2_force_nc(&s, NC_RANGE + 0x1000, NC_SIZE));
    CHECK(!el2_s2_force_nc(&s, NC_RANGE, NC_SIZE - 0x1000));
    CHECK(!el2_s2_force_nc(&s, NC_RANGE, 0));
    CHECK(!el2_s2_force_nc(&s, DRAM - (1 << 21), NC_SIZE));
    CHECK(!el2_s2_force_nc(&s, EL2_S2_DRAM_END - (1 << 21), NC_SIZE));
    CHECK(!el2_s2_force_nc(&s, NC_RANGE, ~0ULL & ~((1ULL << 21) - 1)));
    /* an unmapped block in the range, and a split one */
    CHECK(el2_s2_unmap(&s, NC_RANGE + (1 << 21), 1 << 21));
    CHECK(!el2_s2_force_nc(&s, NC_RANGE, NC_SIZE));
    CHECK(el2_s2_set_xn(&s, DRAM + 0x1000, true));
    CHECK(!el2_s2_force_nc(&s, DRAM, 1 << 21));
    CHECK_EQ(*block_of(NC_RANGE), before);
    CHECK_EQ(*block_of(NC_RANGE + (1 << 21)), 0);
}

TEST(unmap_clears_block_descriptors) {
    u64 before_lo, before_hi;

    init();
    before_lo = *block_of(NC_RANGE - (1 << 21));
    before_hi = *block_of(NC_RANGE + NC_SIZE);
    CHECK(el2_s2_unmap(&s, NC_RANGE, NC_SIZE));
    CHECK_EQ(*block_of(NC_RANGE), 0);
    CHECK_EQ(*block_of(NC_RANGE + (1 << 21)), 0);
    CHECK_EQ(*block_of(NC_RANGE - (1 << 21)), before_lo);
    CHECK_EQ(*block_of(NC_RANGE + NC_SIZE), before_hi);
    /* a block, not a table: the pool is untouched, and the caller flushes */
    CHECK_EQ(s.pool_used, 0);
    CHECK_EQ(flushes, 0);
}

TEST(unmap_refuses_unaligned_and_unmapped) {
    init();
    CHECK(!el2_s2_unmap(&s, NC_RANGE + 0x1000, NC_SIZE));
    CHECK(!el2_s2_unmap(&s, NC_RANGE, NC_SIZE - 0x1000));
    CHECK(!el2_s2_unmap(&s, NC_RANGE, 0));
    CHECK(!el2_s2_unmap(&s, DRAM - (1 << 21), NC_SIZE));
    CHECK(!el2_s2_unmap(&s, EL2_S2_DRAM_END - (1 << 21), NC_SIZE));
    CHECK_EQ(*block_of(NC_RANGE) & DESC_MASK, 1);
    /* the second block already unmapped: the first must not be touched either */
    CHECK(el2_s2_unmap(&s, NC_RANGE + (1 << 21), 1 << 21));
    CHECK(!el2_s2_unmap(&s, NC_RANGE, NC_SIZE));
    CHECK_EQ(*block_of(NC_RANGE) & DESC_MASK, 1);
    CHECK(!el2_s2_unmap(&s, NC_RANGE + (1 << 21), 1 << 21));
    /* a split block is not a block */
    CHECK(el2_s2_set_xn(&s, DRAM + 0x1000, true));
    CHECK(!el2_s2_unmap(&s, DRAM, 1 << 21));
    CHECK_EQ(*block_of(DRAM) & DESC_MASK, 3);
}

/* A zero entry is not a block: set_xn must not split it into valid pages, or unmap's range is mapped again. */
TEST(set_xn_in_an_unmapped_block_is_refused_and_leaves_it_zero) {
    u64 ipa = NC_RANGE + (1 << 21) + 0x3000;

    init();
    CHECK(el2_s2_unmap(&s, NC_RANGE, NC_SIZE));
    CHECK(!el2_s2_set_xn(&s, ipa, true));
    CHECK_EQ(*block_of(ipa), 0);
    CHECK_EQ(s.pool_used, 0);
    CHECK_EQ(el2_s2_page_descriptor(&s, ipa), 0);
    CHECK_EQ(flushes, 0);
}

/* A split after force_wb keeps the block's encoding: a page of the shadow stays forced write-back. */
TEST(split_pages_take_the_attributes_of_their_block) {
    u64 *l3;

    init();
    CHECK(el2_s2_force_wb(&s, SHADOW, SHADOW_SIZE));
    CHECK(el2_s2_set_xn(&s, SHADOW + 0x3000, true));
    CHECK(el2_s2_set_xn(&s, DRAM + 0x1000, true));
    l3 = table(*block_of(SHADOW));
    CHECK_EQ(l3[0] & MEMATTR, FWB_FORCE_WB);
    CHECK_EQ(l3[3] & MEMATTR, FWB_FORCE_WB);
    CHECK_EQ(l3[0] & ~MEMATTR & ~TABLE_ADDR & ~DESC_MASK, *block_of(SHADOW + (1 << 21)) & ~MEMATTR & ~TABLE_ADDR & ~DESC_MASK);
    CHECK(l3[3] & XN);
    l3 = table(*block_of(DRAM));
    CHECK_EQ(l3[0] & MEMATTR, FWB_STAGE1);
    CHECK_EQ(l3[0] & XN, 0);
    CHECK_EQ(l3[1] & MEMATTR, FWB_STAGE1);
    CHECK_EQ(s.pool_used, 2);
}

TEST(xn_splits_the_block_down_to_the_one_page) {
    u64 ipa = DRAM + 0x5e884000;
    u64 block = ipa >> 30 << 30;
    u64 *l2, *l3;

    init();
    CHECK(el2_s2_set_xn(&s, ipa, true));
    l2 = table(s.l1[ipa >> 30]);
    CHECK_EQ(s.l1[ipa >> 30] & DESC_MASK, 3);
    /* the 2 MiB blocks around it keep the identity map and the attributes */
    CHECK_EQ(l2[0] & DESC_MASK, 1);
    CHECK_EQ(l2[0] & TABLE_ADDR, block);
    CHECK_EQ(l2[1] & TABLE_ADDR, block + (1 << 21));
    CHECK_EQ(l2[0] & MEMATTR, NORMAL_WB);
    l3 = table(l2[(ipa >> 21) & 511]);
    CHECK_EQ(l2[(ipa >> 21) & 511] & DESC_MASK, 3);
    for (u64 i = 0; i < 512; i++) {
        u64 want = (ipa >> 21 << 21) + (i << 12);

        CHECK_EQ(l3[i] & DESC_MASK, 3);
        CHECK_EQ(l3[i] & TABLE_ADDR, want);
        CHECK_EQ(l3[i] & MEMATTR, NORMAL_WB);
        CHECK_EQ(!!(l3[i] & XN), want == ipa);
    }
    CHECK_EQ(s.pool_used, 1);
}

/* A block and the table that replaces it are never valid in a TLB together: the flush sees the entry invalid. */
TEST(split_is_break_before_make) {
    u64 ipa = DRAM + 0x1000;
    u64 *l2;

    init();
    l2 = table(s.l1[ipa >> 30]);
    watch = &l2[(ipa >> 21) & 511];
    CHECK(el2_s2_set_xn(&s, ipa, true));
    CHECK_EQ(watch_seen, 0);
    CHECK_EQ(flushes, 1); /* the 2 MiB block */
}

TEST(second_page_in_the_same_2mib_needs_no_table) {
    init();
    CHECK(el2_s2_set_xn(&s, DRAM + 0x1000, true));
    CHECK(el2_s2_set_xn(&s, DRAM + 0x5000, true));
    CHECK_EQ(s.pool_used, 1);
    CHECK_EQ(flushes, 1);
}

/* The level-3 descriptor of ipa's page, once the blocks above it are split. */
static u64 *page_of(u64 ipa)
{
    return &table(table(s.l1[ipa >> 30])[(ipa >> 21) & 511])[(ipa >> 12) & 511];
}

TEST(page_descriptor_returns_the_l3_entry_for_any_offset_in_the_page) {
    u64 ipa = DRAM + 0x5e884800;

    init();
    CHECK_EQ(el2_s2_page_descriptor(&s, ipa), 0);
    CHECK(el2_s2_set_xn(&s, ipa, true));
    CHECK_EQ(el2_s2_page_descriptor(&s, ipa + 0x200), (DRAM + 0x5e884000) | XN | 0x7ff);
    CHECK_EQ(s.pool_used, 1);
}



TEST(xn_removed_gives_the_page_back) {
    u64 ipa = DRAM + 0x1000;

    init();
    CHECK(el2_s2_set_xn(&s, ipa, true));
    CHECK(*page_of(ipa) & XN);
    CHECK(el2_s2_set_xn(&s, ipa, false));
    CHECK_EQ(*page_of(ipa) & XN, 0);
}

TEST(xn_off_where_nothing_was_split_changes_no_table) {
    init();
    CHECK(el2_s2_set_xn(&s, DRAM + 0x1000, false));
    CHECK_EQ(s.pool_used, 0);
    CHECK_EQ(s.l1[DRAM >> 30] & DESC_MASK, 3);
}

TEST(xn_refused_outside_dram_and_with_the_pool_empty) {
    u64 ipa;

    init();
    CHECK(!el2_s2_set_xn(&s, DRAM - 0x1000, true));
    CHECK(!el2_s2_set_xn(&s, EL2_S2_DRAM_END, true));
    /* a page in each 1 GiB block takes one L3 table */
    for (u32 i = 0; i < EL2_S2_POOL_TABLES; i++)
        CHECK(el2_s2_set_xn(&s, DRAM + ((u64)i << 30), true));
    CHECK_EQ(s.pool_used, EL2_S2_POOL_TABLES);
    ipa = DRAM + ((u64)EL2_S2_POOL_TABLES << 30);
    CHECK(!el2_s2_set_xn(&s, ipa, true));
    CHECK_EQ(table(s.l1[ipa >> 30])[(ipa >> 21) & 511] & DESC_MASK, 1);
}

TEST(vbar_change_moves_the_xn_page) {
    u64 a = DRAM + 0x5e884800, b = DRAM + 0x20000800;

    init();
    CHECK(el2_s2_track_vbar(&s, a));
    CHECK(*page_of(a) & XN);
    CHECK_EQ(s.vbar, a);
    CHECK(!el2_s2_track_vbar(&s, a)); /* the same table again changes nothing */
    CHECK(el2_s2_track_vbar(&s, b));
    CHECK_EQ(s.vbar, b);
    CHECK_EQ(*page_of(a) & XN, 0);
    CHECK(*page_of(b) & XN);
}

TEST(vbar_outside_dram_is_not_tracked_and_frees_the_old_page) {
    u64 a = DRAM + 0x1800, away = 0xffff800000001000ULL;

    init();
    CHECK(el2_s2_track_vbar(&s, a));
    CHECK(el2_s2_track_vbar(&s, away)); /* the old page changed */
    CHECK_EQ(s.vbar, 0);
    CHECK(!s.xn);
    CHECK_EQ(*page_of(a) & XN, 0);
    CHECK(!el2_s2_track_vbar(&s, away));
}

TEST(passthrough_opens_the_page_and_the_tick_closes_it) {
    u64 a = DRAM + 0x1800;

    init();
    CHECK(el2_s2_track_vbar(&s, a));
    CHECK(el2_s2_xn_vbar(&s, false));
    CHECK_EQ(*page_of(a) & XN, 0);
    CHECK_EQ(s.vbar, a);              /* still the tracked table */
    CHECK(!el2_s2_track_vbar(&s, a)); /* the same VBAR does not close it again */
    CHECK(!el2_s2_xn_vbar(&s, false));
    CHECK(el2_s2_xn_vbar(&s, true));
    CHECK(*page_of(a) & XN);
}

#define ESR_IABORT_PERM_L3 ((0x20ULL << 26) | 0xf)
#define HPFAR(ipa)         (((ipa) >> 12) << 4)

/* Only a synchronous entry can be an UNDEF: the ESR_EL1 an IRQ or FIQ finds there is the last synchronous one's. */
TEST(abort_at_the_first_word_of_a_synchronous_entry_is_a_sync_vector_fetch) {
    u64 vbar = DRAM + 0x5e884800;

    CHECK_EQ(el2_s2_classify(ESR_IABORT_PERM_L3, HPFAR(vbar), vbar + 0x200, vbar), EL2_S2_SYNC_VECTOR);
    CHECK_EQ(el2_s2_classify(ESR_IABORT_PERM_L3, HPFAR(vbar), vbar, vbar), EL2_S2_SYNC_VECTOR);
    CHECK_EQ(el2_s2_classify(ESR_IABORT_PERM_L3, HPFAR(vbar), vbar + 0x600, vbar), EL2_S2_SYNC_VECTOR);
}

/* The M5 leaves HPFAR_EL2 zero on a stage-2 permission fault; FAR is the IPA on this identity map. */
TEST(abort_with_zero_hpfar_uses_far_on_the_identity_map) {
    u64 vbar = DRAM + 0x5e884800;

    CHECK_EQ(el2_s2_classify(ESR_IABORT_PERM_L3, 0, vbar + 0x200, vbar), EL2_S2_SYNC_VECTOR);
}

TEST(abort_at_the_first_word_of_an_irq_fiq_or_serror_entry_is_a_vector_fetch) {
    u64 vbar = DRAM + 0x5e884800;

    CHECK_EQ(el2_s2_classify(ESR_IABORT_PERM_L3, HPFAR(vbar), vbar + 0x280, vbar), EL2_S2_VECTOR);
    CHECK_EQ(el2_s2_classify(ESR_IABORT_PERM_L3, HPFAR(vbar), vbar + 0x300, vbar), EL2_S2_VECTOR);
    CHECK_EQ(el2_s2_classify(ESR_IABORT_PERM_L3, HPFAR(vbar), vbar + 0x780, vbar), EL2_S2_VECTOR);
}

/* The tick can re-arm XN while the guest is already in an entry that went through: the registers are not its own any more. */
TEST(abort_inside_an_entry_is_not_a_vector_fetch) {
    u64 vbar = DRAM + 0x5e884800;

    CHECK_EQ(el2_s2_classify(ESR_IABORT_PERM_L3, HPFAR(vbar), vbar + 0x204, vbar), EL2_S2_PAGE);
    CHECK_EQ(el2_s2_classify(ESR_IABORT_PERM_L3, HPFAR(vbar), vbar + 0x20c, vbar), EL2_S2_PAGE);
    CHECK_EQ(el2_s2_classify(ESR_IABORT_PERM_L3, HPFAR(vbar), vbar + 0x2fc, vbar), EL2_S2_PAGE);
    CHECK_EQ(el2_s2_classify(ESR_IABORT_PERM_L3, HPFAR(vbar), vbar + 0x7ff, vbar), EL2_S2_PAGE);
}

TEST(abort_elsewhere_in_the_page_is_not_a_vector_fetch) {
    u64 vbar = DRAM + 0x5e884800;

    CHECK_EQ(el2_s2_classify(ESR_IABORT_PERM_L3, HPFAR(vbar), vbar + 0x800, vbar), EL2_S2_PAGE);
    CHECK_EQ(el2_s2_classify(ESR_IABORT_PERM_L3, HPFAR(vbar), (vbar & ~0xfffULL) + 0x7c0, vbar), EL2_S2_PAGE);
}

TEST(proxy_vector_targets_real_guest_entries) {
    u64 vbar = DRAM + 0x5e884800, proxy = DRAM + 0x1000, out;

    for (u32 vec = 0; vec < 16; vec++) {
        CHECK(el2_s2_proxy_vector(vbar, vbar, proxy, vec, &out));
        CHECK_EQ(out, vbar + vec * 0x80);
    }
    CHECK(!el2_s2_proxy_vector(proxy, proxy, proxy, 4, &out));
    CHECK(!el2_s2_proxy_vector(vbar + 0x80, vbar + 0x80, proxy, 4, &out));
    CHECK(!el2_s2_proxy_vector(DRAM - 0x1000, DRAM - 0x1000, proxy, 4, &out));
    CHECK(!el2_s2_proxy_vector(vbar, vbar, proxy, 16, &out));
}

TEST(proxy_vector_of_a_kernel_va_table_returns_the_va_entry) {
    /* ntoskrnl's VBAR is a TTBR1 address; its table lies at a DRAM IPA. The guest resumes at the VA. */
    u64 vbar = 0xfffff803e2876800ULL, ipa = DRAM + 0x49436800, proxy = DRAM + 0x1000, out;

    for (u32 vec = 0; vec < 16; vec++) {
        CHECK(el2_s2_proxy_vector(vbar, ipa, proxy, vec, &out));
        CHECK_EQ(out, vbar + vec * 0x80);
    }
    CHECK(!el2_s2_proxy_vector(vbar, 0, proxy, 0, &out));            /* not translated */
    CHECK(!el2_s2_proxy_vector(vbar, 0x280000000ULL, proxy, 0, &out)); /* MMIO, not DRAM */
    CHECK(!el2_s2_proxy_vector(vbar, ipa + 0x80, proxy, 0, &out));   /* misaligned table */
}

TEST(par_to_ipa_keeps_the_page_offset_and_rejects_a_fault) {
    /* PAR_EL1 after AT S1E1R: F=0 with PA[47:12] and attributes, or F=1 with the fault status. */
    CHECK_EQ(el2_par_to_ipa(0x4000010049436f00ULL, 0xfffff803e2876800ULL), 0x10049436800ULL);
    CHECK_EQ(el2_par_to_ipa(0x0000010049300000ULL, 0xfffff803e2740afcULL), 0x10049300afcULL);
    CHECK_EQ(el2_par_to_ipa(0x809, 0xfffff803e2876800ULL), 0);
}

TEST(abort_that_is_not_ours_is_other) {
    u64 vbar = DRAM + 0x5e884800;

    /* another page, a translation fault (IFSC 0x07), a data abort (EC 0x24), no page execute-never now */
    CHECK_EQ(el2_s2_classify(ESR_IABORT_PERM_L3, HPFAR(vbar + 0x1000), vbar + 0x1000, vbar), EL2_S2_OTHER);
    CHECK_EQ(el2_s2_classify((0x20ULL << 26) | 0x07, HPFAR(vbar), vbar, vbar), EL2_S2_OTHER);
    CHECK_EQ(el2_s2_classify((0x24ULL << 26) | 0xf, HPFAR(vbar), vbar, vbar), EL2_S2_OTHER);
    CHECK_EQ(el2_s2_classify(ESR_IABORT_PERM_L3, HPFAR(vbar), vbar, 0), EL2_S2_OTHER);
}

/* ---- the split on a fault: el2_s2_split_at, the fault decode, the retry bound, the pool ---- */

TEST(split_keeps_attributes_and_breaks_first) {
    u64 ipa = DRAM + 0x40200000, *l2;

    init();
    CHECK(el2_s2_force_nc(&s, DRAM + 0x40200000, 0x200000));
    l2 = table(s.l1[ipa >> 30]);
    watch = &l2[(ipa >> 21) & 511];
    CHECK_EQ(el2_s2_split_at(&s, ipa), EL2_S2_SPLIT_DONE);
    CHECK_EQ(watch_seen, 0); /* invalid during the flush */
    CHECK_EQ(el2_s2_page_descriptor(&s, ipa + 0x3000) & MEMATTR, 0x5ULL << 2);
    CHECK_EQ(el2_s2_page_descriptor(&s, ipa + 0x3000) & TABLE_ADDR, ipa + 0x3000);
    CHECK_EQ(el2_s2_split_at(&s, ipa), EL2_S2_SPLIT_ALREADY);
}

TEST(split_refuses_unmapped_and_reports_an_empty_pool) {
    init();
    CHECK(el2_s2_unmap(&s, DRAM + 0x80000000, 0x200000));
    CHECK_EQ(el2_s2_split_at(&s, DRAM + 0x80000000), EL2_S2_SPLIT_UNMAPPED);
    for (u32 i = 0; i < EL2_S2_POOL_TABLES; i++)
        CHECK_EQ(el2_s2_split_at(&s, DRAM + ((u64)i << 21)), EL2_S2_SPLIT_DONE);
    CHECK_EQ(el2_s2_split_at(&s, DRAM + (64ULL << 21)), EL2_S2_SPLIT_POOL_EMPTY);
}

TEST(split_refuses_an_ipa_with_no_level_two_table) {
    init();
    CHECK_EQ(el2_s2_split_at(&s, EL2_S2_DRAM_END), EL2_S2_SPLIT_UNMAPPED);
    CHECK_EQ(el2_s2_split_at(&s, 0x1F000000000ULL), EL2_S2_SPLIT_UNMAPPED);
    CHECK_EQ(el2_s2_split_at(&s, ~0ULL), EL2_S2_SPLIT_UNMAPPED);
    CHECK_EQ(s.pool_used, 0);
    CHECK_EQ(flushes, 0);
}

TEST(split_mmio_block_stays_device) {
    u64 *l2, *l3;

    init();
    CHECK_EQ(el2_s2_split_at(&s, 0x200000000ULL), EL2_S2_SPLIT_DONE);
    l2 = table(s.l1[8]);
    CHECK_EQ(l2[0] & DESC_MASK, 3);
    l3 = table(l2[0]);
    for (u64 i = 0; i < 512; i++) {
        CHECK_EQ(l3[i] & DESC_MASK, 3);
        CHECK_EQ(l3[i] & TABLE_ADDR, 0x200000000ULL + (i << 12));
        CHECK_EQ(l3[i] & MEMATTR, DEVICE_NGNRE);
        CHECK(l3[i] & XN);
    }
    CHECK_EQ(l2[1] & DESC_MASK, 1); /* the neighbour stays a block */
}

TEST(split_takes_the_extra_pool_after_the_static_tables) {
    static u64 extra[3][EL2_S2_TABLE_ENTRIES] __attribute__((aligned(4096)));

    init();
    el2_s2_set_pool(&s, extra, 3);
    for (u32 i = 0; i < EL2_S2_POOL_TABLES + 3; i++)
        CHECK_EQ(el2_s2_split_at(&s, DRAM + ((u64)i << 21)), EL2_S2_SPLIT_DONE);
    CHECK_EQ(el2_s2_split_at(&s, DRAM + (64ULL << 21)), EL2_S2_SPLIT_POOL_EMPTY);
    CHECK_EQ(table(*block_of(DRAM + ((u64)EL2_S2_POOL_TABLES << 21))), (u64 *)extra[0]);
    CHECK_EQ(table(*block_of(DRAM + ((u64)(EL2_S2_POOL_TABLES + 2) << 21))), (u64 *)extra[2]);
    CHECK_EQ(extra[1][7] & TABLE_ADDR, DRAM + ((u64)(EL2_S2_POOL_TABLES + 1) << 21) + (7 << 12));
    /* init forgets the extra tables: a fresh map has the static ones only */
    init();
    for (u32 i = 0; i < EL2_S2_POOL_TABLES; i++)
        CHECK_EQ(el2_s2_split_at(&s, DRAM + ((u64)i << 21)), EL2_S2_SPLIT_DONE);
    CHECK_EQ(el2_s2_split_at(&s, DRAM + (64ULL << 21)), EL2_S2_SPLIT_POOL_EMPTY);
}

TEST(set_xn_uses_the_extra_pool_too) {
    static u64 extra[1][EL2_S2_TABLE_ENTRIES] __attribute__((aligned(4096)));

    init();
    el2_s2_set_pool(&s, extra, 1);
    for (u32 i = 0; i < EL2_S2_POOL_TABLES; i++)
        CHECK(el2_s2_set_xn(&s, DRAM + ((u64)i << 21), true));
    CHECK(el2_s2_set_xn(&s, DRAM + (20ULL << 21), true));
    CHECK(!el2_s2_set_xn(&s, DRAM + (21ULL << 21), true));
}

TEST(pool_tables_follow_the_window) {
    CHECK_EQ(el2_s2_pool_tables_for(42378ULL << 20), 21189 + 64);
    CHECK_EQ(el2_s2_pool_tables_for(0), 64);
    CHECK_EQ(el2_s2_pool_tables_for((2ULL << 20) - 1), 64);
    CHECK_EQ(el2_s2_pool_tables_for(2ULL << 20), 65);
}

TEST(fault_kind_decodes_fsc) {
    CHECK_EQ(el2_s2_fault_kind(0x82000002), EL2_S2F_ADDRSIZE);
    CHECK_EQ(el2_s2_fault_kind(0x82000001), EL2_S2F_ADDRSIZE);
    CHECK_EQ(el2_s2_fault_kind(0x92000006), EL2_S2F_TRANSLATION);
    CHECK_EQ(el2_s2_fault_kind(0x9200004f), EL2_S2F_OTHER);
    /* levels 0 to 3 of both kinds, either abort from a lower EL */
    for (u32 fsc = 0; fsc < 4; fsc++) {
        CHECK_EQ(el2_s2_fault_kind(0x92000000 | fsc), EL2_S2F_ADDRSIZE);
        CHECK_EQ(el2_s2_fault_kind(0x82000000 | (4 + fsc)), EL2_S2F_TRANSLATION);
    }
    CHECK_EQ(el2_s2_fault_kind(0x9200000d), EL2_S2F_OTHER); /* permission */
    CHECK_EQ(el2_s2_fault_kind(0x92000009), EL2_S2F_OTHER); /* access flag */
    /* not an abort from a lower EL: an HVC, an abort taken at EL2 */
    CHECK_EQ(el2_s2_fault_kind(0x5a000000 | 6), EL2_S2F_OTHER);
    CHECK_EQ(el2_s2_fault_kind(0x96000006), EL2_S2F_OTHER);
}

TEST(retry_is_bounded_per_ipa) {
    struct el2_s2_retry r = {0};

    for (u32 i = 0; i < EL2_S2_RETRY_MAX; i++)
        CHECK(el2_s2_retry_ok(&r, 0x10004800000ULL));
    CHECK(!el2_s2_retry_ok(&r, 0x10004800000ULL));
    CHECK(!el2_s2_retry_ok(&r, 0x10004800000ULL));
    CHECK(el2_s2_retry_ok(&r, 0x10004a00000ULL)); /* another ipa: a new count */
    for (u32 i = 1; i < EL2_S2_RETRY_MAX; i++)
        CHECK(el2_s2_retry_ok(&r, 0x10004a00000ULL));
    CHECK(!el2_s2_retry_ok(&r, 0x10004a00000ULL));
}

TEST(retry_reset_starts_the_count_over) {
    struct el2_s2_retry r = {0};

    for (u32 i = 0; i < EL2_S2_RETRY_MAX; i++)
        CHECK(el2_s2_retry_ok(&r, 0x10004800000ULL));
    CHECK(!el2_s2_retry_ok(&r, 0x10004800000ULL));
    el2_s2_retry_reset(&r); /* the tick: sixteen retries hours apart are not a loop */
    for (u32 i = 0; i < EL2_S2_RETRY_MAX; i++)
        CHECK(el2_s2_retry_ok(&r, 0x10004800000ULL));
    CHECK(!el2_s2_retry_ok(&r, 0x10004800000ULL));
}

TEST(retry_reset_forgets_the_ipa_too) {
    struct el2_s2_retry r = {0};

    CHECK(el2_s2_retry_ok(&r, 0));
    el2_s2_retry_reset(&r);
    CHECK_EQ(r.count, 0);
    CHECK_EQ(r.ipa, 0);
}

TEST(retry_of_ipa_zero_is_bounded_too) {
    struct el2_s2_retry r = {0};

    for (u32 i = 0; i < EL2_S2_RETRY_MAX; i++)
        CHECK(el2_s2_retry_ok(&r, 0));
    CHECK(!el2_s2_retry_ok(&r, 0));
}

#define ESR_ADDRSIZE_L2 (0x82000002ULL)
#define ESR_TRANS_L3    (0x92000007ULL)
#define ESR_PERM_L3     (0x9200000fULL)

#define ESR_ADDRSIZE_L3 (0x82000003ULL)
#define ESR_ADDRSIZE_L1 (0x82000001ULL)
#define ESR_ADDRSIZE_L0 (0x82000000ULL)

TEST(react_splits_a_block_on_a_level_2_address_size_fault) {
    struct el2_s2_retry r = {0};
    u64 ipa = DRAM + 0x40200000;

    init();
    CHECK_EQ(el2_s2_react(&s, &r, ESR_ADDRSIZE_L2, ipa + 0x1234), EL2_S2R_SPLIT);
    CHECK_EQ(s.pool_used, 1);
    CHECK_EQ(el2_s2_page_descriptor(&s, ipa) & TABLE_ADDR, ipa);
}

TEST(react_retries_a_level_2_address_size_fault_on_a_block_another_vcpu_split_within_the_bound) {
    struct el2_s2_retry r = {0};
    u64 ipa = DRAM + 0x40200000;

    init();
    CHECK_EQ(el2_s2_react(&s, &r, ESR_ADDRSIZE_L2, ipa), EL2_S2R_SPLIT); /* the first vCPU */
    for (u32 i = 0; i < EL2_S2_RETRY_MAX; i++)                            /* the second one, same fault */
        CHECK_EQ(el2_s2_react(&s, &r, ESR_ADDRSIZE_L2, ipa + 0x1234), EL2_S2R_RETRY);
    CHECK_EQ(el2_s2_react(&s, &r, ESR_ADDRSIZE_L2, ipa + 0x1234), EL2_S2R_RETRY_LOOP);
    CHECK_EQ(s.pool_used, 1); /* a retry splits nothing */
}

TEST(react_level_3_address_size_fault_is_on_a_page_and_never_a_retry) {
    struct el2_s2_retry r = {0};
    u64 ipa = DRAM + 0x40200000;

    init();
    CHECK_EQ(el2_s2_react(&s, &r, ESR_ADDRSIZE_L3, ipa), EL2_S2R_NOT_MINE); /* a block: a level-3 walk cannot have seen it */
    CHECK_EQ(el2_s2_split_at(&s, ipa), EL2_S2_SPLIT_DONE);
    for (u32 i = 0; i < 2 * EL2_S2_RETRY_MAX; i++)
        CHECK_EQ(el2_s2_react(&s, &r, ESR_ADDRSIZE_L3, ipa + 0x3000), EL2_S2R_ON_PAGE);
    CHECK_EQ(s.pool_used, 1);
}

TEST(react_level_0_and_1_address_size_faults_split_nothing) {
    struct el2_s2_retry r = {0};
    u64 ipa = DRAM + 0x40200000;

    init();
    CHECK_EQ(el2_s2_react(&s, &r, ESR_ADDRSIZE_L1, ipa), EL2_S2R_ABOVE_BLOCK);
    CHECK_EQ(el2_s2_react(&s, &r, ESR_ADDRSIZE_L0, ipa), EL2_S2R_ABOVE_BLOCK);
    CHECK_EQ(el2_s2_react(&s, &r, ESR_ADDRSIZE_L1, 0x1F000000000ULL), EL2_S2R_NOT_MINE); /* nothing maps it */
    CHECK_EQ(s.pool_used, 0);
    CHECK_EQ(flushes, 0);
}

TEST(react_reports_an_empty_pool_and_leaves_unmapped_and_other_faults_alone) {
    struct el2_s2_retry r = {0};

    init();
    CHECK(el2_s2_unmap(&s, DRAM + 0x80000000, 0x200000));
    CHECK_EQ(el2_s2_react(&s, &r, ESR_ADDRSIZE_L2, DRAM + 0x80000000), EL2_S2R_NOT_MINE);
    CHECK_EQ(el2_s2_react(&s, &r, ESR_TRANS_L3, DRAM + 0x80000000), EL2_S2R_NOT_MINE);
    CHECK_EQ(el2_s2_react(&s, &r, ESR_ADDRSIZE_L2, 0x1F000000000ULL), EL2_S2R_NOT_MINE);
    CHECK_EQ(el2_s2_react(&s, &r, ESR_TRANS_L3, 0x1F000000000ULL), EL2_S2R_NOT_MINE);
    CHECK_EQ(el2_s2_react(&s, &r, ESR_PERM_L3, DRAM), EL2_S2R_NOT_MINE);
    CHECK_EQ(s.pool_used, 0);
    for (u32 i = 0; i < EL2_S2_POOL_TABLES; i++)
        CHECK_EQ(el2_s2_react(&s, &r, ESR_ADDRSIZE_L2, DRAM + ((u64)i << 21)), EL2_S2R_SPLIT);
    CHECK_EQ(el2_s2_react(&s, &r, ESR_ADDRSIZE_L2, DRAM + (64ULL << 21)), EL2_S2R_POOL_EMPTY);
}

TEST(react_retries_a_translation_fault_on_a_valid_descriptor_a_bounded_number_of_times) {
    struct el2_s2_retry r = {0};
    u64 ipa = DRAM + 0x40200000;

    init();
    /* a block descriptor is valid */
    for (u32 i = 0; i < EL2_S2_RETRY_MAX; i++)
        CHECK_EQ(el2_s2_react(&s, &r, ESR_TRANS_L3, ipa), EL2_S2R_RETRY);
    CHECK_EQ(el2_s2_react(&s, &r, ESR_TRANS_L3, ipa), EL2_S2R_RETRY_LOOP);
    /* a page descriptor is valid too, another ipa counts anew */
    CHECK_EQ(el2_s2_split_at(&s, ipa), EL2_S2_SPLIT_DONE);
    CHECK_EQ(el2_s2_react(&s, &r, ESR_TRANS_L3, ipa + 0x5000), EL2_S2R_RETRY);
    CHECK_EQ(s.pool_used, 1); /* a retry splits nothing */
}

TEST(react_does_not_retry_an_invalid_page_descriptor) {
    struct el2_s2_retry r = {0};
    u64 ipa = DRAM + 0x40200000;

    init();
    CHECK_EQ(el2_s2_split_at(&s, ipa), EL2_S2_SPLIT_DONE);
    table(*block_of(ipa))[5] = 0;
    CHECK_EQ(el2_s2_react(&s, &r, ESR_TRANS_L3, ipa + 0x5000), EL2_S2R_NOT_MINE);
    CHECK_EQ(el2_s2_react(&s, &r, ESR_ADDRSIZE_L3, ipa + 0x5000), EL2_S2R_ON_PAGE);
}

/* ---- cleaning to the point of coherency, and the pool's range ---- */

static u32 cleans;
static struct {
    const void *p;
    u32 size;
    u32 flushes_before; /* flush() calls seen when the clean ran */
    u64 entry_value;    /* what the watched entry held */
} clean_log[8];

static void clean_cb(const void *p, u32 size)
{
    if (cleans < 8)
        clean_log[cleans] = (typeof(clean_log[0])){p, size, flushes, watch ? *watch : 0};
    cleans++;
}

TEST(split_cleans_the_break_then_the_filled_table_then_the_table_entry) {
    u64 ipa = DRAM + 0x40200000, *entry, *t;

    init();
    el2_s2_set_clean(&s, clean_cb);
    cleans = 0;
    entry = &table(s.l1[ipa >> 30])[(ipa >> 21) & 511];
    watch = entry;
    CHECK_EQ(el2_s2_split_at(&s, ipa), EL2_S2_SPLIT_DONE);
    t = table(*entry);
    CHECK_EQ(cleans, 3);
    /* the invalid entry first, before the TLB maintenance */
    CHECK_EQ(clean_log[0].p, (void *)entry);
    CHECK_EQ(clean_log[0].size, 8);
    CHECK_EQ(clean_log[0].entry_value, 0);
    CHECK_EQ(clean_log[0].flushes_before, 0);
    /* then the whole table, after the maintenance, and while the entry is still invalid */
    CHECK_EQ(clean_log[1].p, (void *)t);
    CHECK_EQ(clean_log[1].size, 4096);
    CHECK_EQ(clean_log[1].flushes_before, 1);
    CHECK_EQ(clean_log[1].entry_value, 0);
    /* last the entry that points to it */
    CHECK_EQ(clean_log[2].p, (void *)entry);
    CHECK_EQ(clean_log[2].size, 8);
    CHECK_EQ(clean_log[2].entry_value & DESC_MASK, 3);
    /* init forgets the callback */
    init();
    cleans = 0;
    CHECK_EQ(el2_s2_split_at(&s, ipa), EL2_S2_SPLIT_DONE);
    CHECK_EQ(cleans, 0);
}

TEST(pool_fits_inside_dram_below_the_window_and_clear_of_the_image) {
    u64 win = 0x10110000000ULL;
    u64 img = DRAM + 0x4000000, img_size = 0x1000000;

    CHECK(el2_s2_pool_fits(DRAM + 0x8000000, 21253ULL * 4096, win, img, img_size));
    CHECK(!el2_s2_pool_fits(DRAM + 0x8000800, 4096, win, img, img_size));          /* not 4 KiB aligned */
    CHECK(!el2_s2_pool_fits(DRAM + 0x8000000, 0, win, img, img_size));             /* empty */
    CHECK(!el2_s2_pool_fits(DRAM - 4096, 8192, win, img, img_size));               /* starts below DRAM */
    CHECK(!el2_s2_pool_fits(EL2_S2_DRAM_END - 4096, 8192, EL2_S2_DRAM_END + 0x1000000, img, img_size)); /* past DRAM */
    CHECK(!el2_s2_pool_fits(EL2_S2_DRAM_END, 4096, EL2_S2_DRAM_END + 0x1000000, img, img_size));        /* the heap hole's end */
    CHECK(!el2_s2_pool_fits(win - 4096, 8192, win, img, img_size));                /* into the window */
    CHECK(el2_s2_pool_fits(win - 8192, 8192, win, img, img_size));                 /* up to it */
    CHECK(!el2_s2_pool_fits(img - 4096, 8192, win, img, img_size));                /* into the image's start */
    CHECK(!el2_s2_pool_fits(img + 0x800000, 4096, win, img, img_size));            /* inside the image */
    CHECK(!el2_s2_pool_fits(img + img_size - 4096, 8192, win, img, img_size));     /* over its end */
    CHECK(el2_s2_pool_fits(img + img_size, 4096, win, img, img_size));             /* right after it */
    CHECK(!el2_s2_pool_fits(~0ULL - 4095, 8192, ~0ULL, img, img_size));            /* wraps */
}

/* The real ANS and SART pages. F2 and F11 values; the first six ANS regs and the SART reg overlap nothing but the SART page
 * 0x41dd47000, which the ANS reg 0x41dd47c00 rounds into. */
#define PAGE 0x1000ULL
static const struct fake_adt_node ans_nodes[] = {
    {"ans", 8, {{0x419600000ULL, 0x88000}, {0x419050000ULL, 0x4000}, {0x41dcc0000ULL, 0x60010}, {0x41b000000ULL, 0x18000},
                {0x41db90000ULL, 0xc000}, {0x41dd47c00ULL, 0x4000}, {0x45dcc0000ULL, 0x10000}, {0x41dc50000ULL, 0xc000}}},
    {"sart-ans", 1, {{0x41dd44000ULL, 0x4000}}},
};

struct pr { u64 base, end; };
static const struct pr ans_pages[] = { /* rounded outward to 4 KiB */
    {0x419600000ULL, 0x419688000ULL}, {0x419050000ULL, 0x419054000ULL}, {0x41dcc0000ULL, 0x41dd21000ULL},
    {0x41b000000ULL, 0x41b018000ULL}, {0x41db90000ULL, 0x41db9c000ULL}, {0x41dd47000ULL, 0x41dd4c000ULL},
    {0x45dcc0000ULL, 0x45dcd0000ULL}, {0x41dc50000ULL, 0x41dc5c000ULL}, {0x41dd44000ULL, 0x41dd48000ULL},
};
#define N_ANS_PAGES 309 /* 310 listed, the SART page 0x41dd47000 is in two of them */

static bool unmapped_page(u64 ipa)
{
    return (*block_of(ipa) & DESC_MASK) == 3 && !(table(*block_of(ipa))[(ipa >> 12) & 511] & 1);
}

/* The descriptor that maps ipa: the level-3 page, or the 2 MiB block while it is not split. */
static u64 leaf_of(u64 ipa)
{
    u64 blk = *block_of(ipa);

    return (blk & DESC_MASK) == 3 ? table(blk)[(ipa >> 12) & 511] : blk;
}

static bool in_ans_range(u64 ipa)
{
    for (u32 i = 0; i < sizeof ans_pages / sizeof *ans_pages; i++)
        if (ipa >= ans_pages[i].base && ipa < ans_pages[i].end)
            return true;
    return false;
}

TEST(s2_unmap_ans_ranges) {
    u64 dram_before, ngnre_xn = DEVICE_NGNRE | XN;
    u32 pages;

    init();
    dram_before = *block_of(DRAM);
    pages = el2_s2_unmap_ans(&s, fake_adt_set(ans_nodes, 2));
    CHECK_EQ(pages, N_ANS_PAGES);
    for (u32 i = 0; i < sizeof ans_pages / sizeof *ans_pages; i++) {
        u64 b = ans_pages[i].base, e = ans_pages[i].end;

        CHECK_EQ(*block_of(b) & DESC_MASK, 3); /* split to level 3 */
        for (u64 ipa = b; ipa < e; ipa += PAGE)
            CHECK(unmapped_page(ipa));
        if (!in_ans_range(b - PAGE)) { /* a neighbour outside every range keeps its device attributes */
            u64 d = leaf_of(b - PAGE);

            CHECK(d & 1);
            CHECK_EQ(d & (MEMATTR | XN), ngnre_xn & (MEMATTR | XN));
        }
        if (!in_ans_range(e)) {
            u64 d = leaf_of(e);

            CHECK(d & 1);
            CHECK_EQ(d & (MEMATTR | XN), ngnre_xn & (MEMATTR | XN));
        }
    }
    CHECK_EQ(s.pool_used, 6); /* six 2 MiB blocks */
    CHECK_EQ(*block_of(DRAM), dram_before);
    CHECK_EQ(*block_of(0x419400000ULL) & DESC_MASK, 1); /* a device block nothing there touches stays a block */
    CHECK(flushes > 0);                                 /* every split broke before making */
}

TEST(s2_unmap_rounds_outward) {
    static const struct fake_adt_node n[] = {
        {"ans", 1, {{0x41dd47c00ULL, 0x4000}}},
        {"sart-ans", 1, {{0x41dd44000ULL, 0x1000}}},
    };

    init();
    CHECK_EQ(el2_s2_unmap_ans(&s, fake_adt_set(n, 2)), 6); /* 0x41dd47000..0x41dd4b000 inclusive, and the SART page */
    for (u64 ipa = 0x41dd47000ULL; ipa <= 0x41dd4b000ULL; ipa += PAGE)
        CHECK(unmapped_page(ipa));
    CHECK(!unmapped_page(0x41dd46000ULL));
    CHECK(!unmapped_page(0x41dd4c000ULL));
}

struct seen { u32 n; u64 base[16], size[16]; char shared[16][24]; };

static void note(void *ctx, u64 base, u64 size, const char *shared)
{
    struct seen *w = ctx;

    w->base[w->n] = base;
    w->size[w->n] = size;
    strncpy(w->shared[w->n], shared ? shared : "", 23);
    w->n++;
}

TEST(s2_unmap_ans_reports_each_range_and_names_a_page_shared_with_another_node) {
    static const struct fake_adt_node n[] = {
        {"ans", 2, {{0x419600000ULL, 0x88000}, {0x41dd47c00ULL, 0x4000}}},
        {"sart-ans", 1, {{0x41dd44000ULL, 0x4000}}},
        {"uart", 1, {{0x419000000ULL, 0x2000}}},     /* clear of ANS */
        {"spmi", 1, {{0x419687000ULL, 0x2000}}},     /* shares the last page of ans reg[0] */
    };
    struct seen w = {0};

    init();
    CHECK_EQ(el2_s2_unmap_ans_report(&s, fake_adt_set(n, 4), note, &w), 0x88 + 5 + 4 - 1);
    CHECK_EQ(w.n, 3);
    CHECK_EQ(w.base[0], 0x419600000ULL);
    CHECK_EQ(w.size[0], 0x88000);
    CHECK_STR(w.shared[0], "spmi"); /* unmapped anyway */
    CHECK_EQ(w.base[1], 0x41dd47000ULL);
    CHECK_EQ(w.size[1], 0x5000);
    CHECK_STR(w.shared[1], "sart-ans");
    CHECK_EQ(w.base[2], 0x41dd44000ULL);
    CHECK_STR(w.shared[2], "ans");
    CHECK(unmapped_page(0x419687000ULL));
}

TEST(s2_unmap_ans_fails_closed_when_the_pool_is_empty_or_a_node_is_missing) {
    init();
    s.pool_used = EL2_S2_POOL_TABLES; /* no table left for a split, no extra pool */
    CHECK_EQ(el2_s2_unmap_ans(&s, fake_adt_set(ans_nodes, 2)), EL2_S2_ANS_FAILED);
    init();
    CHECK_EQ(el2_s2_unmap_ans(&s, fake_adt_set(ans_nodes + 1, 1)), EL2_S2_ANS_FAILED); /* no /arm-io/ans */
}

TEST(s2_unmap_page_refuses_dram_and_is_idempotent) {
    init();
    CHECK_EQ(el2_s2_unmap_page(&s, DRAM), -1);
    CHECK_EQ(el2_s2_unmap_page(&s, EL2_S2_DRAM_END), -1);
    CHECK_EQ(el2_s2_unmap_page(&s, 0x41dcc0000ULL), 1);
    CHECK(unmapped_page(0x41dcc0000ULL));
    CHECK_EQ(el2_s2_unmap_page(&s, 0x41dcc0000ULL), 0); /* again: still unmapped, nothing left to do */
    CHECK_EQ(s.pool_used, 1);
}

/* The two regions the M5 Pro's memory controller keeps from the application processor (/chosen/carveout-memory-map region-id-2, the ANS
 * region, and region-id-4; 2026-11-04 ADT capture). Neither starts or ends on a 2 MiB boundary. */
#define TZ_ANS_BASE 0x10bd9a60000ULL
#define TZ_ANS_SIZE 0x25800000ULL
#define TZ_R4_BASE  0x10bc8aa8000ULL
#define TZ_R4_SIZE  0x2048000ULL
#define TZ_HIT      0x10be5c48600ULL /* L2C_ERR_ADR bits 41:0 of the captured SError */

TEST(unmap_range_clears_whole_blocks_and_the_pages_of_the_two_edge_blocks) {
    u64 end = TZ_ANS_BASE + TZ_ANS_SIZE, below, above;

    init();
    below = *block_of(TZ_ANS_BASE - (1 << 21));
    above = *block_of(end + (1 << 21));
    CHECK_EQ(el2_s2_unmap_range(&s, TZ_ANS_BASE, TZ_ANS_SIZE), (int)(TZ_ANS_SIZE >> 12));
    /* the first and the last block are tables now: the pages of the range are gone, the others map what the block mapped */
    CHECK_EQ(s.pool_used, 2);
    CHECK(unmapped_page(TZ_ANS_BASE));
    CHECK(unmapped_page(end - PAGE));
    CHECK_EQ(leaf_of(TZ_ANS_BASE - PAGE), (TZ_ANS_BASE - PAGE) | (below & ~(TABLE_ADDR | DESC_MASK)) | 3);
    CHECK_EQ(leaf_of(end), end | (above & ~(TABLE_ADDR | DESC_MASK)) | 3);
    /* whole blocks inside lose their descriptor and take no table: the first, the one of the captured address, the last */
    CHECK_EQ(*block_of(0x10bd9c00000ULL), 0);
    CHECK_EQ(*block_of(TZ_HIT), 0);
    CHECK_EQ(*block_of(0x10bff000000ULL), 0);
    /* the blocks next to the edge blocks are untouched */
    CHECK_EQ(*block_of(TZ_ANS_BASE - (1 << 21)), below);
    CHECK_EQ(*block_of(end + (1 << 21)), above);
    /* nothing of the range translates */
    for (u64 ipa = TZ_ANS_BASE; ipa < end; ipa += 0x7f000)
        CHECK(!el2_s2_ipa_mapped(&s, ipa));
    CHECK(el2_s2_ipa_mapped(&s, TZ_ANS_BASE - PAGE));
    CHECK(el2_s2_ipa_mapped(&s, end));
}

TEST(unmap_range_is_idempotent_and_takes_split_and_unmapped_blocks_as_they_are) {
    u32 mapped = 0;

    init();
    /* a page of a block inside the range is execute-never (split), another block is unmapped already */
    CHECK(el2_s2_set_xn(&s, TZ_R4_BASE + (4 << 21), true));
    CHECK(el2_s2_unmap(&s, 0x10bc9000000ULL, 1 << 21));
    CHECK_EQ(el2_s2_unmap_range(&s, TZ_R4_BASE, TZ_R4_SIZE), (int)(TZ_R4_SIZE >> 12) - 512);
    CHECK_EQ(s.pool_used, 3); /* the split block's table and the two edges */
    for (u64 ipa = TZ_R4_BASE; ipa < TZ_R4_BASE + TZ_R4_SIZE; ipa += PAGE)
        mapped += el2_s2_ipa_mapped(&s, ipa);
    CHECK_EQ(mapped, 0);
    CHECK(el2_s2_ipa_mapped(&s, TZ_R4_BASE - PAGE));
    CHECK(el2_s2_ipa_mapped(&s, TZ_R4_BASE + TZ_R4_SIZE));
    CHECK_EQ(el2_s2_unmap_range(&s, TZ_R4_BASE, TZ_R4_SIZE), 0);
    CHECK_EQ(s.pool_used, 3);
}

TEST(unmap_range_inside_one_block_and_on_block_boundaries) {
    init();
    /* three pages in the middle of a block */
    CHECK_EQ(el2_s2_unmap_range(&s, DRAM + 0x5000, 0x3000), 3);
    CHECK_EQ(s.pool_used, 1);
    CHECK(!unmapped_page(DRAM + 0x4000));
    CHECK(unmapped_page(DRAM + 0x5000));
    CHECK(unmapped_page(DRAM + 0x7000));
    CHECK(!unmapped_page(DRAM + 0x8000));
    /* exactly two blocks: no table */
    CHECK_EQ(el2_s2_unmap_range(&s, NC_RANGE, NC_SIZE), (int)(NC_SIZE >> 12));
    CHECK_EQ(s.pool_used, 1);
    CHECK_EQ(*block_of(NC_RANGE), 0);
    CHECK_EQ(*block_of(NC_RANGE + (1 << 21)), 0);
}

TEST(unmap_range_refuses_unaligned_empty_and_outside_dram_and_reports_an_empty_pool) {
    init();
    CHECK_EQ(el2_s2_unmap_range(&s, TZ_ANS_BASE + 0x800, TZ_ANS_SIZE), -1);
    CHECK_EQ(el2_s2_unmap_range(&s, TZ_ANS_BASE, TZ_ANS_SIZE - 0x800), -1);
    CHECK_EQ(el2_s2_unmap_range(&s, TZ_ANS_BASE, 0), -1);
    CHECK_EQ(el2_s2_unmap_range(&s, 0x41dcc0000ULL, 0x4000), -1); /* below DRAM: el2_s2_unmap_page's */
    CHECK_EQ(el2_s2_unmap_range(&s, EL2_S2_DRAM_END - 0x4000, 0x8000), -1);
    CHECK_EQ(el2_s2_unmap_range(&s, EL2_S2_DRAM_END - 0x4000, ~0ULL & ~0xfffULL), -1);
    CHECK_EQ(*block_of(TZ_ANS_BASE) & DESC_MASK, 1);
    CHECK_EQ(s.pool_used, 0);
    /* no table left for the first edge block: nothing is unmapped */
    s.pool_used = EL2_S2_POOL_TABLES;
    CHECK_EQ(el2_s2_unmap_range(&s, TZ_ANS_BASE, TZ_ANS_SIZE), -1);
    CHECK_EQ(*block_of(TZ_ANS_BASE) & DESC_MASK, 1);
}

#define ESR_DABORT_TRANS_L3 ((0x24ULL << 26) | (1ULL << 25) | 0x07)
#define ESR_DABORT_PERM_L3  ((0x24ULL << 26) | (1ULL << 25) | 0x0f)
#define ESR_IABORT_TRANS_L3 ((0x20ULL << 26) | (1ULL << 25) | 0x07)

TEST(s2_classify_hole) {
    u64 hole = 0x41dcc0000ULL, ok = 0x41dcc1000ULL + 0x100000ULL, gic = 0x1F000000000ULL + 0x10000;

    init();
    CHECK_EQ(el2_s2_unmap_page(&s, hole), 1);
    CHECK_EQ(el2_s2_classify_at(&s, ESR_DABORT_TRANS_L3, HPFAR(hole), hole + 0x18, 0), EL2_S2_ABORT_HOLE);
    /* a mapped device page of the same split block and of another block, the vGIC window above DRAM: not a hole */
    CHECK_EQ(el2_s2_classify_at(&s, ESR_DABORT_TRANS_L3, HPFAR(hole + PAGE), hole + PAGE, 0), EL2_S2_OTHER);
    CHECK_EQ(el2_s2_classify_at(&s, ESR_DABORT_TRANS_L3, HPFAR(ok), ok, 0), EL2_S2_OTHER);
    CHECK_EQ(el2_s2_classify_at(&s, ESR_DABORT_TRANS_L3, HPFAR(gic), gic, 0), EL2_S2_OTHER);
    CHECK(!(el2_s2_classify_at(&s, ESR_DABORT_TRANS_L3, HPFAR(DRAM + 0x1000), DRAM + 0x1000, 0) == EL2_S2_ABORT_HOLE));
    /* only a translation fault of a data access is a touch of the hole */
    CHECK_EQ(el2_s2_classify_at(&s, ESR_DABORT_PERM_L3, HPFAR(hole), hole, 0), EL2_S2_OTHER);
    CHECK_EQ(el2_s2_classify_at(&s, ESR_IABORT_TRANS_L3, HPFAR(hole), hole, 0), EL2_S2_OTHER);
    /* the execute-never vector classes still answer where they did */
    CHECK_EQ(el2_s2_classify_at(&s, ESR_IABORT_PERM_L3, HPFAR(DRAM + 0x1000), DRAM + 0x1000, DRAM + 0x1000), EL2_S2_SYNC_VECTOR);
}

/* Device memory (every IPA below DRAM) is execute-never in the guest's stage 2 as built, after the FWB recode and in the pages of a
 * block that was split to take a hole out. The guest's executable RAM is not touched by any of this. */
TEST(device_stage2_is_execute_never_built_recoded_and_split) {
    u64 hole = 0x41dcc0000ULL;

    init();
    for (u64 i = 0; i < DRAM >> 30; i++)
        for (u64 j = 0; j < EL2_S2_TABLE_ENTRIES; j++) {
            CHECK_EQ(s.l2[i][j] & DESC_MASK, 1);
            CHECK(s.l2[i][j] & XN);
        }
    CHECK(el2_s2_force_wb(&s, SHADOW, SHADOW_SIZE));
    for (u64 i = 0; i < DRAM >> 30; i++)
        for (u64 j = 0; j < EL2_S2_TABLE_ENTRIES; j++)
            CHECK(s.l2[i][j] & XN);
    CHECK_EQ(el2_s2_unmap_page(&s, hole), 1);
    {
        u64 e = s.l2[hole >> 30][(hole >> 21) & (EL2_S2_TABLE_ENTRIES - 1)];
        u64 *l3 = table(e);

        CHECK_EQ(e & DESC_MASK, 3); /* the block is a table now */
        CHECK_EQ(l3[(hole >> 12) & (EL2_S2_TABLE_ENTRIES - 1)], 0);
        for (u64 k = 0; k < EL2_S2_TABLE_ENTRIES; k++)
            if (k != ((hole >> 12) & (EL2_S2_TABLE_ENTRIES - 1)))
                CHECK(l3[k] & XN);
    }
    /* and DRAM is the guest's own executable memory */
    CHECK_EQ(s.l2[DRAM >> 30][0] & XN, 0);
}

/* region-id-15 (a display/DCP DART TrustZone page between the DCP segment and the framebuffer) and its 16-page guard band; hardware run
 * carveout-probe-1..4: an unreadable page, and an asynchronous error from reads 4 to 14 pages below it. All the TZ ranges of the M5 Pro together. */
#define TZ_R15_BASE 0x10bd15f0000ULL
#define TZ_R15_SIZE 0x4000ULL
#define TZ_BAND_BASE (TZ_R15_BASE - 16 * 0x4000ULL)
#define TZ_BAND_SIZE (16 * 0x4000ULL)

TEST(unmap_range_takes_the_display_tz_page_and_its_guard_band_and_nothing_next_to_them) {
    u64 fb = TZ_R15_BASE + TZ_R15_SIZE;

    init();
    CHECK_EQ(el2_s2_unmap_range(&s, TZ_ANS_BASE, TZ_ANS_SIZE), (int)(TZ_ANS_SIZE >> 12));
    CHECK_EQ(el2_s2_unmap_range(&s, TZ_R4_BASE, TZ_R4_SIZE), (int)(TZ_R4_SIZE >> 12));
    CHECK_EQ(el2_s2_unmap_range(&s, TZ_R15_BASE, TZ_R15_SIZE), 4);                 /* "tz-s2: unmap 0x10bd15f0000 size 0x4000, 4 pages" */
    CHECK_EQ(el2_s2_unmap_range(&s, TZ_BAND_BASE, TZ_BAND_SIZE), 64);              /* the band: 16 pages of 16 KiB */
    CHECK(s.pool_used <= 8); /* four unaligned edges of the first two, one block for the last two */
    for (u64 ipa = TZ_BAND_BASE; ipa < fb; ipa += 0x1000)
        CHECK(!el2_s2_ipa_mapped(&s, ipa));
    CHECK(el2_s2_ipa_mapped(&s, TZ_BAND_BASE - 0x1000)); /* the page below the band: the tables of id 124 keep what they had */
    CHECK(el2_s2_ipa_mapped(&s, fb));                    /* the first page of the framebuffer (id 14) is mapped */
    CHECK(el2_s2_ipa_mapped(&s, fb + 0x1000));
    /* the same again changes nothing */
    CHECK_EQ(el2_s2_unmap_range(&s, TZ_R15_BASE, TZ_R15_SIZE), 0);
}
