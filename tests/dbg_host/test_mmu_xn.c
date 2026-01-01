// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The EL2 map of DRAM is execute-never outside the image (EL2_DRAM_XN, mmu_pt.c). The tables are the firmware's own: mmu_pt.c is
 * built here with the memory functions of the host, and read back by a walker that knows nothing of it (the architecture's 16 KiB
 * and 4 KiB granule formats). The M5 Pro numbers: DRAM from 0x10000000000, the image inside the region-45 island. */
#include "dbg_test.h"
#include "mmu_pt.h"
#include <stdint.h>

bool mmu_host_16k = true;
u64 mmu_host_image_base;
uint64_t ram_base;

#define DRAM_BASE 0x10000000000ULL
#define DRAM_SIZE 0xc00000000ULL /* 48 GiB */
#define RAM_SIZE  0xbfffc0000ULL /* top of normal RAM, below the carveouts */

#define PXN       (1ULL << 53)
#define UXN       (1ULL << 54)
#define AP_RO     (1ULL << 7)
#define AP_EL0    (1ULL << 6)
#define VALID     1ULL
#define TYPE_PAGE 2ULL /* bit 1: table at L0..L2, page at L3 */

struct walk {
    int level; /* 0 when nothing maps the address */
    u64 desc;
    u64 pa;
};

/* The architecture's walk of the tables from mmu_pt_root(), written from the granule formats, not from mmu_pt.c. */
static struct walk walk(u64 va)
{
    struct walk w = {0, 0, 0};
    u64 *t = mmu_pt_root();
    int shift[4], bits[4], levels;

    if (mmu_host_16k) { /* L0 1 bit (47), L1 11 (46:36), L2 11 (35:25), L3 11 (24:14) */
        shift[0] = 47; bits[0] = 1; shift[1] = 36; bits[1] = 11; shift[2] = 25; bits[2] = 11; shift[3] = 14; bits[3] = 11;
    } else { /* 4 KiB: 9 bits each, 39, 30, 21, 12 */
        shift[0] = 39; bits[0] = 9; shift[1] = 30; bits[1] = 9; shift[2] = 21; bits[2] = 9; shift[3] = 12; bits[3] = 9;
    }
    levels = 4;
    for (int l = 0; l < levels; l++) {
        u64 d = t[(va >> shift[l]) & ((1ULL << bits[l]) - 1)];

        if (!(d & VALID))
            return w;
        if (l == 3 || !(d & TYPE_PAGE)) { /* a page at L3, a block above */
            w.level = l;
            w.desc = d;
            w.pa = (d & 0x0000fffffffff000ULL & ~((1ULL << shift[l]) - 1)) | (va & ((1ULL << shift[l]) - 1));
            return w;
        }
        t = (u64 *)(uintptr_t)(d & 0x0000fffffffff000ULL);
    }
    return w;
}

static bool xn(struct walk w)
{
    return (w.desc & PXN) && (w.desc & UXN);
}

static bool exec_at_el2(struct walk w) /* EL2 as VHE host (PXN) or as plain EL2 (bit 54 is XN there) */
{
    return w.level && !(w.desc & PXN) && !(w.desc & UXN);
}

static void build(u64 text_lo, u64 text_hi, bool xn_on)
{
    mmu_host_image_base = text_lo;
    ram_base = DRAM_BASE;
    mmu_pt_init();
    CHECK(mmu_pt_map_dram(DRAM_BASE, DRAM_SIZE, xn_on) >= 0);
    CHECK(mmu_pt_map_text(text_lo, text_hi) >= 0);
}

/* The image of this machine: 0x10004004000, 1.5 MiB, inside one 32 MiB block. */
#define TEXT_LO 0x10004004000ULL
#define TEXT_HI 0x10004184000ULL

TEST(dram_outside_the_image_is_execute_never) {
    u64 probes[] = {DRAM_BASE, 0x10007a00000ULL, 0x10110000000ULL, 0x10bc8aa8000ULL, 0x10bd9a60000ULL, 0x10bff260000ULL,
                    DRAM_BASE + DRAM_SIZE - 0x4000, TEXT_LO - 0x4000, TEXT_HI, TEXT_HI + 0x4000, 0x10005000000ULL};

    build(TEXT_LO, TEXT_HI, true);
    for (unsigned i = 0; i < sizeof probes / sizeof probes[0]; i++) {
        struct walk w = walk(probes[i]);

        CHECK(w.level != 0);
        CHECK(xn(w));
        CHECK(!exec_at_el2(w));
        CHECK(!(w.desc & AP_RO)); /* data stays writable */
        CHECK_EQ(w.pa, probes[i]);
        CHECK_EQ(w.desc & 0x1c, 0); /* MAIR index 0: Normal */
    }
}

TEST(the_image_is_read_only_and_executable_at_its_own_address) {
    build(TEXT_LO, TEXT_HI, true);
    for (u64 a = TEXT_LO; a < TEXT_HI; a += 0x4000) {
        struct walk w = walk(a);

        CHECK_EQ(w.level, 3);
        CHECK(exec_at_el2(w));
        CHECK(w.desc & AP_RO);
        CHECK_EQ(w.pa, a);
    }
}

TEST(an_image_inside_a_block_splits_it_at_the_page) {
    build(TEXT_LO, TEXT_HI, true);
    CHECK_EQ(walk(TEXT_LO - 0x4000).level, 3);
    CHECK(xn(walk(TEXT_LO - 0x4000)));
    CHECK(exec_at_el2(walk(TEXT_LO)));
    CHECK(exec_at_el2(walk(TEXT_HI - 0x4000)));
    CHECK(xn(walk(TEXT_HI)));
    CHECK_EQ(walk(TEXT_HI).level, 3);
    /* the rest of the DRAM is still blocks */
    CHECK_EQ(walk(0x10010000000ULL).level, 2);
}

TEST(an_image_across_two_blocks_and_a_whole_one_in_between) {
    /* 0x10001ff8000 .. 0x10006008000: the block of the first page, 2 whole 32 MiB blocks, the block of the last */
    u64 lo = 0x10001ff8000ULL, hi = 0x10006008000ULL;

    build(lo, hi, true);
    CHECK(xn(walk(lo - 0x4000)));
    CHECK(exec_at_el2(walk(lo)));
    CHECK(exec_at_el2(walk(0x10002000000ULL))); /* a whole block of the image */
    CHECK_EQ(walk(0x10002000000ULL).level, 2);
    CHECK(exec_at_el2(walk(0x10005ff8000ULL)));
    CHECK(exec_at_el2(walk(hi - 0x4000)));
    CHECK(xn(walk(hi)));
    CHECK(xn(walk(hi + 0x1ffc000))); /* the rest of that last block */
    CHECK(xn(walk(0x10000000000ULL)));
}

TEST(without_the_switch_dram_is_rwx_as_before) {
    build(TEXT_LO, TEXT_HI, false);
    struct walk w = walk(0x10bc8aa8000ULL);

    CHECK(exec_at_el2(w));
    CHECK(!(w.desc & AP_RO));
    CHECK_EQ(w.desc & (PXN | UXN), 0);
    CHECK(exec_at_el2(walk(TEXT_LO)));
}

TEST(a_removed_carveout_stays_unmapped_when_the_image_follows) {
    build(TEXT_LO, TEXT_HI, true);
    mmu_pt_add(0x10bd9a60000ULL, 0x10bd9a60000ULL, 0x4000, MAIR_IDX_NORMAL, PERM_RW); /* a page to take out again */
    CHECK_EQ(mmu_map(0x10bd9a60000ULL, 0, 0x4000), 0);
    CHECK_EQ(walk(0x10bd9a60000ULL).level, 0);
    CHECK(xn(walk(0x10bd9a64000ULL)));
}

TEST(the_ram_views_only_the_rx_one_is_executable_for_el2) {
    build(TEXT_LO, TEXT_HI, true);
    CHECK(mmu_pt_map_ram_views(DRAM_BASE, RAM_SIZE, true, 0, 0) >= 0);
    struct walk rwx = walk(DRAM_BASE | REGION_RWX_EL0 | 0x7a00000), rw = walk(DRAM_BASE | REGION_RW_EL0 | 0x7a00000),
                rx = walk(DRAM_BASE | REGION_RX_EL1 | 0x7a00000);

    CHECK_EQ(rwx.pa, 0x10007a00000ULL);
    CHECK(rwx.desc & PXN);           /* EL2 does not run in it */
    CHECK_EQ(rwx.desc & UXN, 0);     /* EL0 does */
    CHECK(rwx.desc & AP_EL0);
    CHECK(!(rwx.desc & AP_RO));
    CHECK(xn(rw));
    CHECK(exec_at_el2(rx));          /* the side-loading window */
    CHECK(rx.desc & AP_RO);
    CHECK_EQ(rx.pa, 0x10007a00000ULL);
    /* nothing of the views covers what lies above the top of normal RAM */
    CHECK_EQ(walk(DRAM_BASE | REGION_RX_EL1 | (RAM_SIZE + 0x4000)).level, 0);
}

TEST(the_ram_views_without_the_switch_are_as_before) {
    build(TEXT_LO, TEXT_HI, false);
    CHECK(mmu_pt_map_ram_views(DRAM_BASE, RAM_SIZE, false, 0, 0) >= 0);
    struct walk rwx = walk(DRAM_BASE | REGION_RWX_EL0 | 0x7a00000);

    CHECK_EQ(rwx.desc & (PXN | UXN), 0);
}

TEST(host_code_in_ram_is_called_through_the_rx_view) {
    u64 heap = 0x10007b00000ULL, text = TEXT_LO + 0x1000;

    CHECK_EQ(mmu_pt_exec_addr(heap, DRAM_BASE, RAM_SIZE, TEXT_LO, TEXT_HI, true, true, 0, 0), heap | REGION_RX_EL1);
    CHECK_EQ(mmu_pt_exec_addr(heap, DRAM_BASE, RAM_SIZE, TEXT_LO, TEXT_HI, false, true, 0, 0), heap);
    CHECK_EQ(mmu_pt_exec_addr(text, DRAM_BASE, RAM_SIZE, TEXT_LO, TEXT_HI, true, true, 0, 0), text); /* the image runs where it is */
    CHECK_EQ(mmu_pt_exec_addr(heap | REGION_RX_EL1, DRAM_BASE, RAM_SIZE, TEXT_LO, TEXT_HI, true, true, 0, 0), heap | REGION_RX_EL1);
    CHECK_EQ(mmu_pt_exec_addr(0x2000, DRAM_BASE, RAM_SIZE, TEXT_LO, TEXT_HI, true, true, 0, 0), 0x2000); /* not RAM */
    /* above the top of normal RAM there is no view: left alone, the call faults there instead of running anything */
    CHECK_EQ(mmu_pt_exec_addr(DRAM_BASE + RAM_SIZE, DRAM_BASE, RAM_SIZE, TEXT_LO, TEXT_HI, true, true, 0, 0), DRAM_BASE + RAM_SIZE);
    /* the mapping really has that view */
    build(TEXT_LO, TEXT_HI, true);
    CHECK(mmu_pt_map_ram_views(DRAM_BASE, RAM_SIZE, true, 0, 0) >= 0);
    CHECK(exec_at_el2(walk(mmu_pt_exec_addr(heap, DRAM_BASE, RAM_SIZE, TEXT_LO, TEXT_HI, true, true, 0, 0))));
}

TEST(device_and_data_permissions_are_execute_never) {
    /* memory.c maps MMIO, the pmap ranges, the framebuffer and smp_shared with these (check_el2_xn.sh holds the call sites to them) */
    CHECK(((PERM_RW_EL0) & (PXN | UXN)) == (PXN | UXN));
    CHECK(((PERM_RW) & (PXN | UXN)) == (PXN | UXN));
    CHECK(((PERM_RO) & (PXN | UXN)) == (PXN | UXN));
    CHECK(((PERM_RO_EL0) & (PXN | UXN)) == (PXN | UXN));
    /* and they stay executable-free through the builder */
    mmu_host_image_base = TEXT_LO;
    ram_base = DRAM_BASE;
    mmu_pt_init();
    CHECK(mmu_pt_add(0x2000000000ULL, 0x2000000000ULL, 0x400000, MAIR_IDX_DEVICE_nGnRnE, PERM_RW_EL0) >= 0);
    CHECK(xn(walk(0x2000000000ULL)));
    CHECK(xn(walk(0x2000200000ULL)));
    CHECK_EQ(walk(0x2000000000ULL).desc & 0x1c, MAIR_IDX_DEVICE_nGnRnE << 2);
}

TEST(four_kib_granule_gives_the_same_result) {
    mmu_host_16k = false;
    build(0x10004004000ULL, 0x10004184000ULL, true);
    CHECK(xn(walk(DRAM_BASE)));
    CHECK(xn(walk(0x10bc8aa8000ULL)));
    CHECK(xn(walk(0x10004003000ULL)));
    CHECK(exec_at_el2(walk(0x10004004000ULL)));
    CHECK(exec_at_el2(walk(0x10004183000ULL)));
    CHECK(xn(walk(0x10004184000ULL)));
    mmu_host_16k = true;
}

/* ---- I-a: a carve-out below the top of normal RAM leaves the identity map and all three views ---- */
static u64 co_base, co_size;

static void unmap_one(void)
{
    CHECK_EQ(mmu_pt_rm_carveout(co_base, co_size), 0);
}

static void build_all(bool xn_on, void (*carveouts)(void))
{
    mmu_host_image_base = TEXT_LO;
    ram_base = DRAM_BASE;
    mmu_pt_init();
    CHECK(mmu_pt_build_ram(DRAM_BASE, DRAM_SIZE, RAM_SIZE, TEXT_LO, TEXT_HI, xn_on, 0, 0, carveouts) >= 0);
}

static void check_gone(u64 pa, u64 size)
{
    for (u64 a = pa; a < pa + size; a += 0x4000) {
        CHECK_EQ(walk(a).level, 0);
        CHECK_EQ(walk(DRAM_BASE | REGION_RWX_EL0 | (a - DRAM_BASE)).level, 0);
        CHECK_EQ(walk(DRAM_BASE | REGION_RW_EL0 | (a - DRAM_BASE)).level, 0);
        CHECK_EQ(walk(DRAM_BASE | REGION_RX_EL1 | (a - DRAM_BASE)).level, 0);
    }
}

TEST(a_carveout_below_the_top_of_normal_ram_is_gone_from_the_identity_map_and_all_three_views) {
    co_base = 0x10b00004000ULL; /* inside normal RAM (top 0x10bc89f8000), unaligned to a 32 MiB block both sides */
    co_size = 0x40000;
    build_all(true, unmap_one);
    check_gone(co_base, co_size);
    /* the neighbours keep what they had: identity XN, the views as built */
    CHECK(xn(walk(co_base - 0x4000)));
    CHECK(xn(walk(co_base + co_size)));
    CHECK(exec_at_el2(walk(DRAM_BASE | REGION_RX_EL1 | (co_base + co_size - DRAM_BASE))));
    CHECK(exec_at_el2(walk(DRAM_BASE | REGION_RX_EL1 | (co_base - 0x4000 - DRAM_BASE))));
    /* the same with the switch off, and a range above the top (no view exists there) */
    build_all(false, unmap_one);
    check_gone(co_base, co_size);
    co_base = 0x10bd9a60000ULL;
    co_size = 0x200000;
    build_all(true, unmap_one);
    check_gone(co_base, co_size);
}

static void unmap_before_views(void)
{
}

TEST(a_carveout_removed_before_the_views_would_come_back_through_them) {
    /* the old order, built by hand: this is what mmu_pt_build_ram must not do */
    co_base = 0x10b00004000ULL;
    co_size = 0x40000;
    mmu_host_image_base = TEXT_LO;
    ram_base = DRAM_BASE;
    mmu_pt_init();
    CHECK(mmu_pt_map_dram(DRAM_BASE, DRAM_SIZE, true) >= 0);
    unmap_one();
    CHECK(mmu_pt_map_text(TEXT_LO, TEXT_HI) >= 0);
    CHECK(mmu_pt_map_ram_views(DRAM_BASE, RAM_SIZE, true, 0, 0) >= 0);
    CHECK_EQ(walk(co_base).level, 0);
    CHECK(walk(DRAM_BASE | REGION_RX_EL1 | (co_base - DRAM_BASE)).level != 0); /* executable and readable again */
    (void)unmap_before_views;
}

TEST(exec_addr_is_identity_while_the_mmu_is_off) {
    u64 heap = 0x10007b00000ULL;

    CHECK_EQ(mmu_pt_exec_addr(heap, DRAM_BASE, RAM_SIZE, TEXT_LO, TEXT_HI, true, true, 0, 0), heap | REGION_RX_EL1);
    CHECK_EQ(mmu_pt_exec_addr(heap, DRAM_BASE, RAM_SIZE, TEXT_LO, TEXT_HI, true, false, 0, 0), heap);
    CHECK_EQ(mmu_pt_exec_addr(heap, DRAM_BASE, RAM_SIZE, TEXT_LO, TEXT_HI, false, false, 0, 0), heap);
}

/* ---- the executable pool: the RX_EL1 view covers a pool, not all of normal RAM ---- */
#define POOL_LO   0x10007c00000ULL
#define POOL_SIZE 0x1000000ULL

TEST(with_a_pool_only_the_pool_has_an_executable_view) {
    mmu_host_image_base = TEXT_LO;
    ram_base = DRAM_BASE;
    mmu_pt_init();
    CHECK(mmu_pt_build_ram(DRAM_BASE, DRAM_SIZE, RAM_SIZE, TEXT_LO, TEXT_HI, true, POOL_LO, POOL_SIZE, NULL) >= 0);
    for (u64 a = POOL_LO; a < POOL_LO + POOL_SIZE; a += 0x100000) {
        struct walk w = walk(DRAM_BASE | REGION_RX_EL1 | (a - DRAM_BASE));

        CHECK(exec_at_el2(w));
        CHECK(w.desc & AP_RO);
        CHECK_EQ(w.pa, a);
    }
    /* just outside the pool, in the heap below and above it, in the guest window, the FD, the image's neighbours: no executable view at all */
    u64 outside[] = {POOL_LO - 0x4000, POOL_LO + POOL_SIZE, DRAM_BASE, 0x10200000000ULL, 0x10110000000ULL, TEXT_LO, 0x10bc89f0000ULL};
    for (unsigned i = 0; i < sizeof outside / sizeof outside[0]; i++)
        CHECK_EQ(walk(DRAM_BASE | REGION_RX_EL1 | (outside[i] - DRAM_BASE)).level, 0);
    /* the other two views and the identity map are as without a pool */
    CHECK(xn(walk(DRAM_BASE | REGION_RW_EL0 | (0x10200000000ULL - DRAM_BASE))));
    CHECK((walk(DRAM_BASE | REGION_RWX_EL0 | (0x10200000000ULL - DRAM_BASE)).desc & PXN) != 0);
    CHECK(xn(walk(POOL_LO)));
    CHECK(!(walk(POOL_LO).desc & AP_RO));
    /* a carve-out inside the pool's neighbourhood leaves all views */
    co_base = POOL_LO + 0x400000;
    co_size = 0x8000;
    mmu_pt_init();
    CHECK(mmu_pt_build_ram(DRAM_BASE, DRAM_SIZE, RAM_SIZE, TEXT_LO, TEXT_HI, true, POOL_LO, POOL_SIZE, unmap_one) >= 0);
    check_gone(co_base, co_size);
}

TEST(without_a_pool_or_without_xn_the_view_covers_all_of_normal_ram_as_before) {
    mmu_host_image_base = TEXT_LO;
    ram_base = DRAM_BASE;
    mmu_pt_init();
    CHECK(mmu_pt_build_ram(DRAM_BASE, DRAM_SIZE, RAM_SIZE, TEXT_LO, TEXT_HI, true, 0, 0, NULL) >= 0);
    CHECK(exec_at_el2(walk(DRAM_BASE | REGION_RX_EL1 | (0x10200000000ULL - DRAM_BASE))));
    mmu_pt_init();
    CHECK(mmu_pt_build_ram(DRAM_BASE, DRAM_SIZE, RAM_SIZE, TEXT_LO, TEXT_HI, false, POOL_LO, POOL_SIZE, NULL) >= 0);
    CHECK(exec_at_el2(walk(DRAM_BASE | REGION_RX_EL1 | (0x10200000000ULL - DRAM_BASE)))); /* xn off: the old tables, the pool is not used */
}

TEST(exec_addr_with_a_pool_translates_only_pool_addresses) {
    u64 in_pool = POOL_LO + 0x1234, heap = 0x10007b00000ULL;

    CHECK_EQ(mmu_pt_exec_addr(in_pool, DRAM_BASE, RAM_SIZE, TEXT_LO, TEXT_HI, true, true, POOL_LO, POOL_SIZE), in_pool | REGION_RX_EL1);
    CHECK_EQ(mmu_pt_exec_addr(POOL_LO, DRAM_BASE, RAM_SIZE, TEXT_LO, TEXT_HI, true, true, POOL_LO, POOL_SIZE), POOL_LO | REGION_RX_EL1);
    CHECK_EQ(mmu_pt_exec_addr(POOL_LO + POOL_SIZE - 4, DRAM_BASE, RAM_SIZE, TEXT_LO, TEXT_HI, true, true, POOL_LO, POOL_SIZE),
             (POOL_LO + POOL_SIZE - 4) | REGION_RX_EL1);
    CHECK_EQ(mmu_pt_exec_addr(POOL_LO + POOL_SIZE, DRAM_BASE, RAM_SIZE, TEXT_LO, TEXT_HI, true, true, POOL_LO, POOL_SIZE), POOL_LO + POOL_SIZE);
    CHECK_EQ(mmu_pt_exec_addr(heap, DRAM_BASE, RAM_SIZE, TEXT_LO, TEXT_HI, true, true, POOL_LO, POOL_SIZE), heap); /* faults, as it should */
    CHECK_EQ(mmu_pt_exec_addr(in_pool, DRAM_BASE, RAM_SIZE, TEXT_LO, TEXT_HI, true, false, POOL_LO, POOL_SIZE), in_pool); /* MMU off */
    CHECK_EQ(mmu_pt_exec_addr(in_pool | REGION_RX_EL1, DRAM_BASE, RAM_SIZE, TEXT_LO, TEXT_HI, true, true, POOL_LO, POOL_SIZE), in_pool | REGION_RX_EL1);
    CHECK_EQ(mmu_pt_exec_addr(TEXT_LO + 0x100, DRAM_BASE, RAM_SIZE, TEXT_LO, TEXT_HI, true, true, POOL_LO, POOL_SIZE), TEXT_LO + 0x100);
}

/* `call` of an address the pool and the image do not cover is an EL2 instruction abort under a pool: it is refused before the jump (dbg_main.c DBG_CMD_CALL) */
TEST(call_is_refused_outside_the_pool_and_the_image) {
    u64 heap = 0x10007b00000ULL;

    /* inside the pool, by identity or by the view address, 4-aligned, the first instruction fits */
    CHECK(mmu_pt_call_ok(POOL_LO, TEXT_LO, TEXT_HI, true, true, POOL_LO, POOL_SIZE));
    CHECK(mmu_pt_call_ok(POOL_LO | REGION_RX_EL1, TEXT_LO, TEXT_HI, true, true, POOL_LO, POOL_SIZE));
    CHECK(mmu_pt_call_ok(POOL_LO + POOL_SIZE - 4, TEXT_LO, TEXT_HI, true, true, POOL_LO, POOL_SIZE));
    CHECK(mmu_pt_call_ok((POOL_LO + POOL_SIZE - 4) | REGION_RX_EL1, TEXT_LO, TEXT_HI, true, true, POOL_LO, POOL_SIZE));
    /* the image runs where it is */
    CHECK(mmu_pt_call_ok(TEXT_LO + 0x100, TEXT_LO, TEXT_HI, true, true, POOL_LO, POOL_SIZE));
    /* one past the pool, the heap, an unaligned or a non-RAM target: refused */
    CHECK(!mmu_pt_call_ok(POOL_LO + POOL_SIZE, TEXT_LO, TEXT_HI, true, true, POOL_LO, POOL_SIZE));
    CHECK(!mmu_pt_call_ok((POOL_LO + POOL_SIZE) | REGION_RX_EL1, TEXT_LO, TEXT_HI, true, true, POOL_LO, POOL_SIZE));
    CHECK(!mmu_pt_call_ok(POOL_LO - 4, TEXT_LO, TEXT_HI, true, true, POOL_LO, POOL_SIZE));
    CHECK(!mmu_pt_call_ok(heap, TEXT_LO, TEXT_HI, true, true, POOL_LO, POOL_SIZE));
    CHECK(!mmu_pt_call_ok(heap | REGION_RX_EL1, TEXT_LO, TEXT_HI, true, true, POOL_LO, POOL_SIZE));
    CHECK(!mmu_pt_call_ok(POOL_LO + 2, TEXT_LO, TEXT_HI, true, true, POOL_LO, POOL_SIZE));
    CHECK(!mmu_pt_call_ok(0x2000, TEXT_LO, TEXT_HI, true, true, POOL_LO, POOL_SIZE));
    CHECK(!mmu_pt_call_ok(TEXT_HI, TEXT_LO, TEXT_HI, true, true, POOL_LO, POOL_SIZE));
    /* no pool, XN off or the MMU off: nothing changes (the whole of RAM has a view, or everything executes) */
    CHECK(mmu_pt_call_ok(heap, TEXT_LO, TEXT_HI, true, true, 0, 0));
    CHECK(mmu_pt_call_ok(heap, TEXT_LO, TEXT_HI, false, true, POOL_LO, POOL_SIZE));
    CHECK(mmu_pt_call_ok(heap, TEXT_LO, TEXT_HI, true, false, POOL_LO, POOL_SIZE));
}

/* mmu_exec_prepare is given the pool's identity address or its RX_EL1 view address (docs/debug-channel.md: `call` takes either): both are the same pool */
TEST(pool_ident_maps_the_view_address_back_to_the_pool) {
    CHECK_EQ(mmu_pt_pool_ident(POOL_LO + 0x1234, POOL_LO, POOL_SIZE), POOL_LO + 0x1234);
    CHECK_EQ(mmu_pt_pool_ident((POOL_LO + 0x1234) | REGION_RX_EL1, POOL_LO, POOL_SIZE), POOL_LO + 0x1234);
    CHECK_EQ(mmu_pt_pool_ident(POOL_LO | REGION_RX_EL1, POOL_LO, POOL_SIZE), POOL_LO);
    /* not the pool: returned as given */
    CHECK_EQ(mmu_pt_pool_ident(POOL_LO + POOL_SIZE, POOL_LO, POOL_SIZE), POOL_LO + POOL_SIZE);
    CHECK_EQ(mmu_pt_pool_ident((POOL_LO + POOL_SIZE) | REGION_RX_EL1, POOL_LO, POOL_SIZE), (POOL_LO + POOL_SIZE) | REGION_RX_EL1);
    CHECK_EQ(mmu_pt_pool_ident(POOL_LO | REGION_RW_EL0, POOL_LO, POOL_SIZE), POOL_LO | REGION_RW_EL0);
    CHECK_EQ(mmu_pt_pool_ident(POOL_LO, 0, 0), POOL_LO);
}

#define L3_RAM_END (DRAM_BASE + DRAM_SIZE)

/* ---- the 16 KiB-page zone: a secondary core cannot use a 32 MiB block that holds iBoot's SMP-RO pages ----
 * Hardware run tadfu-p1 (the installed object, window 0x10006b48000): the debug core, a secondary core, could write nothing of the sideload window
 * below 0x10008000000 and everything above it. The image sat at 0x100042e8000, so mmu_map's image rule gave 16 KiB pages up to 0x10006000000 and left the block
 * [0x10006000000, 0x10008000000) a 32 MiB block, and that block holds the SMP-RO pages (the BootArgs page and the three WFI pages that end at top_of_kernel_data). */
#define L2_SIZE 0x2000000ULL

static u64 level_of(u64 va)
{
    return (u64)walk(va).level;
}

/* the numbers of real boots: {image base, BootArgs page, top_of_kernel_data, the zone's end} */
TEST(l3_zone_end_is_the_32_mib_block_that_holds_the_smp_ro_pages_or_the_image) {
    ram_base = DRAM_BASE;
    /* tadfu-p1 (installed object a2830c6, derived from its window): the SMP-RO pages are in the block above the image's */
    CHECK_EQ(mmu_pt_l3_zone_end(L3_RAM_END, 0x100042e8000ULL, 0x10006080000ULL, 0x10006090000ULL), 0x10008000000ULL);
    /* sa-boot-6 (installed, fd4ad9e): the image's own block already holds them */
    CHECK_EQ(mmu_pt_l3_zone_end(L3_RAM_END, 0x1000612c000ULL, 0x10007ec4000ULL, 0x10007ed4000ULL), 0x10008000000ULL);
    /* sl-rate-20000 (chainloaded in place over m1n1 at 0x100052d4000): both in one block, as before */
    CHECK_EQ(mmu_pt_l3_zone_end(L3_RAM_END, 0x100052d4000ULL, 0x10005ecc000ULL, 0x10005edc000ULL), 0x10006000000ULL);
    /* sl-c34 (chainloaded over m1n1 at 0x10005f68000, the image crosses into the next block, the SMP-RO pages are in it) */
    CHECK_EQ(mmu_pt_l3_zone_end(L3_RAM_END, 0x10005f68000ULL, 0x10006b60000ULL, 0x10006b70000ULL), 0x10008000000ULL);
    /* top_of_kernel_data exactly on a block boundary: the pages are the last of the block below, which is then the zone's last */
    CHECK_EQ(mmu_pt_l3_zone_end(L3_RAM_END, 0x10005000000ULL, 0x10005ff0000ULL, 0x10006000000ULL), 0x10006000000ULL);
    /* the pages straddle the boundary (the BootArgs page below it, the WFI pages across it): the block above is in */
    CHECK_EQ(mmu_pt_l3_zone_end(L3_RAM_END, 0x10005000000ULL, 0x10005ffc000ULL, 0x1000600c000ULL), 0x10008000000ULL);
    /* the BootArgs page is not behind top_of_kernel_data's own value: the later of the two counts */
    CHECK_EQ(mmu_pt_l3_zone_end(L3_RAM_END, 0x10005000000ULL, 0x10007ff0000ULL, 0x10006000000ULL), 0x10008000000ULL);
    /* nothing known but the image (a host without boot arguments): the image's own block, as the old rule */
    CHECK_EQ(mmu_pt_l3_zone_end(L3_RAM_END, 0x100042e8000ULL, 0, 0), 0x10006000000ULL);
    CHECK_EQ(mmu_pt_l3_zone_end(L3_RAM_END, 0x10006000000ULL, 0, 0), 0x10006000000ULL);
    CHECK_EQ(mmu_pt_l3_zone_end(L3_RAM_END, 0x10006004000ULL, 0, 0), 0x10008000000ULL);
    /* boot arguments that are not DRAM addresses (a virtual address, a small number, one past DRAM) do not count: they cannot make all of DRAM pages */
    CHECK_EQ(mmu_pt_l3_zone_end(L3_RAM_END, 0x100042e8000ULL, 0xfffffe0010000000ULL, 0xfffffe0010100000ULL), 0x10006000000ULL);
    CHECK_EQ(mmu_pt_l3_zone_end(L3_RAM_END, 0x100042e8000ULL, 0x4000, 0x1000), 0x10006000000ULL);
    CHECK_EQ(mmu_pt_l3_zone_end(L3_RAM_END, 0x100042e8000ULL, L3_RAM_END, L3_RAM_END), 0x10006000000ULL);
    CHECK_EQ(mmu_pt_l3_zone_end(L3_RAM_END, 0x100042e8000ULL, 0x10006080000ULL, 0xfffffe0010100000ULL), 0x10006000000ULL + L2_SIZE); /* the BootArgs page alone: its pages end at 0x10006090000, in the block above the image's */
}

TEST(without_the_zone_the_block_with_the_smp_ro_pages_is_a_32_mib_block_the_bug_of_tadfu_p1) {
    mmu_host_image_base = 0x100042e8000ULL;
    ram_base = DRAM_BASE;
    mmu_pt_init(); /* the image's block only: the old rule */
    CHECK(mmu_pt_build_ram(DRAM_BASE, DRAM_SIZE, RAM_SIZE, 0x100042e8000ULL, 0x100042e8000ULL + 0x180000, true, 0, 0, NULL) >= 0);
    CHECK_EQ(level_of(0x10005ff8000ULL), 3);
    CHECK_EQ(level_of(0x10006084000ULL), 2); /* the SMP-RO pages: inside a block */
    CHECK_EQ(level_of(0x10006b48000ULL), 2); /* the window's first page */
    CHECK_EQ(level_of(0x10007ffc000ULL), 2);
}

TEST(with_the_zone_every_page_below_its_end_is_a_16_kib_page_and_the_blocks_above_stay_blocks) {
    u64 img = 0x100042e8000ULL, end = mmu_pt_l3_zone_end(L3_RAM_END, img, 0x10006080000ULL, 0x10006090000ULL);

    CHECK_EQ(end, 0x10008000000ULL);
    mmu_host_image_base = img;
    ram_base = DRAM_BASE;
    mmu_pt_init();
    mmu_pt_set_l3_zone(end);
    CHECK(mmu_pt_build_ram(DRAM_BASE, DRAM_SIZE, RAM_SIZE, img, img + 0x180000, true, 0, 0, NULL) >= 0);
    for (u64 a = DRAM_BASE; a < end; a += 0x4000) {
        struct walk w = walk(a);
        bool text = a >= img && a < img + 0x180000;

        if (w.level != 3 || xn(w) == text || exec_at_el2(w) != text || !!(w.desc & AP_RO) != text || w.pa != a) {
            CHECK_EQ(a, 0); /* the address that broke it */
            break;
        }
    }
    CHECK_EQ(level_of(0x10006084000ULL), 3); /* the SMP-RO pages */
    CHECK_EQ(level_of(0x10006b48000ULL), 3); /* the window's first page, tadfu-p1 */
    CHECK_EQ(level_of(0x10007ffc000ULL), 3);
    CHECK_EQ(level_of(end), 2);              /* the next block is a block again: the heap above does not pay for it */
    CHECK_EQ(level_of(end + 3 * L2_SIZE), 2);
    CHECK_EQ(level_of(0x10110000000ULL), 2);
    CHECK_EQ(level_of(0x10bc8aa8000ULL), 2);
    /* the rest of the DRAM is exactly as without the zone: execute-never, data writable */
    CHECK(xn(walk(end)));
    CHECK(!(walk(end).desc & AP_RO));
    CHECK_EQ(walk(end).pa, end);
}

TEST(a_zone_that_is_only_the_image_changes_nothing_of_the_old_tables) {
    u64 img = 0x100052d4000ULL, end = mmu_pt_l3_zone_end(L3_RAM_END, img, 0x10005ecc000ULL, 0x10005edc000ULL);

    CHECK_EQ(end, 0x10006000000ULL);
    mmu_host_image_base = img;
    ram_base = DRAM_BASE;
    mmu_pt_init();
    mmu_pt_set_l3_zone(end);
    CHECK(mmu_pt_build_ram(DRAM_BASE, DRAM_SIZE, RAM_SIZE, img, img + 0x180000, true, 0, 0, NULL) >= 0);
    CHECK_EQ(level_of(0x10005ecc000ULL), 3);
    CHECK_EQ(level_of(end), 2);
    CHECK_EQ(level_of(0x10006994000ULL), 2); /* sl-rate-20000's window: blocks, and it wrote */
    mmu_pt_init();                           /* a later init forgets the zone */
    mmu_host_image_base = img;
    CHECK(mmu_pt_build_ram(DRAM_BASE, DRAM_SIZE, RAM_SIZE, img, img + 0x180000, true, 0, 0, NULL) >= 0);
    CHECK_EQ(level_of(end), 2);
    CHECK_EQ(level_of(end - 0x4000), 3);
}

TEST(the_zone_holds_for_a_later_carveout_and_a_later_mapping_inside_it) {
    u64 img = 0x100042e8000ULL;

    mmu_host_image_base = img;
    ram_base = DRAM_BASE;
    mmu_pt_init();
    mmu_pt_set_l3_zone(0x10008000000ULL);
    CHECK(mmu_pt_build_ram(DRAM_BASE, DRAM_SIZE, RAM_SIZE, img, img + 0x180000, true, 0, 0, NULL) >= 0);
    /* a 64 MiB mapping that starts in the zone and runs out of it: the zone part stays pages, the rest becomes blocks */
    CHECK(mmu_pt_add(0x10004000000ULL, 0x10004000000ULL, 0x4000000, MAIR_IDX_NORMAL_NC, PERM_RW) >= 0);
    CHECK_EQ(level_of(0x10004000000ULL), 3);
    CHECK_EQ(level_of(0x10007ffc000ULL), 3);
    CHECK_EQ(level_of(0x10008000000ULL), 2);
    CHECK_EQ(level_of(0x10008000000ULL + 0x1ffc000), 2);
}
