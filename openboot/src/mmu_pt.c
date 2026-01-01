/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/*
 * The EL2 translation tables: the page-table builder of memory.c (unchanged, moved here so that a host test can build the very
 * same tables) and the policy that gives each kind of mapping its permissions. Nothing here touches a system register.
 */

#include "mmu_pt.h"

#ifdef DBG_HOST
#include "mmu_pt_host.h" /* is_16k, memalign, memset64, assert and MMU_IMAGE_BASE of a host test */
#else
#include "assert.h"
#include "malloc.h"
#include "string.h"
#include "utils.h"

#define MMU_IMAGE_BASE ((u64)_base)
#endif

#define PAGE_SIZE get_page_size()

#define VADDR_L3_INDEX_BITS (is_16k() ? 11 : 9)
#define VADDR_L2_INDEX_BITS (is_16k() ? 11 : 9)
#define VADDR_L1_INDEX_BITS (is_16k() ? 11 : 9)
#define VADDR_L0_INDEX_BITS (is_16k() ? 1 : 9)

#define VADDR_L3_OFFSET_BITS (is_16k() ? 14 : 12)
#define VADDR_L2_OFFSET_BITS (is_16k() ? 25 : 21)
#define VADDR_L1_OFFSET_BITS (is_16k() ? 36 : 30)
#define VADDR_L0_OFFSET_BITS (is_16k() ? 47 : 39)

#define VADDR_L1_ALIGN_MASK GENMASK(VADDR_L1_OFFSET_BITS - 1, VADDR_L2_OFFSET_BITS)
#define VADDR_L2_ALIGN_MASK GENMASK(VADDR_L2_OFFSET_BITS - 1, VADDR_L3_OFFSET_BITS)
#define PTE_TARGET_MASK     GENMASK(49, VADDR_L3_OFFSET_BITS)

#define ENTRIES_PER_L0_TABLE BIT(VADDR_L0_INDEX_BITS)
#define ENTRIES_PER_L1_TABLE BIT(VADDR_L1_INDEX_BITS)
#define ENTRIES_PER_L2_TABLE BIT(VADDR_L2_INDEX_BITS)
#define ENTRIES_PER_L3_TABLE BIT(VADDR_L3_INDEX_BITS)

#define IS_PTE(pte) ((pte) && pte & PTE_VALID)

#define L0_IS_TABLE(pte) (IS_PTE(pte) && FIELD_GET(PTE_TYPE, pte) == PTE_TABLE)
#define L1_IS_TABLE(pte) (IS_PTE(pte) && FIELD_GET(PTE_TYPE, pte) == PTE_TABLE)
#define L2_IS_TABLE(pte) (IS_PTE(pte) && FIELD_GET(PTE_TYPE, pte) == PTE_TABLE)

/*
 * openboot supports 4K and 16K paging. We prefer 16K paging whenever possible.
 *
 * On A7, A8, A8X, 4K paging is used, resulting in the following virtual address space:
 *
 * [L0 index]  [L1 index]  [L2 index]  [L3 index] [page offset]
 *   9 bits      9 bits      9 bits     9 bits      11 bits
 *
 * On all other platforms including all Apple Silicon Macs, 16K paging is used:
 *
 * [L0 index]  [L1 index]  [L2 index]  [L3 index] [page offset]
 *   1 bit       11 bits     11 bits     11 bits    14 bits
 */

static u64 *mmu_pt_L0;

/* The end of the DRAM range that is mapped with 16 KiB pages only, never with a 32 MiB block (mmu_map): 0 until mmu_pt_set_l3_zone, the image's own block then. */
static u64 mmu_pt_l3_end;

u64 mmu_pt_l3_zone_end(u64 ram_end, u64 image_base, u64 boot_args, u64 top_of_kernel_data)
{
    u64 hi = image_base;

    /* what boot arguments carry that is not a DRAM address (a virtual address, zero) is not an SMP-RO page: it would only make every page of DRAM a 16 KiB page */
    if (top_of_kernel_data >= ram_base && top_of_kernel_data < ram_end && top_of_kernel_data > hi)
        hi = top_of_kernel_data;
    if (boot_args >= ram_base && boot_args < ram_end && boot_args + MMU_IBOOT_SMP_RO_SPAN > hi)
        hi = boot_args + MMU_IBOOT_SMP_RO_SPAN;
    return ALIGN_UP(hi, BIT(VADDR_L2_OFFSET_BITS));
}

void mmu_pt_set_l3_zone(u64 end)
{
    mmu_pt_l3_end = end;
}

static u64 *mmu_pt_get_l1(u64 from)
{
    u64 l0idx = from >> VADDR_L0_OFFSET_BITS;
    assert(l0idx < ENTRIES_PER_L0_TABLE);
    u64 l0d = mmu_pt_L0[l0idx];

    if (L0_IS_TABLE(l0d))
        return (u64 *)(l0d & PTE_TARGET_MASK);

    u64 *l1 = (u64 *)memalign(PAGE_SIZE, ENTRIES_PER_L1_TABLE * sizeof(u64));
    assert(!IS_PTE(l0d));
    memset64(l1, 0, ENTRIES_PER_L1_TABLE * sizeof(u64));

    l0d = ((u64)l1) | FIELD_PREP(PTE_TYPE, PTE_TABLE) | PTE_VALID;
    mmu_pt_L0[l0idx] = l0d;
    return l1;
}

static void mmu_pt_map_l1(u64 from, u64 to, u64 size)
{
    assert((from & MASK(VADDR_L1_OFFSET_BITS)) == 0);
    assert((to & PTE_TARGET_MASK & MASK(VADDR_L1_OFFSET_BITS)) == 0);
    assert((size & MASK(VADDR_L1_OFFSET_BITS)) == 0);

    to |= FIELD_PREP(PTE_TYPE, PTE_BLOCK);

    for (; size; size -= BIT(VADDR_L1_OFFSET_BITS)) {
        u64 idx = (from >> VADDR_L1_OFFSET_BITS) & MASK(VADDR_L1_INDEX_BITS);
        u64 *l1 = mmu_pt_get_l1(from);

        if (L1_IS_TABLE(l1[idx]))
            free((void *)(l1[idx] & PTE_TARGET_MASK));

        l1[idx] = to;
        from += BIT(VADDR_L1_OFFSET_BITS);
        to += BIT(VADDR_L1_OFFSET_BITS);
    }
}

static u64 *mmu_pt_get_l2(u64 from)
{
    u64 *l1 = mmu_pt_get_l1(from);
    u64 l1idx = (from >> VADDR_L1_OFFSET_BITS) & MASK(VADDR_L1_INDEX_BITS);
    assert(l1idx < ENTRIES_PER_L1_TABLE);
    u64 l1d = l1[l1idx];

    if (L1_IS_TABLE(l1d))
        return (u64 *)(l1d & PTE_TARGET_MASK);

    u64 *l2 = (u64 *)memalign(PAGE_SIZE, ENTRIES_PER_L2_TABLE * sizeof(u64));
    if (IS_PTE(l1d)) {
        u64 l2d = l1d;
        l2d &= ~PTE_TYPE;
        l2d |= FIELD_PREP(PTE_TYPE, PTE_BLOCK);
        for (u64 idx = 0; idx < ENTRIES_PER_L2_TABLE; idx++, l2d += BIT(VADDR_L2_OFFSET_BITS))
            l2[idx] = l2d;
    } else {
        memset64(l2, 0, ENTRIES_PER_L2_TABLE * sizeof(u64));
    }

    l1d = ((u64)l2) | FIELD_PREP(PTE_TYPE, PTE_TABLE) | PTE_VALID;
    l1[l1idx] = l1d;
    return l2;
}

static void mmu_pt_map_l2(u64 from, u64 to, u64 size)
{
    assert((from & MASK(VADDR_L2_OFFSET_BITS)) == 0);
    assert((to & PTE_TARGET_MASK & MASK(VADDR_L2_OFFSET_BITS)) == 0);
    assert((size & MASK(VADDR_L2_OFFSET_BITS)) == 0);

    to |= FIELD_PREP(PTE_TYPE, PTE_BLOCK);

    for (; size; size -= BIT(VADDR_L2_OFFSET_BITS)) {
        u64 idx = (from >> VADDR_L2_OFFSET_BITS) & MASK(VADDR_L2_INDEX_BITS);
        u64 *l2 = mmu_pt_get_l2(from);

        if (L2_IS_TABLE(l2[idx]))
            free((void *)(l2[idx] & PTE_TARGET_MASK));

        l2[idx] = to;
        from += BIT(VADDR_L2_OFFSET_BITS);
        to += BIT(VADDR_L2_OFFSET_BITS);
    }
}

static u64 *mmu_pt_get_l3(u64 from)
{
    u64 *l2 = mmu_pt_get_l2(from);
    u64 l2idx = (from >> VADDR_L2_OFFSET_BITS) & MASK(VADDR_L2_INDEX_BITS);
    assert(l2idx < ENTRIES_PER_L2_TABLE);
    u64 l2d = l2[l2idx];

    if (L2_IS_TABLE(l2d))
        return (u64 *)(l2d & PTE_TARGET_MASK);

    u64 *l3 = (u64 *)memalign(PAGE_SIZE, ENTRIES_PER_L3_TABLE * sizeof(u64));
    if (IS_PTE(l2d)) {
        u64 l3d = l2d;
        l3d &= ~PTE_TYPE;
        l3d |= FIELD_PREP(PTE_TYPE, PTE_PAGE);
        for (u64 idx = 0; idx < ENTRIES_PER_L3_TABLE; idx++, l3d += BIT(VADDR_L3_OFFSET_BITS))
            l3[idx] = l3d;
    } else {
        memset64(l3, 0, ENTRIES_PER_L3_TABLE * sizeof(u64));
    }

    l2d = ((u64)l3) | FIELD_PREP(PTE_TYPE, PTE_TABLE) | PTE_VALID;
    l2[l2idx] = l2d;
    return l3;
}

static void mmu_pt_map_l3(u64 from, u64 to, u64 size)
{
    assert((from & MASK(VADDR_L3_OFFSET_BITS)) == 0);
    assert((to & PTE_TARGET_MASK & MASK(VADDR_L3_OFFSET_BITS)) == 0);
    assert((size & MASK(VADDR_L3_OFFSET_BITS)) == 0);

    to |= FIELD_PREP(PTE_TYPE, PTE_PAGE);

    for (; size; size -= BIT(VADDR_L3_OFFSET_BITS)) {
        u64 idx = (from >> VADDR_L3_OFFSET_BITS) & MASK(VADDR_L3_INDEX_BITS);
        u64 *l3 = mmu_pt_get_l3(from);

        l3[idx] = to;
        from += BIT(VADDR_L3_OFFSET_BITS);
        to += BIT(VADDR_L3_OFFSET_BITS);
    }
}

int mmu_map(u64 from, u64 to, u64 size)
{
    u64 chunk;
    if (from & MASK(VADDR_L3_OFFSET_BITS) || size & MASK(VADDR_L3_OFFSET_BITS))
        return -1;

    // Map L3 until L2-aligned or reached end of mapping
    u64 boundary_l2 = ALIGN_UP(from, MASK(VADDR_L2_OFFSET_BITS));
    // CPU CTRR doesn't like L2 mappings crossing CTRR boundaries!
    // Map everything below the openboot base as L3, and below mmu_pt_l3_end (mmu_pt_l3_zone_end: iBoot's SMP-RO pages)
    u64 l3_floor = MMU_IMAGE_BASE > mmu_pt_l3_end ? MMU_IMAGE_BASE : mmu_pt_l3_end;
    if (boundary_l2 >= ram_base && boundary_l2 < l3_floor)
        boundary_l2 = ALIGN_UP(l3_floor, MASK(VADDR_L2_OFFSET_BITS));

    chunk = min(size, boundary_l2 - from);
    if (chunk) {
        mmu_pt_map_l3(from, to, chunk);
        from += chunk;
        to += chunk;
        size -= chunk;
    }

    // 16K does not support L1 blocks without FEAT_LPA2
    if (!is_16k()) {
        // Map L2 until L1-aligned or reached end of mapping
        u64 boundary_l1 = ALIGN_UP(from, MASK(VADDR_L1_OFFSET_BITS));
        chunk = min(ALIGN_DOWN(size, MASK(VADDR_L1_OFFSET_BITS)), boundary_l1 - from);
        if (chunk) {
            mmu_pt_map_l2(from, to, chunk);
            from += chunk;
            to += chunk;
            size -= chunk;
        }

        // L1 mappings
        chunk = ALIGN_DOWN(size, MASK(VADDR_L1_OFFSET_BITS));
        if (chunk && (to & VADDR_L1_ALIGN_MASK) == 0) {
            mmu_pt_map_l1(from, to, chunk);
            from += chunk;
            to += chunk;
            size -= chunk;
        }
    }

    // L2 mappings
    chunk = ALIGN_DOWN(size, MASK(VADDR_L2_OFFSET_BITS));
    if (chunk && (to & VADDR_L2_ALIGN_MASK) == 0) {
        mmu_pt_map_l2(from, to, chunk);
        from += chunk;
        to += chunk;
        size -= chunk;
    }

    // L3 mappings to end
    if (size) {
        mmu_pt_map_l3(from, to, size);
    }

    return 0;
}

void mmu_pt_init(void)
{
    mmu_pt_l3_end = 0;
    mmu_pt_L0 = memalign(PAGE_SIZE, sizeof(u64) * ENTRIES_PER_L0_TABLE);
    memset64(mmu_pt_L0, 0, sizeof(u64) * ENTRIES_PER_L0_TABLE);
    return;
}

int mmu_pt_add(u64 from, u64 to, size_t size, u8 attribute_index, u64 perms)
{
    return mmu_map(from, to | PTE_MAIR_IDX(attribute_index) | PTE_ACCESS | PTE_VALID | PTE_SH_OS | perms, size);
}

u64 *mmu_pt_root(void)
{
    return mmu_pt_L0;
}

/*
 * Execute-never for DRAM. Upstream maps all DRAM PERM_RWX and relies on SPRR to read that as RW. A core without SPRR (the M5
 * family) then executes from all of it, so a speculative instruction fetch can reach DRAM the application processor may not read
 * (a coprocessor carveout) and ends as an SError. With xn the identity map is PERM_RW (PXN and UXN, so XN in either translation
 * regime); only the image, which mmu_pt_map_text maps afterwards, stays executable. SPRR cores read PERM_RW and PERM_RWX the
 * same (ELrw_GLrw for both, memory.c SPRR_DEFAULT_PERM_*), they are not given xn anyway.
 */
int mmu_pt_map_dram(u64 base, u64 size, bool xn)
{
    return mmu_pt_add(base, base, size, MAIR_IDX_NORMAL, xn ? PERM_RW : PERM_RWX);
}

/* The image: read-only and executable, identity. Splits whatever block of the DRAM map the image shares. */
int mmu_pt_map_text(u64 lo, u64 hi)
{
    return mmu_pt_add(lo, lo, hi - lo, MAIR_IDX_NORMAL, PERM_RX_EL0);
}

/*
 * The three views of RAM above the identity map (REGION_*): RWX_EL0 is the one EL0 code runs from (proxy el0_call), RW_EL0 is
 * data, RX_EL1 is the window the host runs side-loaded code through at the host's own level (proxy call, smp_call; proxyutils
 * exec_modes). EL2 itself never executes in RWX_EL0, so with xn it gets PXN (EL0 keeps UXN clear); RX_EL1 stays executable at
 * EL2: it is the explicit "execute this range" step, and nothing in the image branches into it.
 */
int mmu_pt_map_ram_views(u64 base, u64 size, bool xn, u64 pool_lo, u64 pool_size)
{
    int rc = 0;

    rc |= mmu_pt_add(base | REGION_RWX_EL0, base, size, MAIR_IDX_NORMAL, xn ? PERM_RWX_EL0 | PTE_PXN : PERM_RWX_EL0);
    rc |= mmu_pt_add(base | REGION_RW_EL0, base, size, MAIR_IDX_NORMAL, PERM_RW_EL0);
    if (xn && pool_size)
        /* the one executable window: only the pool, where the host puts the code it runs at EL2 */
        rc |= mmu_pt_add(pool_lo | REGION_RX_EL1, pool_lo, pool_size, MAIR_IDX_NORMAL, PERM_RX_EL0);
    else
        rc |= mmu_pt_add(base | REGION_RX_EL1, base, size, MAIR_IDX_NORMAL, PERM_RX_EL0);
    return rc;
}

/*
 * Takes a carve-out out of the identity map and out of all three views, whatever order the maps were built in (it must run after
 * mmu_pt_map_ram_views, which maps the whole of normal RAM and would otherwise map a carve-out below the top of normal RAM again).
 */
int mmu_pt_rm_carveout(u64 base, u64 size)
{
    int rc = 0;

    rc |= mmu_map(base, 0, size);
    rc |= mmu_map(base | REGION_RWX_EL0, 0, size);
    rc |= mmu_map(base | REGION_RW_EL0, 0, size);
    rc |= mmu_map(base | REGION_RX_EL1, 0, size);
    return rc;
}

/*
 * The EL2 map of RAM in the one order that works: identity DRAM, the image, the three views of normal RAM, and only then the
 * carve-outs (carveouts(), which calls mmu_pt_rm_carveout; may be NULL). Returns a negative number if a mapping failed.
 */
int mmu_pt_build_ram(u64 dram_base, u64 dram_size, u64 ram_size, u64 text_lo, u64 text_hi, bool xn, u64 pool_lo, u64 pool_size,
                     void (*carveouts)(void))
{
    int rc = mmu_pt_map_dram(dram_base, dram_size, xn);

    rc |= mmu_pt_map_text(text_lo, text_hi);
    rc |= mmu_pt_map_ram_views(dram_base, ram_size, xn, pool_lo, pool_size);
    if (carveouts)
        carveouts();
    return rc;
}

/*
 * Where EL2 may call code the host put in RAM. With xn the identity address of a heap block is not executable, its REGION_RX_EL1
 * view is (with a pool: only the pool has one). An address in the image, outside RAM or already in a view is returned as it is, and so is every address while the MMU is
 * off (the chainload path shuts it down and then calls: identity is the only address that exists).
 */
u64 mmu_pt_exec_addr(u64 addr, u64 ram_lo, u64 ram_size, u64 text_lo, u64 text_hi, bool xn, bool mmu_on, u64 pool_lo, u64 pool_size)
{
    if (!mmu_on || !xn || addr < ram_lo || addr - ram_lo >= ram_size || (addr >= text_lo && addr < text_hi))
        return addr;
    /* with a pool only its addresses have an executable view; any other identity address is left alone and faults at the call, as it should */
    if (pool_size && (addr < pool_lo || addr - pool_lo >= pool_size))
        return addr;
    return addr | REGION_RX_EL1;
}

bool mmu_pt_call_ok(u64 addr, u64 text_lo, u64 text_hi, bool xn, bool mmu_on, u64 pool_lo, u64 pool_size)
{
    u64 id;

    if (!mmu_on || !xn || !pool_size)
        return true;
    if (addr >= text_lo && addr < text_hi)
        return true;
    id = mmu_pt_pool_ident(addr, pool_lo, pool_size);
    return id >= pool_lo && id - pool_lo < pool_size && !(id & 3) && pool_size - (id - pool_lo) >= 4;
}

u64 mmu_pt_pool_ident(u64 addr, u64 pool_lo, u64 pool_size)
{
    u64 id = (addr & REGION_RX_EL1) == REGION_RX_EL1 ? addr & ~(u64)REGION_RX_EL1 : addr;

    return pool_size && id >= pool_lo && id - pool_lo < pool_size ? id : addr;
}
