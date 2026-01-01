/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Portions derived from m1n1, MIT, see openboot/LICENSE.MIT */

#include "memory.h"
#include "adt.h"
#include "assert.h"
#include "cpu_regs.h"
#include "fb.h"
#include "gxf.h"
#include "malloc.h"
#include "mcc.h"
#include "dbg/dbg_config.h"
#include "mmu_pt.h"
#include "smp.h"
#include "string.h"
#include "utils.h"
#include "xnuboot.h"

#define PAGE_SIZE       get_page_size()
#define CACHE_LINE_SIZE 64

#define CACHE_RANGE_OP(func, op)                                                                   \
    void func(void *addr, size_t length)                                                           \
    {                                                                                              \
        if (func == dc_civac_range && cpu_features->workaround_cyclone_cache) {                    \
            reg_clr(SYS_IMP_APL_HID4, HID4_DISABLE_DC_MVA);                                        \
            sysop("isb");                                                                          \
        }                                                                                          \
        u64 p = (u64)addr;                                                                         \
        u64 end = p + length;                                                                      \
        while (p < end) {                                                                          \
            cacheop(op, p);                                                                        \
            p += CACHE_LINE_SIZE;                                                                  \
        }                                                                                          \
        if (func == dc_civac_range && cpu_features->workaround_cyclone_cache) {                    \
            reg_set(SYS_IMP_APL_HID4, HID4_DISABLE_DC_MVA);                                        \
            sysop("isb");                                                                          \
        }                                                                                          \
    }

CACHE_RANGE_OP(ic_ivau_range, "ic ivau")
CACHE_RANGE_OP(dc_ivac_range, "dc ivac")
CACHE_RANGE_OP(dc_zva_range, "dc zva")
CACHE_RANGE_OP(dc_cvac_range, "dc cvac")
CACHE_RANGE_OP(dc_cvau_range, "dc cvau")
CACHE_RANGE_OP(dc_civac_range, "dc civac")

extern u8 _stack_top[];

uint64_t ram_base = 0;

static inline u64 read_sctlr(void)
{
    sysop("isb");
    return in_el2() ? mrs(SCTLR_EL2) : mrs(SCTLR_EL1);
}

static inline void write_sctlr(u64 val)
{
    if (in_el2())
        msr(SCTLR_EL2, val);
    else
        msr(SCTLR_EL1, val);
    sysop("isb");
}

static inline void mmu_invalidate_tlb(void)
{
    if (in_el2())
        sysop("tlbi alle2is");
    else
        sysop("tlbi vmalle1is");
}

/*
 * SPRR mappings interpret these bits as a 4-bit index as follows
 * [AP1][AP0][PXN][UXN]
 */
#define SPRR_INDEX(perm)                                                                           \
    (((PTE_AP_RO & (perm)) ? 0b1000 : 0) | ((PTE_AP_EL0 & (perm)) ? 0b0100 : 0) |                  \
     ((PTE_UXN & (perm)) ? 0b0010 : 0) | ((PTE_PXN & (perm)) ? 0b0001 : 0))

enum SPRR_val_t {
    EL0_GL0,
    ELrx_GL0,
    ELr_GL0,
    ELrw_GL0,
    EL0_GLrx,
    ELrx_GLrx,
    ELr_GLrx,
    EL0_GLrx_ALT,
    EL0_GLr,
    ELx_GLr,
    ELr_GLr,
    ELrw_GLr,
    EL0_GLrw,
    ELrx_GLrw,
    ELr_GLrw,
    ELrw_GLrw,
};

/*
 * With SPRR enabled, RWX mappings get downgraded to RW.
 */

#define SPRR_PERM(ap, val) (((u64)val) << (4 * SPRR_INDEX(ap)))

#define SPRR_DEFAULT_PERM_EL1                                                                      \
    SPRR_PERM(PERM_RO_EL0, ELrw_GLrw) | SPRR_PERM(PERM_RW_EL0, ELrw_GLrw) |                        \
        SPRR_PERM(PERM_RX_EL0, ELrx_GLrx) | SPRR_PERM(PERM_RWX_EL0, ELrw_GLrw) |                   \
        SPRR_PERM(PERM_RO, ELr_GLr) | SPRR_PERM(PERM_RW, ELrw_GLrw) |                              \
        SPRR_PERM(PERM_RX, ELrx_GLrx) | SPRR_PERM(PERM_RWX, ELrw_GLrw)

#define SPRR_DEFAULT_PERM_EL0                                                                      \
    SPRR_PERM(PERM_RO_EL0, ELr_GLr) | SPRR_PERM(PERM_RW_EL0, ELrw_GLrw) |                          \
        SPRR_PERM(PERM_RX_EL0, ELrx_GLrx) | SPRR_PERM(PERM_RWX_EL0, ELrx_GLrx) |                   \
        SPRR_PERM(PERM_RO, ELr_GLr) | SPRR_PERM(PERM_RW, ELrw_GLrw) |                              \
        SPRR_PERM(PERM_RX, ELrx_GLrx) | SPRR_PERM(PERM_RWX, ELrw_GLrw)

/*
 * aarch64 allows to configure attribute sets for up to eight different memory
 * types. we need normal memory and two types of device memory (nGnRnE and
 * nGnRE) in openboot.
 * The indexes here are selected arbitrarily: A page table entry
 * contains a field to select one of these which will then be used
 * to select the corresponding memory access flags from MAIR.
 */

#define MAIR_SHIFT_NORMAL        (MAIR_IDX_NORMAL * 8)
#define MAIR_SHIFT_NORMAL_NC     (MAIR_IDX_NORMAL_NC * 8)
#define MAIR_SHIFT_DEVICE_nGnRnE (MAIR_IDX_DEVICE_nGnRnE * 8)
#define MAIR_SHIFT_DEVICE_nGnRE  (MAIR_IDX_DEVICE_nGnRE * 8)
#define MAIR_SHIFT_DEVICE_nGRE   (MAIR_IDX_DEVICE_nGRE * 8)
#define MAIR_SHIFT_DEVICE_GRE    (MAIR_IDX_DEVICE_GRE * 8)

/*
 * https://developer.arm.com/documentation/ddi0500/e/system-control/aarch64-register-descriptions/memory-attribute-indirection-register--el1
 *
 * MAIR_ATTR_NORMAL_DEFAULT sets Normal Memory, Outer Write-back non-transient,
 *                          Inner Write-back non-transient, R=1, W=1
 * MAIR_ATTR_DEVICE_nGnRnE  sets Device-nGnRnE memory
 * MAIR_ATTR_DEVICE_nGnRE   sets Device-nGnRE memory
 */
#define MAIR_ATTR_NORMAL_DEFAULT 0xffUL
#define MAIR_ATTR_NORMAL_NC      0x44UL
#define MAIR_ATTR_DEVICE_nGnRnE  0x00UL
#define MAIR_ATTR_DEVICE_nGnRE   0x04UL
#define MAIR_ATTR_DEVICE_nGRE    0x08UL
#define MAIR_ATTR_DEVICE_GRE     0x0cUL

static void mmu_sync(void)
{
    sysop("dsb ishst");
    mmu_invalidate_tlb();
    sysop("dsb ish");
    sysop("isb");
}

void mmu_add_mapping(u64 from, u64 to, size_t size, u8 attribute_index, u64 perms)
{
    if (mmu_pt_add(from, to, size, attribute_index, perms) < 0)
        panic("Failed to add MMU mapping 0x%lx -> 0x%lx (0x%lx)\n", from, to, size);

    mmu_sync();
}

void mmu_rm_mapping(u64 from, size_t size)
{
    if (mmu_map(from, 0, size) < 0)
        panic("Failed to rm MMU mapping at 0x%lx (0x%lx)\n", from, size);
}

static void mmu_map_mmio(void)
{
    int node = adt_path_offset(adt, "/arm-io");
    if (node < 0) {
        printf("MMU: ARM-IO node not found!\n");
        return;
    }
    u32 ranges_len;
    const u32 *ranges = adt_getprop(adt, node, "ranges", &ranges_len);
    if (!ranges) {
        printf("MMU: Failed to get ranges property!\n");
        return;
    }
    // Assume all cell counts are 2 (64bit)
    int range_cnt = ranges_len / 24;
    while (range_cnt--) {
        u64 bus = ranges[2] | ((u64)ranges[3] << 32);
        u64 size = ranges[4] | ((u64)ranges[5] << 32);

        /* T2 is really stupid */
        if (chip_id == T8012)
            size = ALIGN_UP(size, PAGE_SIZE);

        mmu_add_mapping(bus, bus, size, MAIR_IDX_DEVICE_nGnRnE, PERM_RW_EL0);
        ranges += 6;
    }
}

static void mmu_remap_ranges(void)
{

    int node = adt_path_offset(adt, "/defaults");
    if (node < 0) {
        printf("MMU: defaults node not found!\n");
        return;
    }
    u32 ranges_len;
    const u32 *ranges = adt_getprop(adt, node, "pmap-io-ranges", &ranges_len);
    if (!ranges) {
        printf("MMU: Failed to get pmap-io-ranges property!\n");
        return;
    }
    int range_cnt = ranges_len / 24;
    while (range_cnt--) {
        u64 addr = ranges[0] | ((u64)ranges[1] << 32);
        u64 size = ranges[2] | ((u64)ranges[3] << 32);
        u32 flags = ranges[4];

        // TODO: is this the right logic?
        if ((flags >> 28) == 8) {
            printf("MMU: Adding Device-nGnRE mapping at 0x%lx (0x%lx)\n", addr, size);
            mmu_add_mapping(addr, addr, size, MAIR_IDX_DEVICE_nGnRE, PERM_RW_EL0);
        } else if (flags == 0x60004016) {
            printf("MMU: Adding Normal-NC mapping at 0x%lx (0x%lx)\n", addr, size);
            mmu_add_mapping(addr, addr, size, MAIR_IDX_NORMAL_NC, PERM_RW_EL0);
        }

        ranges += 6;
    }
}

void mmu_map_framebuffer(u64 addr, size_t size)
{
    printf("MMU: Adding Normal-NC mapping at 0x%lx (0x%zx) for framebuffer\n", addr, size);
    dc_civac_range((void *)addr, size);
    mmu_add_mapping(addr, addr, size, MAIR_IDX_NORMAL_NC, PERM_RW_EL0);
}

static void mmu_remap_smp_shared(void)
{
    extern u8 _smp_shared_start[], _smp_shared_end[];
    u64 base = (u64)_smp_shared_start;
    u64 size = _smp_shared_end - _smp_shared_start;

    /*
     * Make sure there is absolutely no mapping anywhere that tries to access this area
     * through caches to prevent mismatched views of memory between cores that run with
     * MMU off vs. on.
     */
    mmu_add_mapping(base, base, size, MAIR_IDX_DEVICE_nGnRnE, PERM_RW);
    mmu_add_mapping(base | REGION_RWX_EL0, base, size, MAIR_IDX_DEVICE_nGnRnE, PERM_RW_EL0);
    mmu_add_mapping(base | REGION_RW_EL0, base, size, MAIR_IDX_DEVICE_nGnRnE, PERM_RW_EL0);
    mmu_add_mapping(base | REGION_RX_EL1, base, size, MAIR_IDX_DEVICE_nGnRnE, PERM_RW_EL0);
}

/* The EL2 identity map of DRAM is execute-never outside the image (EL2_DRAM_XN, default on) on a core without SPRR. SPRR cores keep
 * the RWX map the hardware reads as RW; EL1 boots (A7..A11, SPTM) are untouched. */
#ifndef EL2_DRAM_XN
#define EL2_DRAM_XN 1
#endif
/* Two further tightenings that need XN: EL2_DRAM_DENY (default on) takes the carve-outs above the top of normal RAM that EL2 does not use out of
 * EL2's map and the guard bands below the TZ pages out of stage 2 (the mcc-adt-carveouts quirk, M5 Pro only: it is ADT driven); EL2_EXEC_POOL (default on) shrinks the executable
 * REGION_RX_EL1 view from all of normal RAM to one pool of EL2_EXEC_POOL_MIB MiB for code the host loads. EL2_DRAM_XN=0 gives the old tables. */
#ifndef EL2_DRAM_DENY
#define EL2_DRAM_DENY 1
#endif
#ifndef EL2_EXEC_POOL
#define EL2_EXEC_POOL 1
#endif
/* The 16-page guard band below each TZ region (EL2's map and the guest's stage 2) is its own switch: it needs XN and follows EL2_DRAM_DENY by default. */
#ifndef EL2_TZ_BANDS
#define EL2_TZ_BANDS EL2_DRAM_DENY
#endif
/* The host needs a 64 KiB code buffer and a few KiB of stubs; 2 MiB is 32 times that. The heap hands the pool out at mmu_init, before dbg_prepare, so it is also a
 * block that can make the heap skip the fixed DBG region (hw run xn2-a-default: 16 MiB did); heap_holes_overlaps is what keeps that from stopping the debug core. */
#ifndef EL2_EXEC_POOL_MIB
#define EL2_EXEC_POOL_MIB 2
#endif

static bool el2_dram_xn;
static u64 el2_text_lo, el2_text_hi, el2_ram_size, el2_pool_lo, el2_pool_size;
static bool el2_dram_deny, el2_tz_bands;

static bool mmu_want_el2_dram_xn(void)
{
    return EL2_DRAM_XN && in_el2() && !cpu_features->mmu_sprr;
}

static void mmu_check(int rc, const char *what, u64 from, u64 size)
{
    if (rc < 0)
        panic("Failed to map %s 0x%lx (0x%lx)\n", what, from, size);
}

/* The address at which EL2 can call code the host left in RAM: its identity address when that is executable, else the REGION_RX_EL1
 * view of it (the one proxyutils exec_modes use). "call" and "payload run" pass their target through this. */
u64 mmu_exec_addr(u64 addr)
{
    return mmu_pt_exec_addr(addr, ram_base, el2_ram_size, el2_text_lo, el2_text_hi, el2_dram_xn, mmu_active(), el2_pool_lo, el2_pool_size);
}

bool mmu_exec_call_ok(u64 addr)
{
    return mmu_pt_call_ok(addr, el2_text_lo, el2_text_hi, el2_dram_xn, mmu_active(), el2_pool_lo, el2_pool_size);
}

/* The executable pool the host loads code into (0, 0 when the view covers all of normal RAM or XN is off). */
void mmu_exec_pool(u64 *lo, u64 *size)
{
    *lo = el2_pool_lo;
    *size = el2_pool_size;
}

/* Before EL2 calls code that the host wrote into the pool: the writer was another core (the debug core's stores), so clean its lines to the point of
 * unification and drop every instruction cache before the first fetch. */
void mmu_exec_prepare(u64 addr)
{
    addr = mmu_pt_pool_ident(addr, el2_pool_lo, el2_pool_size);
    if (!el2_pool_size || addr < el2_pool_lo || addr - el2_pool_lo >= el2_pool_size)
        return;
    /* the whole pool, whichever address (identity or view) the host gave and wherever the code ends: the stores of a payload may be larger than any
     * window, and 2 MiB of dc cvau is a fraction of a millisecond */
    dc_cvau_range((void *)el2_pool_lo, el2_pool_size);
    sysop("dsb ish");
    sysop("ic ialluis");
    sysop("dsb ish");
    sysop("isb");
}

bool mmu_el2_readable(u64 addr)
{
    u64 saved, par;

    if (!mmu_active() || !in_el2())
        return true;
    saved = mrs(PAR_EL1);
    __asm__ volatile("at s1e2r, %0" ::"r"(addr));
    sysop("isb");
    par = mrs(PAR_EL1);
    msr(PAR_EL1, saved);
    return !(par & 1);
}

static void mmu_carveouts_unmap(void)
{
    mcc_unmap_carveouts(el2_dram_deny, el2_tz_bands);
}

/* A carve-out out of the identity map and the three views (mcc.c); after the views are mapped. */
void mmu_rm_carveout(u64 base, size_t size)
{
    if (mmu_pt_rm_carveout(base, size) < 0)
        panic("Failed to rm carve-out at 0x%lx (0x%lx)\n", base, size);
}

static void mmu_add_default_mappings(void)
{
    ram_base = ALIGN_DOWN(cur_boot_args.phys_base, BIT(32));
    uint64_t ram_size = cur_boot_args.mem_size + cur_boot_args.phys_base - ram_base;
    ram_size = ALIGN_DOWN(ram_size, PAGE_SIZE);
    el2_ram_size = ram_size;

    printf("MMU: RAM base: 0x%lx\n", ram_base);
    printf("MMU: Top of normal RAM: 0x%lx\n", ram_base + ram_size);

    mmu_map_mmio();

    /*
     * Create identity mapping for RAM from 0x08_0000_0000
     * With SPRR enabled, this becomes RW.
     * This range includes all real RAM, including carveouts
     *
     * A core without SPRR would execute from all of it (PERM_RWX), so a speculative instruction fetch can reach DRAM the
     * application processor may not read, and that is an SError. There the identity map is execute-never and only the image
     * (below) is executable: EL2_DRAM_XN, mmu_pt.c.
     */
    el2_dram_xn = mmu_want_el2_dram_xn();
    printf("MMU: EL2 DRAM execute-never: %s\n", el2_dram_xn ? "ON" : "OFF");
    el2_dram_deny = el2_dram_xn && EL2_DRAM_DENY;
    printf("MMU: EL2 deny above the top of normal RAM: %s\n", el2_dram_deny ? "ON" : "OFF");
    el2_tz_bands = el2_dram_xn && EL2_TZ_BANDS;
    printf("MMU: TZ guard bands: %s\n", el2_tz_bands ? "ON" : "OFF");
    if (el2_dram_xn && EL2_EXEC_POOL) {
        void *pool = memalign(SZ_16K, (size_t)EL2_EXEC_POOL_MIB * SZ_1M);

        if (pool) {
            el2_pool_lo = (u64)pool;
            el2_pool_size = (u64)EL2_EXEC_POOL_MIB * SZ_1M;
            printf("MMU: EL2 exec pool 0x%lx..0x%lx (the REGION_RX_EL1 view covers only it)\n", el2_pool_lo, el2_pool_lo + el2_pool_size);
        } else {
            printf("MMU: EL2 exec pool: no memory, the REGION_RX_EL1 view covers all normal RAM\n");
        }
    } else if (el2_dram_xn) {
        printf("MMU: EL2 exec pool: OFF, the REGION_RX_EL1 view covers all normal RAM\n");
    }
    el2_text_lo = (u64)_base;
    el2_text_hi = (u64)_rodata_end;
    /* DRAM below the end of the 32 MiB block that holds iBoot's SMP-RO pages (the BootArgs page and the three WFI pages behind it, which end at top_of_kernel_data)
     * is mapped by 16 KiB pages: a secondary core, the debug core, cannot use a block mapping over a CTRR boundary (mmu_pt.h). Before the first DRAM mapping. */
    {
        u64 l3_end = mmu_pt_l3_zone_end(ram_base + mem_size_actual, el2_text_lo, boot_args_addr, cur_boot_args.top_of_kernel_data);

        mmu_pt_set_l3_zone(l3_end);
        printf("MMU: DRAM below 0x%lx is mapped by 16 KiB pages (the image 0x%lx, iBoot's SMP-RO pages end at 0x%lx)\n", l3_end, el2_text_lo,
               cur_boot_args.top_of_kernel_data);
    }
    /*
     * One order, kept in mmu_pt.c where a host test builds it: identity DRAM, the image as RX, the three views of normal RAM
     * (0x88_0000_0000 read/writable/exec by EL0, not executable by EL1, RX_EL0 with SPRR; 0x98_.. read/writable by EL0, RW_EL0 with
     * SPRR; 0xa8_.. read/executable by EL1, which allows executing from dynamic regions; without SPRR the first one is not
     * executable at EL2 when EL2_DRAM_XN), and last the carve-outs, which leave the identity map and every view (the views map all of
     * normal RAM, so a carve-out below its top is only gone if it is removed after them).
     */
    mmu_check(mmu_pt_build_ram(ram_base, mem_size_actual, ram_size, el2_text_lo, el2_text_hi, el2_dram_xn, el2_pool_lo, el2_pool_size, mmu_carveouts_unmap), "RAM",
              ram_base, mem_size_actual);
    if (el2_dram_xn)
        printf("MMU: EL2 executable DRAM: image 0x%lx..0x%lx\n", el2_text_lo, el2_text_hi);

    /*
     * Make guard page at the end of the main stack
     */
    mmu_rm_mapping((u64)_stack_top, PAGE_SIZE);
    mmu_sync();

    /*
     * Create four separate full mappings of MMIO space, with different access types
     */
    mmu_add_mapping(0xc000000000, 0x0000000000, 0x0800000000, MAIR_IDX_DEVICE_GRE, PERM_RW_EL0);
    mmu_add_mapping(0xd000000000, 0x0000000000, 0x0800000000, MAIR_IDX_DEVICE_nGRE, PERM_RW_EL0);
    mmu_add_mapping(0xe000000000, 0x0000000000, 0x0800000000, MAIR_IDX_DEVICE_nGnRnE, PERM_RW_EL0);
    mmu_add_mapping(0xf000000000, 0x0000000000, 0x0800000000, MAIR_IDX_DEVICE_nGnRE, PERM_RW_EL0);

    /*
     * Handle pmap-ranges
     */
    mmu_remap_ranges();
    mmu_remap_smp_shared();
}

static void mmu_configure(void)
{
    u64 mair = (MAIR_ATTR_NORMAL_DEFAULT << MAIR_SHIFT_NORMAL) |
               (MAIR_ATTR_DEVICE_nGnRnE << MAIR_SHIFT_DEVICE_nGnRnE) |
               (MAIR_ATTR_DEVICE_nGnRE << MAIR_SHIFT_DEVICE_nGnRE) |
               (MAIR_ATTR_NORMAL_NC << MAIR_SHIFT_NORMAL_NC);
    u64 tcr = FIELD_PREP(TCR_IPS, TCR_IPS_4TB) |
              FIELD_PREP(TCR_TG1, is_16k() ? TCR_TG1_16K : TCR_TG1_4K) |
              FIELD_PREP(TCR_SH1, TCR_SH1_IS) | FIELD_PREP(TCR_ORGN1, TCR_ORGN1_WBWA) |
              FIELD_PREP(TCR_IRGN1, TCR_IRGN1_WBWA) | FIELD_PREP(TCR_T1SZ, TCR_T1SZ_48BIT) |
              FIELD_PREP(TCR_TG0, is_16k() ? TCR_TG0_16K : TCR_TG0_4K) |
              FIELD_PREP(TCR_SH0, TCR_SH0_IS) | FIELD_PREP(TCR_ORGN0, TCR_ORGN0_WBWA) |
              FIELD_PREP(TCR_IRGN0, TCR_IRGN0_WBWA) | FIELD_PREP(TCR_T0SZ, TCR_T0SZ_48BIT);

    if (in_el2()) {
        msr(MAIR_EL2, mair);
        msr(TCR_EL2, tcr);
        msr(TTBR0_EL2, (uintptr_t)mmu_pt_root());
        msr(TTBR1_EL2, (uintptr_t)mmu_pt_root());
    } else {
        msr(MAIR_EL1, mair);
        msr(TCR_EL1, tcr);
        msr(TTBR0_EL1, (uintptr_t)mmu_pt_root());
        msr(TTBR1_EL1, (uintptr_t)mmu_pt_root());
    }

    // Armv8-A Address Translation, 100940_0101_en, page 28
    sysop("dsb ishst");
    mmu_invalidate_tlb();
    sysop("dsb ish");
    sysop("isb");
}

static void mmu_init_sprr(void)
{
    msr_sync(SYS_IMP_APL_SPRR_CONFIG_EL1, 1);
    msr_sync(SYS_IMP_APL_SPRR_PERM_EL0, SPRR_DEFAULT_PERM_EL0);
    msr_sync(SYS_IMP_APL_SPRR_PERM_EL1, SPRR_DEFAULT_PERM_EL1);
    msr_sync(SYS_IMP_APL_SPRR_CONFIG_EL1, 0);
}

void mmu_init(void)
{
    printf("MMU: Initializing...\n");

    if (read_sctlr() & SCTLR_M) {
        printf("MMU: already initialized.\n");
        return;
    }

    mmu_pt_init();
    mmu_add_default_mappings();
    mmu_configure();
    if (cpu_features->mmu_sprr)
        mmu_init_sprr();

    // Enable EL0 memory access by EL1
    if (supports_pan())
        msr(PAN, 0);

    // RES1 bits
    u64 sctlr = SCTLR_LSMAOE | SCTLR_nTLSMD | SCTLR_TSCXT | SCTLR_ITD;
    // Configure translation
    sctlr |= SCTLR_I | SCTLR_C | SCTLR_M | SCTLR_SPAN;

    printf("MMU: SCTLR_EL%d: %lx -> %lx\n", in_el2() ? 2 : 1, read_sctlr(), sctlr);
    write_sctlr(sctlr);
    printf("MMU: running with MMU and caches enabled!\n");
}

void mmu_secondary_init(void)
{
    mmu_configure();
    if (cpu_features->mmu_sprr)
        mmu_init_sprr();

    // Enable EL0 memory access by EL1
    if (supports_pan())
        msr(PAN, 0);

    // RES1 bits
    u64 sctlr = SCTLR_LSMAOE | SCTLR_nTLSMD | SCTLR_TSCXT | SCTLR_ITD;
    // Configure translation
    sctlr |= SCTLR_I | SCTLR_C | SCTLR_M | SCTLR_SPAN;

    /*
     * openboot issues #463 and #480 show that we sometimes crash with an invalid LR restored from
     * a previous stackframe when returning from this function. The invalid value comes from this
     * same core which points to some caching or load/store ordering issue.
     * Two possible causes:
     * 1) Until this point, this core's stack was only ever accessed as Device-nGnRnE since
     *    both MMU and caches were off. These are treated as outer sharable.
     *    Once we switch SCTRL.{C,M} on, any subsequent load is now Normal-NB and goes through
     *    the caches. Without any barries inbetween, these loads are specifically not ordered
     *    against the previous stores which may not have completed all the way to DRAM and result
     *    in stale loads. Adding a dsb sy ensures all these stores are completed before we turn
     *    on the MMU.
     * 2) Additionally, this core's stack is already mapped as Normal memory for at least the
     *    primary core and while it's not accessed directly there might still be speculative loads
     *    at just the wrong time resulting in a stale cache line with the previous stack frame.
     *    Invalidate the cache for our stack before enabling the MMU to prevent this.
     * It's not clear which of these two actually caused the issue because dsb sy already seems to
     * prevent it and that barrier is required after the cache invalidation anyway. Let's just do
     * both to be safe since this code only runs once after a core is started for the first time.
     */
    sysop("dsb sy"); // ensure all stores to RAM with Device-nGnRnE semantics are completed
    dc_ivac_range(secondary_stacks[smp_id()], SECONDARY_STACK_SIZE);
    sysop("dsb sy"); // ensure cache invalidation is completed

    write_sctlr(sctlr);
}

void mmu_init_secondary(int cpu)
{
    smp_call4(cpu, mmu_secondary_init, 0, 0, 0, 0);
    smp_wait(cpu);
}

void mmu_shutdown(void)
{
    fb_console_reserve_lines(3);
    printf("MMU: shutting down...\n");
    write_sctlr(read_sctlr() & ~(SCTLR_I | SCTLR_C | SCTLR_M));
    printf("MMU: shutdown successful, clearing caches\n");
    dcsw_op_all(DCSW_OP_DCCISW);
}

u64 mmu_disable(void)
{
    u64 sctlr_old = read_sctlr();
    if (!(sctlr_old & SCTLR_M))
        return sctlr_old;

    write_sctlr(sctlr_old & ~(SCTLR_I | SCTLR_C | SCTLR_M));
    dcsw_op_all(DCSW_OP_DCCISW);

    return sctlr_old;
}

void mmu_restore(u64 state)
{
    write_sctlr(state);
}
