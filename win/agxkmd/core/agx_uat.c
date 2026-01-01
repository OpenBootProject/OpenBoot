// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "agx_uat.h"
#include "agx_regs.h"
#include "agx_winram.h"

/* setupMMUConfig steps 6-9 in the kext's order: 0x80d8 pair, six zeros, 0xd08008 = 1, 0xd08004 = 0x3ff
 * (D:419-422, D:512: "Do not skip the zero writes"; D:1241-1243 for the zero-guard path) */
static const struct { uint32_t off, value; } uat_cfg[] = {
    {AGX_MMU_UAT_CFG_A, AGX_MMU_UAT_CFG_AB_VALUE}, {AGX_MMU_UAT_CFG_B, AGX_MMU_UAT_CFG_AB_VALUE},
    {AGX_MMU_UAT_CFG_C, 0}, {AGX_MMU_UAT_CFG_D, 0}, {AGX_MMU_UAT_CFG_E, 0},
    {AGX_MMU_UAT_CFG_F, 0}, {AGX_MMU_UAT_CFG_G, 0}, {AGX_MMU_UAT_CFG_H, 0},
    {AGX_MMU_UAT_CFG_I, AGX_MMU_UAT_CFG_I_VALUE}, {AGX_MMU_UAT_CFG_J, AGX_MMU_UAT_CFG_J_VALUE},
};

/* indirect-path form: every write is followed by a read of the same register (D:415, D:512) */
static uint32_t wr_rb(agx_dev *dev, uint32_t off, uint32_t v)
{
    agx_wr32(dev->os, dev->gfx_base + off, v);
    return agx_rd32(dev->os, dev->gfx_base + off);
}

static void *table_alloc(struct agx_uat *uat, uint64_t *pa)
{
    void *p = agx_alloc_coherent(uat->os, AGX_UAT_PAGE, AGX_UAT_PAGE, pa);

    if (p != NULL && uat->winram_top != 0 && agx_winram_check(*pa, AGX_UAT_PAGE, uat->winram_top) != AGX_OK) {
        /* S1-B: a table page outside Windows-owned RAM (a carve-out, TZ or guard band) is refused
         * before it can enter the UAT tables; the caller's map fails and bring-up stops before ASC RUN. */
        agx_log(uat->os, "agx_uat: table page PA 0x%llx outside Windows-owned RAM (top 0x%llx): refused (S1-B)\n",
                (unsigned long long)*pa, (unsigned long long)uat->winram_top);
        agx_free_coherent(uat->os, p, AGX_UAT_PAGE);
        return NULL;
    }
    if (p != NULL)
        agx_dcache_clean(uat->os, p, AGX_UAT_PAGE); /* ZEROFILL: a new table page is all zeros in DRAM before it is linked (the walker reads DRAM) */
    return p;
}

agx_status agx_uat_init(struct agx_uat *uat, agx_os *os)
{
    /* a bound installed before init (bring-up, from agx_dev.winram_top) survives the zeroing, so the
     * GPTBAT and root pages pass the S1-B Windows-owned-RAM check like every later table page */
    uint64_t winram_top = uat->winram_top;

    *uat = (struct agx_uat){.os = os};
    uat->winram_top = winram_top;
    /* GPTBAT: one zeroed 16 KiB page, 16 KiB aligned (D:406, D:511); one root per bank, 512 bytes each in its
     * own page (D:513, D:1270-1273) */
    uat->gptbat = table_alloc(uat, &uat->gptbat_pa);
    uat->root[0] = table_alloc(uat, &uat->root_pa[0]);
    uat->root[1] = table_alloc(uat, &uat->root_pa[1]);
    if (!uat->gptbat || !uat->root[0] || !uat->root[1]) {
        agx_free_coherent(os, uat->gptbat, AGX_UAT_PAGE);
        agx_free_coherent(os, uat->root[0], AGX_UAT_PAGE);
        agx_free_coherent(os, uat->root[1], AGX_UAT_PAGE);
        return AGX_ENOMEM;
    }
    return AGX_OK;
}

uint64_t agx_uat_ttb(const struct agx_uat *uat, unsigned ctx)
{
    return (uat->root_pa[0] & ~(AGX_UAT_PAGE - 1)) | (uint64_t)ctx << 48 | 1; /* mapTaskIdIntoGPTBAT qword 0  D:1263 [PROVEN] */
}

uint64_t agx_uat_ttb1(const struct agx_uat *uat, unsigned ctx)
{
    /* qword 1 as the kext composes it, including the high bits of the bank-0 root, a no-op for a PA below 2^42  D:1264 [PROVEN] */
    return (uat->root_pa[0] & 0xfffffc0000000000ULL) | (uint64_t)ctx << 48 | 1 | (uat->root_pa[1] & ~(AGX_UAT_PAGE - 1));
}

/* kDPRRIndexLookup, 16 x u32 in the kext; D:1093, D:1168-1175 [PROVEN] */
static const uint8_t dprr_index_lookup[16] = {0, 0, 0, 0, 4, 1, 0, 0, 5, 0, 2, 0, 6, 7, 0, 3};

/* encodePTEFlags as doMap calls it for the kext options word opt (D:1094-1100, D:1156-1167, D:1176-1184 [PROVEN]):
 * p6 = options bit 2 ? 1 : (opt >> 2 & 2), i.e. options bit 3 sets PTE bit 3 (the 0x108 firmware mappings carry
 * attribute index 2) */
static uint64_t pte_from_options(uint64_t pa, uint32_t opt, bool bank1)
{
    unsigned t = dprr_index_lookup[(opt >> 8 & 3) | (opt & 3) << 2];
    unsigned p6 = (opt & 4) ? 1 : ((opt >> 2) & 2); /* csinc in doMap  D:1097, D:1156-1167 [PROVEN] */

    return (pa & AGX_UAT_PA_MASK) | (bank1 ? 0x403 : 0xc03) | (uint64_t)p6 << 2 | (uint64_t)(t >> 2 & 3) << 6 |
           (uint64_t)(t & 1) << 53 | (uint64_t)(t >> 1 & 1) << 54 | 1ULL << 55; /* p5 = 1: bit 55  D:1176-1184 [PROVEN] */
}

/* The options word each class stands for (index = class). The bit patterns are PROVEN (D:1185-1190); which kext call
 * site each belongs to is INFERRED. (a) == (c) (D:1189, D:1192-1195). */
static const uint16_t class_options[AGX_UAT_CLASS_COUNT] = {
    [AGX_UAT_CLASS_FW] = 0x108,          /* (a)/(c) mapWithAddress, upper band  D:1156-1175, D:1185 */
    [AGX_UAT_CLASS_FW_NEG] = 0x109,      /* (a-neg) negative-VA band            D:1168-1175, D:1186 */
    [AGX_UAT_CLASS_SHARED_RW] = 0x003,   /* (b) f&3 = 3, bit 8 clear -> t = 6   D:1187 */
    [AGX_UAT_CLASS_SHARED_RW_B8] = 0x103, /* (b') bit 8 set -> t = 7            D:1188 */
    [AGX_UAT_CLASS_NORMAL] = 0x100,      /* (d) t = 0, p6 = 0                   D:1190 */
    [AGX_UAT_CLASS_FW_MMIO] = 0x007,     /* region 17: f&3 = 3 -> t = 6, bit 2 -> p6 = 1  VR2 Q1 2.6, VR2 Q3 [bits PROVEN] */
    [AGX_UAT_CLASS_FWBUF_RO] = 0x009,    /* flags 0x9: f&3 = 1 -> t = 4, bit 3 -> p6 = 2  VR3 Q1 [flags PROVEN by replay] */
    [AGX_UAT_CLASS_FWBUF_RW] = 0x00b,    /* flags 0xb: f&3 = 3 -> t = 6, bit 3 -> p6 = 2  VR3 Q1 [flags PROVEN by replay] */
};

#define GPU_RW_CACHED_FLAGS 0x300u /* the same without bit 3: AttrIndx 0 (cacheable), the same SPTM permission index (CACHEMAP) */
#define GPU_RW_FLAGS 0x308u /* getUATOptions for a range-6 mapping (agx_uat.h, AGX_UAT_CLASS_GPU_RW); encoded with the SPTM table */

uint64_t agx_uat_pte_encode(uint64_t pa, enum agx_uat_class cls, bool bank1)
{
    if (pa & ~AGX_UAT_PA_MASK || (unsigned)cls >= AGX_UAT_CLASS_COUNT)
        return 0; /* isPhysicalAddressValid  D:454 [PROVEN] */
    if (cls == AGX_UAT_CLASS_GPU_RW) {
        uint64_t leaf = 0;

        return agx_uat_pte_live(pa, GPU_RW_FLAGS, bank1, &leaf) == AGX_OK ? leaf : 0;
    }
    if (cls == AGX_UAT_CLASS_GPU_RW_CACHED) {
        uint64_t leaf = 0;

        return agx_uat_pte_live(pa, GPU_RW_CACHED_FLAGS, bank1, &leaf) == AGX_OK ? leaf : 0;
    }
    return pte_from_options(pa, class_options[cls], bank1);
}

/* The SPTM attribute table at SPTM file 0x168d0, 16 bytes indexed by idx; 0xff = refused  VR2 Q3 [PROVEN] */
static const uint8_t sptm_attr_t[16] = {0x00, 0x08, 0x09, 0x0a, 0x04, 0x01, 0xff, 0xff, 0x05, 0xff, 0x02, 0xff, 0x06, 0x07, 0xff, 0x03};

agx_status agx_uat_pte_live(uint64_t pa, uint32_t flags, bool bank1, uint64_t *out)
{
    unsigned idx, t, aw;

    if (!out || (pa & ~AGX_UAT_PA_MASK) || (flags & 0xfff0fcf0u)) /* flags mask: SPTM 0xb9008-0xb9080 [PROVEN] */
        return AGX_EINVAL;
    idx = (flags & 3) << 2 | ((flags >> 9) & 1) << 1 | ((flags >> 8) & 1); /* 0xb9010-0xb9020 [PROVEN] */
    t = sptm_attr_t[idx];
    if (t == 0xff)
        return AGX_EINVAL;
    aw = (flags & 4) ? 7 : (flags & 8) ? 0xb : 3; /* bit 2 wins over bit 3  0xb8fbc-0xb8fdc [PROVEN] */
    *out = pa | aw | (uint64_t)(t >> 2 & 3) << 6 | (uint64_t)(t & 3) << 53 | 1ULL << 10 | (bank1 ? 0 : 1ULL << 11) | 1ULL << 55;
    return AGX_OK;
}

agx_status agx_uat_kext_flags(uint64_t options, uint64_t va, uint8_t b, unsigned dir, uint32_t *flags)
{
    unsigned r, m;
    bool p3, p4, p5, p6;
    uint64_t base, u;

    if (!flags || dir < 1 || dir > 3)
        return AGX_EINVAL;
    if ((options >> 39 & 1) && !(options >> 48 & 1))
        return AGX_EINVAL; /* bit 39 set and bit 48 clear: refused as a superset of the init remap branch, which applies only to r in {1..5, 15} (AGXSecureMemoryMap::init static analysis :31-34 [PROVEN]); not modelled */
    r = (unsigned)(options >> 32) & 0xf;
    if (r == 0)
        r = 5; /* init <kext address>-0xbebd74 [PROVEN] */
    if (r == 0xe)
        return AGX_EINVAL; /* mapInThisGart static analysis :36-39: r == 0xe with IOUAT getMode() == 1 maps nothing [PROVEN static analysis; mode on the M5 UNRESOLVED]; not modelled */
    /* map+0x58: bit 3 = options bit 40, bit 5 = options bit 41, bit 4 = range 10, or range 8/9/11 with options bit 39 clear  [PROVEN asm] */
    m = (unsigned)(options >> 37 & 8) | (unsigned)(options >> 36 & 0x20);
    if (r == 0xa || ((r == 8 || r == 9 || r == 0xb) && !(options >> 39 & 1)))
        m |= 0x10;
    if (dir == 2)
        m |= 8; /* the direction-2 term of init [PROVEN asm] */
    p3 = m & 0x10;
    p4 = m & 8;
    p5 = m & 0x20;
    p6 = options >> 39 & 1;
    /* getUATOptions <kext address>-0xbec0a4 [PROVEN]; 64-bit wrap-around arithmetic */
    if (((va + 0x3e000200000ULL) >> 21) < 0xc2b)
        p6 = true;
    base = p6 ? (p4 ? 1 : 3) : 0;
    u = (((va + 0x3de80000000ULL) >> 22) < 5) ? (base | 4) : (p5 ? base : (base | 8));
    u |= p3 ? 0 : ((b & 1) ? 0x100 : 0x300);
    if (dir == 2)
        u &= ~0x202ULL; /* mapInThisGart post-mask  0xbecdf4-0xbece8c [PROVEN] */
    if (u & 0x200)
        return AGX_EUNRESOLVED; /* bit 9 depends on the gart gate, mapInThisGart 0xbece38-0xbece40  VR3 Q1 open item 2 */
    *flags = (uint32_t)u;
    return AGX_OK;
}

bool agx_uat_pte_decode(uint64_t pte, uint64_t *pa, enum agx_uat_class *cls, bool *bank1)
{
    /* valid = bit 0 (D:447); bit 10 is in every leaf base and never in a table descriptor PA | 3 (D:446, D:449) */
    if ((pte & 0x401) != 0x401)
        return false;
    *pa = pte & AGX_UAT_PA_MASK;
    *bank1 = !(pte & 0x800); /* bank 0 = bit 11 set, D:1176-1184 */
    for (unsigned c = 0; c < AGX_UAT_CLASS_COUNT; c++) {
        if (agx_uat_pte_encode(*pa, (enum agx_uat_class)c, *bank1) == pte) {
            *cls = (enum agx_uat_class)c;
            return true;
        }
    }
    return false; /* not one of the encoded classes */
}

/* The leaf slot of va; with create, the PDE and leaf tables on the way are allocated and linked
 * (doMap, D:455). NULL when a table is missing (no create) or cannot be allocated. */
static uint64_t *leaf_slot(struct agx_uat *uat, uint64_t va, bool create)
{
    unsigned bank = (va >> 42) & 1;                          /* VA bit 42  D:444 */
    unsigned top = (va >> 36) & (AGX_UAT_ROOT_ENTRIES - 1);  /* VA[41:36]  D:444 */
    unsigned pd = (va >> 25) & (AGX_UAT_TABLE_ENTRIES - 1);  /* VA[35:25]  D:444 */
    unsigned pt = (va >> 14) & (AGX_UAT_TABLE_ENTRIES - 1);  /* VA[24:14]  D:444 */
    uint64_t pa, mirror_pa;
    uint64_t **pdep = &uat->pde[bank][top];
    uint64_t ***leafp = &uat->leaf[bank][top];

    if (!*pdep) {
        if (!create)
            return NULL;
        *pdep = table_alloc(uat, &pa);
        *leafp = table_alloc(uat, &mirror_pa);
        if (!*pdep || !*leafp) {
            agx_free_coherent(uat->os, *pdep, AGX_UAT_PAGE);
            agx_free_coherent(uat->os, *leafp, AGX_UAT_PAGE);
            *pdep = NULL;
            *leafp = NULL;
            return NULL;
        }
        uat->root[bank][top] = (pa & ~(AGX_UAT_PAGE - 1)) | 3; /* encodePCE  D:446 [PROVEN] */
        agx_dcache_clean(uat->os, &uat->root[bank][top], sizeof uat->root[bank][top]);
    }
    if (!(*leafp)[pd]) {
        if (!create)
            return NULL;
        (*leafp)[pd] = table_alloc(uat, &pa);
        if (!(*leafp)[pd])
            return NULL;
        (*pdep)[pd] = (pa & ~(AGX_UAT_PAGE - 1)) | 3; /* encodePDE  D:446 [PROVEN] */
        agx_dcache_clean(uat->os, &(*pdep)[pd], sizeof (*pdep)[pd]);
    }
    return &(*leafp)[pd][pt];
}

static bool page_aligned(uint64_t x)
{
    return (x & (AGX_UAT_PAGE - 1)) == 0;
}

/* The slot-2 path of agx_uat_map / agx_uat_unmap (plan AU4-4), at the end of this file next to the shared-L2 helpers */
static agx_status slot2_map(struct agx_uat *uat, uint64_t va, uint64_t pa, uint64_t len, enum agx_uat_class cls);
static agx_status slot2_unmap(struct agx_uat *uat, uint64_t va, uint64_t len);

/* bank 1, root entry 2 in the UAT's 43-bit form: [0x42000000000, 0x43000000000) (D:444 geometry). The driver never writes that root entry
 * (design round-4 C.5: whether the GPU's ctx 0 needs it is UNRESOLVED, HWQ-A25 addendum 1). */
#define BANK1_ROOT2_LO 0x42000000000ULL
#define BANK1_ROOT2_HI 0x43000000000ULL

/* While uat->fw_live is set a map that would replace a valid leaf is refused with AGX_EUNRESOLVED before anything is written (Ruling D-11). */
static agx_status uat_map_impl(struct agx_uat *uat, uint64_t gpu_va, uint64_t pa, uint64_t len, enum agx_uat_class cls, _Bool replace);

agx_status agx_uat_map(struct agx_uat *uat, uint64_t gpu_va, uint64_t pa, uint64_t len, enum agx_uat_class cls)
{
    return uat_map_impl(uat, gpu_va, pa, len, cls, 0);
}

/* run4: the leaves a previous driver instance left in a render window (a reload keeps the firmware and its tables): the caller replaces them and invalidates the context afterwards (agx_uat_ctx_invalidate) */
agx_status agx_uat_map_replace(struct agx_uat *uat, uint64_t gpu_va, uint64_t pa, uint64_t len, enum agx_uat_class cls)
{
    return uat_map_impl(uat, gpu_va, pa, len, cls, 1);
}

static agx_status uat_map_impl(struct agx_uat *uat, uint64_t gpu_va, uint64_t pa, uint64_t len, enum agx_uat_class cls, _Bool replace)
{
    if (agx_fwcpu_va_ok(gpu_va, 1))
        return slot2_map(uat, gpu_va, pa, len, cls);
    /* 43-bit VA (D:444); PA 16 KiB aligned and below 2^42, isPhysicalAddressValid (D:454). Each operand is bounded on its own before any sum is
     * formed, so a pair like (2^64 - 16 KiB, 32 KiB) cannot wrap past the range check (final review L-8). */
    if (!len || !page_aligned(gpu_va | pa | len) || gpu_va >> AGX_UAT_VA_BITS || len >> AGX_UAT_VA_BITS || pa >> 42 ||
        (gpu_va + len) >> AGX_UAT_VA_BITS || (pa + len - 1) >> 42 || (unsigned)cls >= AGX_UAT_CLASS_COUNT)
        return AGX_EINVAL;
    /* plan AU4-4: a firmware-visible class in bank 1 belongs in slot 2 (reached through the shared L2), not in the driver's bank-1 root */
    if ((((gpu_va + len - 1) >> 42) & 1) && agx_uat_slot2_flags(cls) != 0)
        return AGX_EINVAL;
    if (gpu_va < BANK1_ROOT2_HI && gpu_va + len > BANK1_ROOT2_LO) {
        agx_log(uat->os, "agx_uat: map of 0x%llx+0x%llx refused: bank-1 root entry 2 is the shared-L2 slot, not written by the driver (U-13c, "
                "HWQ-A25 addendum 1)\n", (unsigned long long)gpu_va, (unsigned long long)len);
        return AGX_EUNRESOLVED;
    }
    if (uat->fw_live && !replace) {
        /* grow-only (Ruling D-11, review T3 L-1): replacing a valid leaf changes a translation the firmware may hold, and no invalidate
         * that reaches it is proven. Every page is checked first so that a refused map writes nothing and allocates no table. */
        for (uint64_t off = 0; off < len; off += AGX_UAT_PAGE) {
            uint64_t *slot = leaf_slot(uat, gpu_va + off, false);

            if (slot && (*slot & 1)) {
                agx_log(uat->os, "agx_uat: map of 0x%llx refused while the firmware is live: va 0x%llx is already mapped (Ruling D-11)\n",
                        (unsigned long long)gpu_va, (unsigned long long)(gpu_va + off));
                return AGX_EUNRESOLVED;
            }
        }
    }
    for (uint64_t off = 0; off < len; off += AGX_UAT_PAGE) {
        uint64_t va = gpu_va + off;
        uint64_t *slot = leaf_slot(uat, va, true);

        if (!slot)
            return AGX_ENOMEM;
        *slot = agx_uat_pte_encode(pa + off, cls, (va >> 42) & 1); /* p1 comes from the VA, not the caller (D:455) */
        agx_dcache_clean(uat->os, slot, sizeof *slot); /* the DSB after a table store (D:425, D:515) */
    }
    return AGX_OK;
}

_Bool agx_uat_any_mapped(struct agx_uat *uat, uint64_t gpu_va, uint64_t len)
{
    for (uint64_t off = 0; off < len; off += AGX_UAT_PAGE) {
        const uint64_t *slot = leaf_slot(uat, gpu_va + off, false);

        if (slot && (*slot & 1))
            return 1;
    }
    return 0;
}

static uint64_t *s2_slot(const struct agx_uat *uat, uint64_t va);

uint64_t agx_uat_leaf_pa(struct agx_uat *uat, uint64_t gpu_va)
{
    /* SLOTPARK2: a firmware-CPU VA (every render buffer's firmware-side map, band FW9) is in slot 2, the driver's L3 pages under the shared L2; leaf_slot never sees it,
     * so before this every kept render buffer read as unmapped and its slot was dropped at the adopt */
    const uint64_t *slot = uat == NULL ? NULL : agx_fwcpu_va_ok(gpu_va, 1) ? s2_slot(uat, gpu_va) : leaf_slot(uat, gpu_va, false);

    return slot != NULL && (*slot & 1) ? *slot & AGX_UAT_PA_MASK : 0;
}

/* SECNEXT (bank-1 dump, `agxlog -B`): the raw leaf of gpu_va (slot 2 through the shared-L2 L3 pages, else the driver's own tables), 0 when none is mapped. Read only. */
uint64_t agx_uat_leaf_pte(struct agx_uat *uat, uint64_t gpu_va)
{
    const uint64_t *slot;

    if (uat == NULL)
        return 0;
    if (agx_fwcpu_va_ok(gpu_va, 1))
        slot = s2_slot(uat, gpu_va);
    else if (gpu_va >> AGX_UAT_VA_BITS)
        return 0;
    else
        slot = leaf_slot(uat, gpu_va, false);
    return slot != NULL && (*slot & 1) ? *slot : 0;
}

/* Clears the leaf entries; tables stay allocated for reuse. Refused with AGX_EUNRESOLVED, no entry changed, while uat->fw_live is
 * set (Ruling D-11). TLB invalidation is the caller's step
 * (agx_uat_tlb_invalidate), as doUnmap -> TLB (D:425). */
agx_status agx_uat_unmap(struct agx_uat *uat, uint64_t gpu_va, uint64_t len)
{
    if (agx_fwcpu_va_ok(gpu_va, 1))
        return slot2_unmap(uat, gpu_va, len);
    if (!len || !page_aligned(gpu_va | len) || gpu_va >> AGX_UAT_VA_BITS || len >> AGX_UAT_VA_BITS || (gpu_va + len) >> AGX_UAT_VA_BITS)
        return AGX_EINVAL;
    if (uat->fw_live) {
        /* grow-only once the firmware may run: it can hold translations, and the invalidate that would drop them is unproven */
        agx_log(uat->os, "agx_uat: unmap refused while the firmware is live (tlb-invalidate UNRESOLVED, K-02/K-03, Ruling D-11)\n");
        return AGX_EUNRESOLVED;
    }
    for (uint64_t off = 0; off < len; off += AGX_UAT_PAGE) {
        uint64_t *slot = leaf_slot(uat, gpu_va + off, false);

        if (slot) {
            *slot = 0;
            agx_dcache_clean(uat->os, slot, sizeof *slot);
        }
    }
    return AGX_OK;
}

/* The attach path: 0xd08000 != 0, iBoot enabled the MMU. The observation recipe is "keep enabled, adopt, extend"
 *: no config register is written, 0xd0802c is not rewritten and 0xd08000 is
 * not toggled (live replace / disable-and-reprogram is UNPROVEN, no Apple code does it, D:2041-2050, D:2060-2062), iBoot's
 * 0x3680d8 stays live. What is done, in the kext's order (setClientContextID <kext address>, D:1982-1988):
 *   1. adopt iBoot's GPTBAT: its physical base is the value iBoot stored in 0xd0802c (PA >> 14, vendor function @0x4d3c8,
 *      D:1942-1950 [PROVEN]). The kext reads the same address from the `ttbat-phys-addr-base` property (<< 14) and wraps it in a
 *      descriptor of one page (D:1967-1972 [PROVEN code]); that the property equals 0xd0802c is INFERRED (D:2029,
 *      nobody compares them); the observation recommends reading the register for a bare-metal driver (D:2051-2054). INFERRED.
 *   2. write the two record qwords of ctx (2*ctx, 2*ctx+1) straight into that table (mapTaskIdIntoGPTBAT, 20.3 encoding,
 *      D:1973-1981 [PROVEN data flow]); no other qword of the table is written, the page is not zeroed (the kext skips the
 *      zero-fill in this case too, D:1970-1972).
 *   3. the per-context invalidate 0xd08030 = (ctx << 8) | 0, read back (invalidateGPUTTBACache <kext address>, flags
 *      0 as setClientContextID passes them; mechanism PROVEN, D:1982-1988, D:2015-2019). What flags 0 does and whether this is the
 *      branch production takes (the other is a CPU SysOp TLBI, UAT+0xcc == 1) are UNRESOLVED (D:2015-2019, D:2060-2062); the observation
 *      recommends this step for the port (D:2054-2056), so it is code, effect INFERRED.
 * iBoot programs no context (D:1993-1999 [PROVEN]); nothing iBoot mapped must survive for the GFX ASC firmware (D:2003-2008,
 * INFERRED from 23.2 + section 22): the firmware image, init blocks and RTKit buffers are re-mapped through our own contexts. That
 * the table is zero at hand-off is INFERRED (zone allocator zeroing not byte-proven, D:1998-1999, D:2066), so a record that
 * is not zero is treated as reserved: nothing is written and AGX_EUNRESOLVED is returned with the words logged.
 *
 * The CPU access to iBoot's page goes through uat->map_phys/unmap_phys (the core maps no physical memory itself). */
agx_status agx_uat_attach(agx_dev *dev, unsigned ctx)
{
    struct agx_uat *uat = dev->uat;
    uint32_t ttba;
    uint64_t pa, *rec;
    void *table;

    if (!uat || ctx >= AGX_UAT_NCTX)
        return AGX_EINVAL;
    if (!uat->map_phys || !uat->unmap_phys) {
        agx_log(dev->os, "uat: attach to iBoot's GPTBAT needs map_phys/unmap_phys (set after agx_uat_init)\n");
        return AGX_EINVAL;
    }
    /* read-only: the root iBoot installed. Bits 27:0, PA >> 14 (registers.tsv:3907 [PROVEN]) */
    ttba = agx_rd32(dev->os, dev->gfx_base + AGX_MMU_UAT_TTBA_ROOT) & AGX_MMU_UAT_TTBA_ROOT_MASK;
    if (!ttba) {
        /* iBoot stores the table base before it enables the MMU (0x4d3c8 before 0x4d608, D:1942-1950 [PROVEN]) */
        agx_log(dev->os, "uat: MMU enabled but 0xd0802c holds no table base; nothing written\n");
        return AGX_EIO;
    }
    pa = (uint64_t)ttba << AGX_MMU_UAT_TTBA_ROOT_SHIFT;
    table = uat->map_phys(dev->os, pa, AGX_UAT_PAGE); /* one page, as the kext's descriptor (D:1967-1972) */
    if (!table) {
        agx_log(dev->os, "uat: cannot map iBoot's GPTBAT at 0x%llx; nothing written\n", (unsigned long long)pa);
        return AGX_ENOMEM;
    }
    rec = (uint64_t *)table + 2 * ctx;
    if ((rec[0] || rec[1]) && dev->restart_boot) {
        /* Task E, C6 / Q7: this boot follows a successful stop of ours. Our own record is either still there with the same root PAs (candidate A, the
         * pool addresses repeat) or was removed by the stop (valid bit 0 in both qwords, candidate B). Anything else is still reserved. */
        if (rec[0] == agx_uat_ttb(uat, ctx) && rec[1] == agx_uat_ttb1(uat, ctx)) {
            agx_log(dev->os, "uat: ctx %u record 0x%llx 0x%llx is identical to ours (restart after a stop, Q7 candidate A): kept, not rewritten\n", ctx,
                    (unsigned long long)rec[0], (unsigned long long)rec[1]);
            uat->unmap_phys(dev->os, table, AGX_UAT_PAGE);
            agx_log(dev->os, "uat: ctx %u invalidate read back 0x%x\n", ctx,
                    wr_rb(dev, AGX_MMU_UAT_TLB_INVAL, ctx << AGX_MMU_UAT_TLB_INVAL_CTX_SHIFT));
            return AGX_OK;
        }
        if (!((rec[0] | rec[1]) & 1)) {
            agx_log(dev->os, "uat: ctx %u record 0x%llx 0x%llx is invalid (removed by our stop, Q7 candidate B): overwritten\n", ctx,
                    (unsigned long long)rec[0], (unsigned long long)rec[1]);
            rec[0] = rec[1] = 0;
        }
    }
    if (rec[0] || rec[1]) {
        agx_log(dev->os, "uat: iBoot's GPTBAT at 0x%llx already holds ctx %u = 0x%llx 0x%llx (the observation says iBoot "
                "programs none); reserved, nothing written; AGX_EUNRESOLVED\n", (unsigned long long)pa, ctx,
                (unsigned long long)rec[0], (unsigned long long)rec[1]);
        uat->unmap_phys(dev->os, table, AGX_UAT_PAGE);
        return AGX_EUNRESOLVED;
    }
    rec[0] = agx_uat_ttb(uat, ctx);
    rec[1] = agx_uat_ttb1(uat, ctx);
    /* unmap_phys is the visibility point: it makes the two stores reach the GPU (the kext has a DMB here, D:1984-1985),
     * so it runs before the invalidate */
    uat->unmap_phys(dev->os, table, AGX_UAT_PAGE);
    agx_log(dev->os, "uat: ctx %u record installed in iBoot's GPTBAT at 0x%llx\n", ctx, (unsigned long long)pa);
    /* invalidateGPUTTBACache(ctx, 0, 0): written then read back; the read-back value is a status/counter of unknown
     * meaning (D:2017-2019), logged, not compared */
    agx_log(dev->os, "uat: ctx %u invalidate read back 0x%x\n", ctx,
            wr_rb(dev, AGX_MMU_UAT_TLB_INVAL, ctx << AGX_MMU_UAT_TLB_INVAL_CTX_SHIFT));
    return AGX_OK;
}

/* ---- user contexts with their own tables (gate 7) ---- */
agx_status agx_uat_ctx_init(struct agx_uat *cu, const struct agx_uat *base, agx_os *os)
{
    agx_status st;

    if (!cu || !base || !os || !base->root[1])
        return AGX_EINVAL;
    cu->winram_top = base->winram_top;
    st = agx_uat_init(cu, os);
    if (st != AGX_OK)
        return st;
    /* the GPTBAT page of agx_uat_init is not needed (iBoot's table is written); the kernel half is the base's bank-1 root, the same for every context
     * (SPTM sptm_uat_set_ctx_id: ttbr1 root of the global object, the analysis notes) */
    agx_free_coherent(os, cu->gptbat, AGX_UAT_PAGE);
    agx_free_coherent(os, cu->root[1], AGX_UAT_PAGE);
    cu->gptbat = NULL;
    cu->gptbat_pa = 0;
    cu->root[1] = base->root[1];
    cu->root_pa[1] = base->root_pa[1];
    cu->map_phys = base->map_phys;
    cu->unmap_phys = base->unmap_phys;
    return AGX_OK;
}

agx_status agx_uat_ctx_trim(struct agx_uat *cu, unsigned *freed)
{
    unsigned n = 0;

    if (freed != NULL)
        *freed = 0;
    if (cu == NULL || cu->os == NULL || cu->root[0] == NULL)
        return AGX_EINVAL;
    if (cu->fw_live)
        return AGX_EUNRESOLVED;
    for (unsigned t = 0; t < AGX_UAT_ROOT_ENTRIES; t++) {
        uint64_t *pde = cu->pde[0][t];
        uint64_t **leaf = cu->leaf[0][t];
        unsigned left = 0;

        if (pde == NULL || leaf == NULL)
            continue;
        for (unsigned k = 0; k < AGX_UAT_TABLE_ENTRIES; k++) {
            uint64_t *l = leaf[k];
            _Bool empty = 1;

            if (l == NULL)
                continue;
            for (unsigned e = 0; e < AGX_UAT_TABLE_ENTRIES && empty; e++)
                empty = l[e] == 0;
            if (!empty) {
                left++;
                continue;
            }
            pde[k] = 0;
            agx_dcache_clean(cu->os, &pde[k], sizeof pde[k]);
            leaf[k] = NULL;
            agx_free_coherent(cu->os, l, AGX_UAT_PAGE);
            n++;
        }
        if (left == 0) {
            cu->root[0][t] = 0;
            agx_dcache_clean(cu->os, &cu->root[0][t], sizeof cu->root[0][t]);
            cu->pde[0][t] = NULL;
            cu->leaf[0][t] = NULL;
            agx_free_coherent(cu->os, pde, AGX_UAT_PAGE);
            agx_free_coherent(cu->os, (void *)leaf, AGX_UAT_PAGE);
            n += 2;
        }
    }
    if (freed != NULL)
        *freed = n;
    return AGX_OK;
}

/* pool-002: a user context made by agx_uat_ctx_init that is dropped for good (a process's private tables at DestroyProcess): every table page it owns goes back, the root, the
 * PDE / leaf arrays and every leaf, whatever they still map. The bank-1 root is the base's and is not freed. Never on tables a record points at (the caller removed it, or none was installed). */
agx_status agx_uat_ctx_fini(struct agx_uat *cu, unsigned *freed)
{
    unsigned n = 0;

    if (freed != NULL)
        *freed = 0;
    if (cu == NULL || cu->os == NULL)
        return AGX_EINVAL;
    if (cu->fw_live)
        return AGX_EUNRESOLVED;
    if (cu->root[0] == NULL)
        return AGX_OK;
    for (unsigned t = 0; t < AGX_UAT_ROOT_ENTRIES; t++) {
        uint64_t *pde = cu->pde[0][t];
        uint64_t **leaf = cu->leaf[0][t];

        if (leaf != NULL) {
            for (unsigned k = 0; k < AGX_UAT_TABLE_ENTRIES; k++)
                if (leaf[k] != NULL) {
                    agx_free_coherent(cu->os, leaf[k], AGX_UAT_PAGE);
                    n++;
                }
            agx_free_coherent(cu->os, (void *)leaf, AGX_UAT_PAGE);
            n++;
        }
        if (pde != NULL) {
            agx_free_coherent(cu->os, pde, AGX_UAT_PAGE);
            n++;
        }
        cu->pde[0][t] = NULL;
        cu->leaf[0][t] = NULL;
    }
    agx_free_coherent(cu->os, cu->root[0], AGX_UAT_PAGE);
    n++;
    cu->root[0] = NULL;
    cu->root_pa[0] = 0;
    cu->root[1] = NULL;
    cu->root_pa[1] = 0;
    if (freed != NULL)
        *freed = n;
    return AGX_OK;
}

void agx_uat_ctx_record(const struct agx_uat *cu, unsigned ctx, uint64_t rec[2])
{
    rec[0] = agx_uat_ttb(cu, ctx);
    rec[1] = agx_uat_ttb1(cu, ctx);
}

uint64_t agx_uat_tlbi_asid_operand(unsigned ctx)
{
    return (uint64_t)ctx << 48;
}

agx_status agx_uat_ctx_invalidate(agx_dev *dev, unsigned ctx, unsigned inv, uint32_t reg_flags, agx_uat_cpu_tlbi_fn tlbi)
{
    if (!dev || ctx >= AGX_UAT_NCTX)
        return AGX_EINVAL;
    if ((inv & AGX_UAT_INV_REG) != 0)
        agx_log(dev->os, "uat: ctx %u invalidate 0xd08030 = 0x%x read back 0x%x\n", ctx, (ctx << AGX_MMU_UAT_TLB_INVAL_CTX_SHIFT) | reg_flags,
                wr_rb(dev, AGX_MMU_UAT_TLB_INVAL, (ctx << AGX_MMU_UAT_TLB_INVAL_CTX_SHIFT) | reg_flags));
    if ((inv & AGX_UAT_INV_CPU) != 0) {
        if (!tlbi)
            return AGX_EINVAL;
        tlbi(dev->os, agx_uat_tlbi_asid_operand(ctx));
        if (dev->os->tlbi_failed) { /* SECFIX1 F4: the invalidate did not reach the GPU: the removal / install is not done */
            agx_log(dev->os, "uat: ctx %u CPU tlbi FAILED: not done\n", ctx);
            return AGX_EIO;
        }
        agx_log_hot(dev->os, "uat: ctx %u CPU tlbi aside1os operand 0x%llx\n", ctx, (unsigned long long)agx_uat_tlbi_asid_operand(ctx));
    }
    return AGX_OK;
}

/* SECS2 (S3 prep): the invalidate of a reconcile / removal: register AND the CPU tlbi, fail closed (SECFIX1 F4). A GPU whose os has no tlbi_asid hook (TlbiMode 0: the monitor did not answer
 * the probe) cannot make an unmap real, and a hook that reports failure did not either: both are AGX_EIO, never a silent success, and the caller drops / refuses the slot. */
agx_status agx_uat_ctx_invalidate_closed(agx_dev *dev, unsigned ctx)
{
    agx_status st;

    if (!dev || !dev->os)
        return AGX_EINVAL;
    if (!dev->os->tlbi_asid) {
        agx_log(dev->os, "uat: ctx %u invalidate refused: no CPU tlbi hook (fail closed), the unmap is not done\n", ctx);
        return AGX_EIO;
    }
    st = agx_uat_ctx_invalidate(dev, ctx, AGX_UAT_INV_REG | AGX_UAT_INV_CPU, 0, dev->os->tlbi_asid);
    return st == AGX_OK ? AGX_OK : AGX_EIO;
}

/* the SPTM remove step on one GPTBAT record pair: both qwords become (u32)record & ~1 (the valid bit goes, the low address bits stay: informational "non-zero" in leak checks) */
static void ctx_rec_clear_valid(uint64_t rec[2])
{
    rec[0] = (uint32_t)rec[0] & ~1u;
    rec[1] = (uint32_t)rec[1] & ~1u;
}

agx_status agx_uat_ctx_remove(agx_dev *dev, const struct agx_uat *cu, unsigned ctx, unsigned inv, uint32_t reg_flags, agx_uat_cpu_tlbi_fn tlbi)
{
    uint64_t *rec, pa;
    uint32_t ttba;
    void *table;
    bool was_valid;

    if (!dev || !cu || ctx >= AGX_UAT_NCTX_USER || !cu->map_phys || !cu->unmap_phys)
        return AGX_EINVAL;
    ttba = agx_rd32(dev->os, dev->gfx_base + AGX_MMU_UAT_TTBA_ROOT) & AGX_MMU_UAT_TTBA_ROOT_MASK;
    if (!ttba)
        return AGX_EIO;
    pa = (uint64_t)ttba << AGX_MMU_UAT_TTBA_ROOT_SHIFT;
    table = cu->map_phys(dev->os, pa, AGX_UAT_PAGE);
    if (!table)
        return AGX_ENOMEM;
    rec = (uint64_t *)table + 2 * ctx;
    if (!rec[0] && !rec[1]) { /* task E: nothing there: nothing written, no invalidate */
        cu->unmap_phys(dev->os, table, AGX_UAT_PAGE);
        return AGX_OK;
    }
    was_valid = ((rec[0] | rec[1]) & 1) != 0;
    ctx_rec_clear_valid(rec);
    cu->unmap_phys(dev->os, table, AGX_UAT_PAGE); /* the visibility point, as in the install */
    agx_log(dev->os, "uat: ctx %u record removed from GPTBAT 0x%llx (it was %s)\n", ctx, (unsigned long long)pa, was_valid ? "valid" : "not valid");
    return agx_uat_ctx_invalidate(dev, ctx, inv, reg_flags, tlbi);
}

agx_status agx_uat_ctx_install(agx_dev *dev, const struct agx_uat *cu, unsigned ctx, unsigned inv, uint32_t reg_flags, agx_uat_cpu_tlbi_fn tlbi)
{
    uint64_t want[2], *rec, pa;
    uint32_t ttba;
    void *table;
    agx_status st;

    if (!dev || !cu || !cu->root[0] || ctx == 0 || ctx >= AGX_UAT_NCTX_USER || !cu->map_phys || !cu->unmap_phys)
        return AGX_EINVAL;
    ttba = agx_rd32(dev->os, dev->gfx_base + AGX_MMU_UAT_TTBA_ROOT) & AGX_MMU_UAT_TTBA_ROOT_MASK;
    if (!ttba)
        return AGX_EIO;
    pa = (uint64_t)ttba << AGX_MMU_UAT_TTBA_ROOT_SHIFT;
    table = cu->map_phys(dev->os, pa, AGX_UAT_PAGE);
    if (!table)
        return AGX_ENOMEM;
    agx_uat_ctx_record(cu, ctx, want);
    rec = (uint64_t *)table + 2 * ctx;
    if ((rec[0] || rec[1]) && !(rec[0] == want[0] && rec[1] == want[1]) && !((dev->restart_boot || dev->invalid_ctx_rec_free) && !((rec[0] | rec[1]) & 1))) { /* restart_boot / attach: an invalidated record is the one our stop (the earlier host instance's detach) removed, free */
        if (!(inv & AGX_UAT_INV_REPLACE)) {
            agx_log(dev->os, "uat: GPTBAT ctx %u already holds 0x%llx 0x%llx; not replaced (knob replace off)\n", ctx, (unsigned long long)rec[0],
                    (unsigned long long)rec[1]);
            cu->unmap_phys(dev->os, table, AGX_UAT_PAGE);
            return AGX_EUNRESOLVED;
        }
        /* SPTM sptm_uat_remove_ctx_id: both records become (u32)record & ~1, then the invalidate */
        ctx_rec_clear_valid(rec);
        cu->unmap_phys(dev->os, table, AGX_UAT_PAGE);
        st = agx_uat_ctx_invalidate(dev, ctx, inv, reg_flags, tlbi);
        if (st != AGX_OK)
            return st;
        table = cu->map_phys(dev->os, pa, AGX_UAT_PAGE);
        if (!table)
            return AGX_ENOMEM;
        rec = (uint64_t *)table + 2 * ctx;
    }
    rec[0] = want[0];
    rec[1] = want[1];
    cu->unmap_phys(dev->os, table, AGX_UAT_PAGE); /* the visibility point, the kext's DMB */
    agx_log(dev->os, "uat: ctx %u record 0x%016llx 0x%016llx installed in GPTBAT 0x%llx\n", ctx, (unsigned long long)want[0],
            (unsigned long long)want[1], (unsigned long long)pa);
    return agx_uat_ctx_invalidate(dev, ctx, inv, reg_flags, tlbi);
}

agx_status agx_uat_program(agx_dev *dev)
{
    struct agx_uat *uat = dev->uat;

    if (!uat)
        return AGX_EINVAL;
    /* step 3, the kext's guard: setupMMUConfig runs its whole config block only when 0xd08000 == 0 (D:416, D:1226-1228;
     * byte-verified cbz, D:1963-1966 [PROVEN]). Nonzero = iBoot ran its enable path (0xd08000 |= 1) and its
     * 0x3680d8 in 0xd08014/18 is live; the kext leaves every config register alone and only adds a GPTBAT record in
     * iBoot's table: agx_uat_attach (D:1959-1992, D:2043-2045). Which production boots take this path is INFERRED (D:1233-1235);
     * re-enabling can stall the GPU (D:517) */
    if (agx_rd32(dev->os, dev->gfx_base + AGX_MMU_UAT_MMU_ENABLE))
        return agx_uat_attach(dev, AGX_UAT_CTX_FW);
    if (dev->restart_boot && !dev->restart_uat_full_ok) {
        /* Task E, A10 / Q6: after a stop the MMU enable word reads 0 (a GFX power cycle cleared it). The full programming path below has never run on
         * hardware ("re-enabling can stall the GPU", D:517): off unless the build flag AGX_STOP_UAT_FULL=1 allows it. Nothing is written. */
        agx_log(dev->os, "uat: restart after a stop: 0xd08000 reads 0 (a power cycle or a GFX reset pulse cleared the MMU enable) and the full programming path has never run on hardware (A10, Q6): refused, nothing written "
                "(build with AGX_STOP_UAT_FULL=1 to try it)\n");
        return AGX_EUNRESOLVED;
    }
    /* step 5 (D:418), steps 6-9, step 10 last (D:423) */
    wr_rb(dev, AGX_MMU_UAT_TTBA_ROOT,
          (uint32_t)(uat->gptbat_pa >> AGX_MMU_UAT_TTBA_ROOT_SHIFT) & AGX_MMU_UAT_TTBA_ROOT_MASK);
    for (size_t i = 0; i < sizeof uat_cfg / sizeof uat_cfg[0]; i++)
        wr_rb(dev, uat_cfg[i].off, uat_cfg[i].value);
    if (!(wr_rb(dev, AGX_MMU_UAT_MMU_ENABLE, AGX_MMU_UAT_MMU_ENABLE_VALUE) & 1)) {
        agx_log(dev->os, "uat: MMU enable did not read back\n");
        return AGX_EIO;
    }
    /* step 11: the context record, word 0 = bank-0 root, word 1 = bank-1 root (D:424, D:1263-1264 [PROVEN]),
     * then the barrier */
    uat->gptbat[2 * AGX_UAT_CTX_FW] = agx_uat_ttb(uat, AGX_UAT_CTX_FW);
    uat->gptbat[2 * AGX_UAT_CTX_FW + 1] = agx_uat_ttb1(uat, AGX_UAT_CTX_FW);
    agx_dcache_clean(dev->os, &uat->gptbat[2 * AGX_UAT_CTX_FW], 16);
    return AGX_OK;
}

agx_status agx_uat_tlb_invalidate(agx_dev *dev, unsigned ctx)
{
    if (ctx >= AGX_UAT_NCTX)
        return AGX_EINVAL;
    /* D:1287-1290: no caller of invalidateGPUTTBACache in the boot KC, flags UNRESOLVED; D:1299-1300: the live
     * CPU TLBI path is PROVEN on the AP side, its reach into the GPU caches UNRESOLVED */
    agx_log(dev->os, "uat: AGX_EUNRESOLVED K-02 K-03 TLB invalidate of ctx %u: 0xd08030 flags and TLBI reach\n", ctx);
    return AGX_EUNRESOLVED;
}

/* floor(log2(x)) + 1, 0 for 0; portable (no compiler builtin) */
static unsigned bitlen64(uint64_t x)
{
    unsigned n = 0;

    while (x) {
        n++;
        x >>= 1;
    }
    return n;
}

/* The SPTM flush routine vendor function as operands only, see agx_uat.h. The loop head re-tests `bytes < 0x8000` every iteration
 * (vendor monitor code), so the remainder after a 0x200000-page chunk takes the page form. Pass 1 counts the steps, pass 2 fills them, so a
 * refusal leaves steps untouched. */
unsigned agx_uat_tlbi_encode(unsigned asid, uint64_t va, uint64_t bytes, struct agx_tlbi_step *steps, unsigned max)
{
    const uint64_t max_pages = 0x200000; /* umin at vendor monitor code [PROVEN] */
    unsigned n = 0;

    if (!steps || !bytes || (bytes & (AGX_UAT_PAGE - 1)) || (va & (AGX_UAT_PAGE - 1)) || asid > 0x3f || va + bytes < va)
        return 0;
    for (int pass = 0; pass < 2; pass++) {
        uint64_t v = va, left = bytes;

        n = 0;
        while (left) {
            uint64_t xt, adv;
            enum agx_tlbi_op op;

            if (left < 0x8000) {
                /* one 16 KiB page: ubfx x8,x20,#12,#44; orr x0,x8,x22 (0xb736c-0xb7370) */
                op = AGX_TLBI_VALE1OSNXS;
                xt = ((uint64_t)asid << 48) | ((v >> 12) & ((1ULL << 44) - 1));
                adv = AGX_UAT_PAGE;
            } else {
                uint64_t npages = left >> 14, scale, e, units;

                if (npages > max_pages)
                    npages = max_pages;
                /* scale = (62 - clz(npages - 1)) / 5 = (bitlen(npages - 1) - 2) / 5, npages == 2 gives 0 (0xb73bc-0xb73d0) */
                scale = npages == 2 ? 0 : (bitlen64(npages - 1) - 2) / 5;
                e = 5 * scale + 1;
                units = (npages + (1ULL << e) - 1) >> e;
                xt = ((uint64_t)asid << 48) | (1ULL << 47) | (scale << 44) | ((units - 1) << 39) | ((v >> 14) & ((1ULL << 37) - 1));
                op = AGX_TLBI_RVALE1OSNXS;
                adv = npages << 14;
            }
            if (pass == 1) {
                steps[n].op = op;
                steps[n].xt = xt;
            }
            n++;
            if (pass == 0 && n > max)
                return 0;
            v += adv;
            left -= adv;
        }
    }
    return n;
}

/* ---- Secure-unmap MemDesc ring, plan AU3-2 (header agx_uat.h) ---- */
/* A8-SWITCH (final-review-4 L-1; design note A8-SWITCH (b)): the shared-L2 view is a map_phys mapping, no-cache on Windows. Whether a
 * compare-and-swap, an exclusive pair or an LSE atomic is defined on that memory type is UNRESOLVED (S-1), so the view gets aligned 64-bit
 * volatile loads and stores and shl2_dsb, a full-system DSB (__dsb, WDK 10.0.28000 km/crt/arm64intr.h:53 [PROVEN]), and nothing else: no
 * read-modify-write, no clean (nothing of a non-cacheable store sits in the PE's caches, INFERRED). */
#ifdef AGX_HOST_TEST
void (*agx_uat_host_dsb_hook)(void);
#endif
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
static void memdesc_dmb(void) { __dmb(_ARM64_BARRIER_ISH); }
static void shl2_dsb(void) { __dsb(_ARM64_BARRIER_SY); }
#else
static void memdesc_dmb(void) { __sync_synchronize(); }
static void shl2_dsb(void)
{
    __sync_synchronize();
#ifdef AGX_HOST_TEST
    if (agx_uat_host_dsb_hook)
        agx_uat_host_dsb_hook(); /* host tests only: a foreign store that lands right after ours */
#endif
}
#endif
static uint64_t shl2_load(const uint64_t *shl2, unsigned i) { return ((const volatile uint64_t *)shl2)[i]; }
static void shl2_store(uint64_t *shl2, unsigned i, uint64_t v) { ((volatile uint64_t *)shl2)[i] = v; }

static void md_put(uint8_t *b, unsigned off, uint64_t v, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        b[off + i] = (uint8_t)(v >> (8 * i));
}

static uint32_t md_get32(const uint8_t *b, unsigned off)
{
    return (uint32_t)b[off] | (uint32_t)b[off + 1] << 8 | (uint32_t)b[off + 2] << 16 | (uint32_t)b[off + 3] << 24;
}

static bool md_in_band(uint64_t va)
{
    return va > AGX_MEMDESC_BAND_LO && va < AGX_MEMDESC_BAND_HI;
}

void agx_memdesc_entry_unmap(uint64_t va, uint32_t ctx, unsigned page_shift, uint8_t byte_2b1, uint8_t out[AGX_MEMDESC_ENT_BYTES])
{
    if (!out)
        return;
    for (unsigned i = 0; i < AGX_MEMDESC_ENT_BYTES; i++)
        out[i] = 0;
    md_put(out, 0x00, va, 8);
    md_put(out, 0x08, 0, 4); /* arg >> 12, 0 for an unmap */
    md_put(out, 0x0c, ctx, 4);
    if (page_shift >= 14 && page_shift <= 29)
        md_put(out, 0x10, (uint64_t)1 << (page_shift - 14), 2); /* 64-bit shift: MSVC C4334 under /WX; value <= 0x8000 */
    md_put(out, 0x12, (md_in_band(va) && !(byte_2b1 & 1)) ? 2 : 0, 2);
}

bool agx_memdesc_handshake_applies(uint64_t va, uint8_t map58)
{
    return md_in_band(va) && !(map58 & 8);
}

agx_status agx_memdesc_push(void *ring, const uint8_t entry[AGX_MEMDESC_ENT_BYTES], bool *kick)
{
    uint8_t *r = ring;
    uint32_t rd, wr;

    if (!r || !entry || !kick)
        return AGX_EINVAL;
    rd = md_get32(r, AGX_MEMDESC_HDR_READ);
    wr = md_get32(r, AGX_MEMDESC_HDR_WRITE);
    if (rd >= AGX_MEMDESC_N || wr >= AGX_MEMDESC_N)
        return AGX_EINVAL;
    if (((wr + 1) & 0xff) == rd)
        return AGX_EAGAIN;
    *kick = ((wr - rd) & 0xc0) == 0xc0;
    for (unsigned i = 0; i < AGX_MEMDESC_ENT_BYTES; i++)
        r[AGX_MEMDESC_ENT_OFF + wr * AGX_MEMDESC_ENT_BYTES + i] = entry[i];
    memdesc_dmb();
    md_put(r, AGX_MEMDESC_HDR_WRITE, (wr + 1) & 0xff, 4);
    return AGX_OK;
}

bool agx_memdesc_empty(const void *ring)
{
    const uint8_t *r = ring;
    uint32_t rd, wr;

    if (!r)
        return false;
    rd = md_get32(r, AGX_MEMDESC_HDR_READ);
    wr = md_get32(r, AGX_MEMDESC_HDR_WRITE);
    return rd < AGX_MEMDESC_N && wr < AGX_MEMDESC_N && rd == wr;
}

/* ---- The firmware CPU's slot-2 VA rule (plan AU4-1, U-13b); the facts are at the declarations in agx_uat.h ---- */

bool agx_fwcpu_va_ok(uint64_t va, uint64_t len)
{
    if (len == 0 || va < AGX_FWCPU_SLOT2_BASE || va >= AGX_FWCPU_SLOT2_END)
        return false;
    return len <= AGX_FWCPU_SLOT2_END - va; /* no va + len, so no wrap */
}

uint64_t agx_fwcpu_init_va(uint64_t word)
{
    return 0xfffff00000000000ull | (word & 0xfffffffffffull); /* orr x8,x8,#0xfffff00000000000 at 0xfffffc00000214b8 [PROVEN] */
}

uint64_t agx_fwcpu_reply_va(uint64_t addr44)
{
    uint64_t v = addr44 & 0xfffffffffffull;

    return (v & (1ull << 43)) ? v | ~0xfffffffffffull : v; /* sbfx x22,x8,#0,#44 at 0xfffffc00000382fc [PROVEN] */
}

/* ---- The shared L2 helpers (plan AU4-2, U-13c); the facts are at the declarations in agx_uat.h ---- */

agx_status agx_uat_shl2_index(uint64_t va, unsigned *idx)
{
    if (!idx || !agx_fwcpu_va_ok(va, 1))
        return AGX_EINVAL;
    *idx = (unsigned)((va >> 25) & 0x7ff); /* sptm vendor function [PROVEN] */
    return AGX_OK;
}

uint64_t agx_uat_shl2_table_desc(uint64_t l3_pa)
{
    if (!l3_pa || (l3_pa & 0x3fff) || l3_pa >= (1ull << 41)) /* PA 0 is refused: driver fail-closed policy */
        return 0;
    return (l3_pa & 0x1fffffff000ull) | 3; /* sptm b9f68:60 [PROVEN] */
}

uint64_t agx_uat_root2_desc_sptm(uint64_t shl2_pa)
{
    /* PA 0 refused: driver fail-closed policy; whether the SPTM itself refuses 0 is UNRESOLVED */
    if (!shl2_pa || (shl2_pa & 0x3fff) || shl2_pa >= (1ull << 47))
        return 0;
    return (shl2_pa & 0xfffffffff000ull) | 3; /* sptm vendor monitor code [PROVEN] */
}

uint64_t agx_uat_root2_desc_fwcpu(uint64_t shl2_pa)
{
    /* PA 0 refused [PROVEN]: the firmware never writes root entry 2 for S2xG == 0 (cbz at armfw 0x43fa0, case 6 at 0x41eb4-0x41f04) */
    if (!shl2_pa || (shl2_pa & 0x3fff) || shl2_pa >= (1ull << 47))
        return 0;
    return shl2_pa | 0x00200000000004cbull; /* armfw 0x43fbc-0x43fd4 and 0x41eec-0x41f04 [PROVEN] */
}

void agx_fwcpu_root_expect(uint64_t bptp, uint64_t s2xg, uint64_t q[3])
{
    q[0] = bptp + 0x4403;                                  /* armfw 0x584-0x61c [PROVEN] */
    q[1] = 0;                                              /* no writer of root entry 1 found [UNRESOLVED] */
    q[2] = s2xg ? agx_uat_root2_desc_fwcpu(s2xg) : 0;
}

agx_status agx_uat_shl2_link(uint64_t *shl2, uint64_t va, uint64_t l3_pa, bool *installed)
{
    unsigned idx;
    uint64_t want, cur;

    if (!installed)
        return AGX_EINVAL;
    *installed = false;
    if (!shl2 || agx_uat_shl2_index(va, &idx) != AGX_OK)
        return AGX_EINVAL;
    want = agx_uat_shl2_table_desc(l3_pa);
    if (!want)
        return AGX_EINVAL;
    cur = shl2_load(shl2, idx);
    if (cur == want)
        return AGX_OK;
    if (cur != 0)
        return AGX_EUNRESOLVED; /* never change an Apple-owned entry; the question is the same as HWQ-A25 addendum 2 */
    /* A8-SWITCH: a plain store, the barrier, then the read-back; a value somebody else stored after ours is refused and left as it is */
    shl2_store(shl2, idx, want);
    shl2_dsb();
    *installed = true; /* our descriptor was stored: a table walker may have seen it, whatever the read-back says */
    if (shl2_load(shl2, idx) != want)
        return AGX_EUNRESOLVED; /* stored, then overwritten by somebody else (installed stays true); the value there is left as it is */
    return AGX_OK;
}

/* ---- The slot-2 map path (plan AU4-4, U-13b, U-13c); contract at agx_uat_map / agx_uat_unmap / agx_uat_shl2_unlink_all in agx_uat.h ---- */

uint32_t agx_uat_slot2_flags(enum agx_uat_class cls)
{
    switch (cls) {
    case AGX_UAT_CLASS_SHARED_RW: return 0x3; /* T1, E4: allocFirmwareData :491, :654 [PROVEN, VR4 Q3] */
    case AGX_UAT_CLASS_FWBUF_RW:  return 0xb; /* T2 :627 [PROVEN, VR4 Q3] */
    case AGX_UAT_CLASS_FWBUF_RO:  return 0x9; /* CFG :642, RECORD, BLOCK createFWGPUMapping(buf, 0, 8) [PROVEN, VR4 Q3] */
    case AGX_UAT_CLASS_FW_MMIO:   return 0x7; /* region 17, configureDevice:433 [PROVEN, VR4 Q4] */
    default:                      return 0;   /* class (a), (a-neg), (b'), (d): no decoded kext firmware path, never in slot 2 */
    }
}

static unsigned s2_l2(uint64_t va) { return (unsigned)((va >> 25) & 0x7ff); } /* sptm vendor function [PROVEN] */
static unsigned s2_l3(uint64_t va) { return (unsigned)((va >> 14) & 0x7ff); }

/* the descriptor the driver wrote into shared-L2 entry i, 0 when it linked nothing there */
static uint64_t s2_mine(const struct agx_uat *uat, unsigned i)
{
    return (uat->shl2_l3 && uat->shl2_l3[i]) ? agx_uat_shl2_table_desc(uat->shl2_l3_pa[i]) : 0;
}

static uint64_t *s2_slot(const struct agx_uat *uat, uint64_t va)
{
    unsigned i = s2_l2(va);

    return (uat->shl2_l3 && uat->shl2_l3[i]) ? &uat->shl2_l3[i][s2_l3(va)] : NULL;
}

/* geometry of a slot-2 request: 16 KiB aligned VA, PA and length, length nonzero, the range inside slot 2, the PA range below 2^42 */
static bool s2_geometry_ok(uint64_t va, uint64_t pa, uint64_t len)
{
    return len && page_aligned(va | pa | len) && agx_fwcpu_va_ok(va, len) && !(pa >> 42) && !((pa + len - 1) >> 42);
}

/* one bit per shared-L2 entry: set when this very call allocated the L3 page (a page from an earlier call is never freed here) */
#define S2_NEW_WORDS (AGX_UAT_SHL2_ENTRIES / 64)
#define S2_NEW_GET(m, i) (((m)[(i) / 64] >> ((i) % 64)) & 1)
#define S2_NEW_SET(m, i) ((m)[(i) / 64] |= 1ULL << ((i) % 64))

/* frees the L3 pages of [i0, i1] that this call allocated and has not linked, whatever the shared entry holds now (the entry itself is never
 * changed: a foreign value there is somebody else's and stays) */
static void s2_drop_new(struct agx_uat *uat, const uint64_t *mine_new, unsigned i0, unsigned i1)
{
    for (unsigned i = i0; i <= i1; i++) {
        if (S2_NEW_GET(mine_new, i) && uat->shl2_l3[i]) {
            agx_free_coherent(uat->os, uat->shl2_l3[i], AGX_UAT_PAGE);
            uat->shl2_l3[i] = NULL;
            uat->shl2_l3_pa[i] = 0;
        }
    }
}

static agx_status slot2_map(struct agx_uat *uat, uint64_t va, uint64_t pa, uint64_t len, enum agx_uat_class cls)
{
    uint32_t flags = agx_uat_slot2_flags(cls);
    unsigned i0, i1;
    uint64_t mine_new[S2_NEW_WORDS] = {0};

    if (!s2_geometry_ok(va, pa, len) || (unsigned)cls >= AGX_UAT_CLASS_COUNT || flags == 0)
        return AGX_EINVAL;
    if (!uat->shl2 || !uat->shl2_pa) {
        agx_log(uat->os, "agx_uat: slot-2 map of 0x%llx needs the shared L2 view (gfx-shared-l2-region-base, U-13c); nothing written\n",
                (unsigned long long)va);
        return AGX_EUNRESOLVED;
    }
    i0 = s2_l2(va);
    i1 = s2_l2(va + len - 1);
    /* 1. every shared-L2 entry of the range is zero or the driver's own descriptor; else nothing is written for the whole range */
    for (unsigned i = i0; i <= i1; i++) {
        uint64_t e = shl2_load(uat->shl2, i);

        if (e != s2_mine(uat, i)) {
            agx_log(uat->os, "agx_uat: shared-L2 entry 0x%x = 0x%llx is not the driver's: map of 0x%llx refused, the entry is never changed (U-13c, "
                    "HWQ-A25 (2))\n", i, (unsigned long long)e, (unsigned long long)va);
            return AGX_EUNRESOLVED;
        }
    }
    /* 2. grow-only while the firmware is live (Ruling D-11) */
    if (uat->fw_live) {
        for (uint64_t off = 0; off < len; off += AGX_UAT_PAGE) {
            const uint64_t *slot = s2_slot(uat, va + off);

            if (slot && (*slot & 1)) {
                agx_log(uat->os, "agx_uat: map of 0x%llx refused while the firmware is live: va 0x%llx is already mapped (Ruling D-11)\n",
                        (unsigned long long)va, (unsigned long long)(va + off));
                return AGX_EUNRESOLVED;
            }
        }
    }
    /* 3. the mirrors, then every missing L3 page, before anything is linked: a failure links nothing */
    if (!uat->shl2_l3) {
        uint64_t pa1, pa2;

        uat->shl2_l3 = table_alloc(uat, &pa1);
        uat->shl2_l3_pa = table_alloc(uat, &pa2);
        if (!uat->shl2_l3 || !uat->shl2_l3_pa) {
            agx_free_coherent(uat->os, uat->shl2_l3, AGX_UAT_PAGE);
            agx_free_coherent(uat->os, uat->shl2_l3_pa, AGX_UAT_PAGE);
            uat->shl2_l3 = NULL;
            uat->shl2_l3_pa = NULL;
            return AGX_ENOMEM;
        }
    }
    for (unsigned i = i0; i <= i1; i++) {
        uint64_t l3_pa = 0;
        uint64_t *l3;

        if (uat->shl2_l3[i])
            continue;
        l3 = table_alloc(uat, &l3_pa);
        if (l3 && !agx_uat_shl2_table_desc(l3_pa)) {
            agx_log(uat->os, "agx_uat: L3 page at PA 0x%llx cannot be linked into the shared L2 (needs a PA below 2^41)\n", (unsigned long long)l3_pa);
            agx_free_coherent(uat->os, l3, AGX_UAT_PAGE);
            l3 = NULL;
        }
        if (!l3) {
            s2_drop_new(uat, mine_new, i0, i1);
            return AGX_ENOMEM;
        }
        agx_dcache_clean(uat->os, l3, AGX_UAT_PAGE); /* the empty table is visible before its link */
        uat->shl2_l3[i] = l3;
        uat->shl2_l3_pa[i] = l3_pa;
        S2_NEW_SET(mine_new, i);
    }
    /* 4. link the new (still empty) L3 pages into their zero entries */
    for (unsigned i = i0; i <= i1; i++) {
        bool installed;
        agx_status st;

        /* only a page linked by an earlier call whose descriptor is still in the entry skips the link; everything else goes through
         * agx_uat_shl2_link, which re-reads the entry right before its store and refuses a foreign value (the entry may have been written
         * since step 1, while the L3 pages were allocated) and reads its own store back. AGX_OK with installed false means the entry already
         * names our page: that is linked, the page stays */
        if (!S2_NEW_GET(mine_new, i) && shl2_load(uat->shl2, i) == s2_mine(uat, i))
            continue;
        st = agx_uat_shl2_link(uat->shl2, AGX_FWCPU_SLOT2_BASE + ((uint64_t)i << 25), uat->shl2_l3_pa[i], &installed);
        if (st != AGX_OK) {
            if (installed) {
                /* stored, then overwritten (read-back): a table walker may already have followed our descriptor, so the L3 page is never
                 * freed, not even before fw_live (A8-SWITCH fix 1, M-1); the driver forgets it and the page is leaked on purpose.
                 * A9-L1 (design note A9-L1): the OS layer is told too (agx_keep_coherent), so its own teardown (the glue's
                 * agx_os_wdm_free_all, which runs before fw_live) skips the block; without that the promise held for this file only */
                agx_log(uat->os, "agx_uat: shared-L2 entry 0x%x was overwritten after the driver's store during the map of 0x%llx (%d); L3 page PA 0x%llx kept (leaked), not freed\n",
                        i, (unsigned long long)va, (int)st, (unsigned long long)uat->shl2_l3_pa[i]);
                agx_keep_coherent(uat->os, uat->shl2_l3[i], AGX_UAT_PAGE);
                uat->shl2_l3[i] = NULL;
                uat->shl2_l3_pa[i] = 0;
            } else {
                agx_log(uat->os, "agx_uat: shared-L2 entry 0x%x changed under the map of 0x%llx (%d); nothing written to it\n", i,
                        (unsigned long long)va, (int)st);
                s2_drop_new(uat, mine_new, i, i); /* never linked: entry i is somebody else's now; a page of an earlier call stays */
            }
            if (i < i1)
                s2_drop_new(uat, mine_new, i + 1, i1); /* the entries linked before stay linked and empty, the driver's own */
            return st;
        }
        (void)installed; /* A8-SWITCH: no clean of the view; agx_uat_shl2_link ended with its DSB */
    }
    /* 5. the leaves: the SPTM live leaf of the class's flags, bank 1 (VA bit 42 of every slot-2 VA is set; nG form INFERRED, HWQ-A18 add. 5) */
    for (uint64_t off = 0; off < len; off += AGX_UAT_PAGE) {
        uint64_t *slot = s2_slot(uat, va + off);

        if (agx_uat_pte_live(pa + off, flags, true, slot) != AGX_OK)
            return AGX_EINVAL; /* not reached: flags and pa were checked above */
        agx_dcache_clean(uat->os, slot, sizeof *slot);
    }
    return AGX_OK;
}

static agx_status slot2_unmap(struct agx_uat *uat, uint64_t va, uint64_t len)
{
    if (!len || !page_aligned(va | len) || !agx_fwcpu_va_ok(va, len))
        return AGX_EINVAL;
    if (uat->fw_live) {
        agx_log(uat->os, "agx_uat: unmap refused while the firmware is live (tlb-invalidate UNRESOLVED, K-02/K-03, Ruling D-11)\n");
        return AGX_EUNRESOLVED;
    }
    for (uint64_t off = 0; off < len; off += AGX_UAT_PAGE) {
        uint64_t *slot = s2_slot(uat, va + off);

        if (slot) {
            *slot = 0;
            agx_dcache_clean(uat->os, slot, sizeof *slot);
        }
    }
    return AGX_OK;
}

agx_status agx_uat_shl2_unlink_all(struct agx_uat *uat)
{
    if (!uat)
        return AGX_EINVAL;
    if (uat->fw_live) {
        agx_log(uat->os, "agx_uat: shared-L2 links kept while the firmware is live (Ruling D-11)\n");
        return AGX_EUNRESOLVED;
    }
    if (!uat->shl2 || !uat->shl2_l3)
        return AGX_OK;
    for (unsigned i = 0; i < AGX_UAT_SHL2_ENTRIES; i++) {
        uint64_t mine = s2_mine(uat, i), cur;

        if (!mine)
            continue;
        /* A8-SWITCH: load, then only the driver's own descriptor is stored back to 0, the barrier, the read-back; no compare-and-swap and no
         * clean on the no-cache view */
        cur = shl2_load(uat->shl2, i);
        if (cur == mine) {
            shl2_store(uat->shl2, i, 0);
            shl2_dsb();
            cur = shl2_load(uat->shl2, i);
            if (cur != 0)
                agx_log(uat->os, "agx_uat: shared-L2 entry 0x%x changed under the unlink (0x%llx); left as it is\n", i, (unsigned long long)cur);
        } else {
            agx_log(uat->os, "agx_uat: shared-L2 entry 0x%x is no longer the driver's (0x%llx); left as it is\n", i, (unsigned long long)cur);
        }
        uat->shl2_l3[i] = NULL; /* forgotten, not freed by the core; NOT kept by the glue: its pre-live free-all releases it (design erratum A10-TEXT, final-review-6 L-1) */
        uat->shl2_l3_pa[i] = 0;
    }
    shl2_dsb();
    return AGX_OK;
}
