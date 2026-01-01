// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* See agx_fwinit.h for the provenance key. */
#include "agx_fwinit.h"
#include "agx_dvfs.h"
#include "agx_mm.h"
#include "agx_winram.h"
#include <string.h>

/* ---- 1. firmware image row ---- */

/* M5 Pro: chip class 0x18 (g17s) is INFERRED medium-high; its sub-variant is UNRESOLVED (HWQ-A1) and so is the row it takes (HWQ-A2).
 * Accepted pairs: chip 0x18/0x19 with sub 1, 3, 4; chip 0x1a with sub 1, 2. ,
 * [PROVEN].  Tags: g17s a010, g17c a000, g17d a020 (the
 * tag->chip pairing is by banner order only [INFERRED, weak]). */
static const agx_fw_row rows[] = {
    {"g17s", AGX_FW_CHIP_G17S, AGX_FW_SUB_A0, "a010"},
    {"g17s", AGX_FW_CHIP_G17S, AGX_FW_SUB_B0, "a010"},
    {"g17s", AGX_FW_CHIP_G17S, AGX_FW_SUB_B1, "a010"},
    {"g17c", AGX_FW_CHIP_G17C, AGX_FW_SUB_A0, "a000"},
    {"g17c", AGX_FW_CHIP_G17C, AGX_FW_SUB_B0, "a000"},
    {"g17c", AGX_FW_CHIP_G17C, AGX_FW_SUB_B1, "a000"},
    {"g17d", AGX_FW_CHIP_G17D, AGX_FW_SUB_A0, "a020"},
    {"g17d", AGX_FW_CHIP_G17D, AGX_FW_SUB_A1, "a020"},
};

agx_status agx_fwinit_select_row(uint32_t chip_id, uint32_t subvariant, const agx_fw_row **out)
{
    if (chip_id == AGX_FW_CHIP_UNKNOWN || chip_id == AGX_FW_CHIP_G17G)
        return AGX_EUNRESOLVED;
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        if (rows[i].chip_id == chip_id && rows[i].subvariant == subvariant) {
            *out = &rows[i];
            return AGX_OK;
        }
    }
    return AGX_EINVAL;
}

/* ---- 2. the 25-qword block ---- */

agx_status agx_fwinit_build(const agx_fwinit_params *p, uint64_t block[AGX_INIT_QWORDS])
{
    if (p->role >= 2)
        return AGX_EINVAL;
    /* every qword is assigned: 0 where the kext writes nothing (qwords 2, 19, 20 and the unused one of 22/23/24,
     *) */
    for (int i = 0; i < AGX_INIT_QWORDS; i++)
        block[i] = 0;
    block[AGX_INIT_Q_MAGIC] = p->init_magic ? p->init_magic : AGX_INIT_MAGIC;
    block[AGX_INIT_Q_RECORD_AREA] = p->record_area_fwva;
    block[AGX_INIT_Q_SHARED_STATE] = p->shared_state_fwva;
    block[AGX_INIT_Q_TUNING] = p->tuning_fwva;
    block[AGX_INIT_Q_HOSTMAP_ROLE] = AGX_INIT_HOSTMAP_FLAG | p->role;
    for (int i = 0; i < AGX_INIT_GART_QWORDS; i++)
        block[AGX_INIT_Q_GART_FIRST + i] = p->gart[i];
    block[AGX_INIT_Q_FLAGS] = p->flags_fwva;
    if (p->role == 0) {
        block[AGX_INIT_Q_REGION_E730] = p->region_e730_fwva;
        block[AGX_INIT_Q_REGION_780] = 0;
        block[AGX_INIT_Q_REGION_A8] = 0;
    } else {
        block[AGX_INIT_Q_REGION_E730] = 0; /* the kext stores 0 for role 1 [PROVEN] */
        block[AGX_INIT_Q_REGION_780] = p->region_780_fwva;
        block[AGX_INIT_Q_REGION_A8] = p->region_a8_fwva;
    }
    return AGX_OK;
}

/* little-endian store of n bytes at byte offset off of a block (the 13-qword GART block, the state and config blocks) */
static void le_put(void *blk, unsigned off, uint64_t v, unsigned n)
{
    uint8_t *b = blk;

    for (unsigned i = 0; i < n; i++)
        b[off + i] = (uint8_t)(v >> (8 * i));
}

/* Field values of SharedGartTableBacking::initGartInfo (field rows), :1751-1752 (globals)
 * [PROVEN values, field names INFERRED].  The object is copied from +0x18, so byte offset = object offset - 0x18. */
#define GART_OBJ_BASE 0x18
#define GART_PAGE_SIZE 0x1000        /* _agxk_gart_page_size 0xca51fb4, 4 KiB [PROVEN] */
#define GART_PAGE_SHIFT 0x0c         /* _agxk_gart_page_shift 0xca51fb0 [PROVEN] */
#define GART_ATTR0 0x0e0e0803u       /* +0x1b u32 *(<kext address>) [PROVEN] */
#define GART_U8_1F 0x24              /* +0x1f u8 [PROVEN] */
#define GART_U16_20 0x40             /* +0x20 u16 [PROVEN] */
#define GART_COUNT 1ULL              /* +0x24/+0x44/+0x64 u64 *(<kext address>) [PROVEN] */
#define GART_IDX_MASK_L0 0x3f000000000ULL /* +0x34 u64, bits 41:36 [PROVEN] */
#define GART_IDX_MASK_L1 0xffe000000ULL   /* +0x54 u64, bits 35:25 [PROVEN] */
#define GART_IDX_MASK_L2 0x1ffc000ULL     /* +0x74 u64, bits 24:14 [PROVEN] */
#define GART_ATTR1 0x190e0e08u       /* +0x3c u32 *(<kext address>) [PROVEN] */
#define GART_ATTR2 0x0e0e0e08u       /* +0x5c u32 *(<kext address>) [PROVEN] */
/* The level mask u64 at +0x2c/+0x4c/+0x6c = *(u64*)<kext address> = 0x000003ffffffc000: slice bytes
 * 00 c0 ff ff ff 03 00 00, one 16-byte `ldr q0, [x8, #0x7d0]` with the count at 0x71537d0, and the union of the
 * three per-level index masks above.  observation (run-640bb6a4b5d2427c)
 * corrected the earlier 0x3fffffc000 / 0x3ffffc000 readings (field row), :1784-1796 (13-row table),
 * :1798-1800 (names) [PROVEN].  Qwords 9, 13, 17 therefore end in the low dword 0x3ff. */
#define GART_MASK_LO 0xffffc000u     /* [PROVEN] */
#define GART_MASK_HI 0x3ffu          /*; q9 :1787, q13 :1791, q17 :1795 (CORRECTED) [PROVEN] */

agx_status agx_fwinit_gart_build(uint8_t page_shift_global, uint64_t gart[AGX_INIT_GART_QWORDS])
{
    uint64_t mask = ((uint64_t)GART_MASK_HI << 32) | GART_MASK_LO;
    uint64_t pg;

    if (page_shift_global > 15) /* the u16 fields +0x22/+0x42/+0x62 hold 1 << shift only up to 15 */
        return AGX_EINVAL;
    pg = 1ULL << page_shift_global;
    for (int i = 0; i < AGX_INIT_GART_QWORDS; i++)
        gart[i] = 0;
    le_put(gart, 0x18 - GART_OBJ_BASE, GART_PAGE_SIZE, 2);
    le_put(gart, 0x1a - GART_OBJ_BASE, GART_PAGE_SHIFT, 1);
    le_put(gart, 0x1b - GART_OBJ_BASE, GART_ATTR0, 4);
    le_put(gart, 0x1f - GART_OBJ_BASE, GART_U8_1F, 1);
    le_put(gart, 0x20 - GART_OBJ_BASE, GART_U16_20, 2);
    le_put(gart, 0x22 - GART_OBJ_BASE, pg, 2);      /* +0x22, +0x42, +0x62 u16 1 << pageShiftGlobal  */
    le_put(gart, 0x42 - GART_OBJ_BASE, pg, 2);
    le_put(gart, 0x62 - GART_OBJ_BASE, pg, 2);
    le_put(gart, 0x40 - GART_OBJ_BASE, pg >> 3, 2); /* +0x40, +0x60 u16 that >> 3                  */
    le_put(gart, 0x60 - GART_OBJ_BASE, pg >> 3, 2);
    le_put(gart, 0x24 - GART_OBJ_BASE, GART_COUNT, 8);
    le_put(gart, 0x44 - GART_OBJ_BASE, GART_COUNT, 8);
    le_put(gart, 0x64 - GART_OBJ_BASE, GART_COUNT, 8);
    le_put(gart, 0x2c - GART_OBJ_BASE, mask, 8);
    le_put(gart, 0x4c - GART_OBJ_BASE, mask, 8);
    le_put(gart, 0x6c - GART_OBJ_BASE, mask, 8);
    le_put(gart, 0x34 - GART_OBJ_BASE, GART_IDX_MASK_L0, 8);
    le_put(gart, 0x54 - GART_OBJ_BASE, GART_IDX_MASK_L1, 8);
    le_put(gart, 0x74 - GART_OBJ_BASE, GART_IDX_MASK_L2, 8);
    le_put(gart, 0x3c - GART_OBJ_BASE, GART_ATTR1, 4);
    le_put(gart, 0x5c - GART_OBJ_BASE, GART_ATTR2, 4);
    /* +0x78 u64 0: explicit zero, the array is already zero */
    return AGX_OK;
}

/* ---- 3. firmware data allocation ---- */

#define E(cpu, gpu, sz) {(cpu), (gpu), (sz)}

/* Table 1, true store order from the disassembly (the static analysis scrambles it) [PROVEN] */
const agx_fwinit_entry agx_fwinit_t1[AGX_FWINIT_T1_ENTRIES] = {
    E(0x2c0, 0x308, 0x2850),  /*  0  :1618 */
    E(0x2c8, 0x310, 0xc18),   /*  1  :1619 */
    E(0x2d0, 0x318, 0x1048),  /*  2  :1620 */
    E(0x2d8, 0x320, 0xe10),   /*  3  :1621 */
    E(0x2e0, 0x328, 0x126b0), /*  4  :1622 */
    E(0x2e8, 0x330, 0x68),    /*  5  :1623 */
    E(0x2f0, 0x338, 0x800),   /*  6  :1624 */
    E(0x2f8, 0x340, 0),       /*  7  :1625 accel vt+0xf88 = getSizeOfFWBRNTable = 0 [PROVEN byte-exact] */
    E(0x300, 0x348, 0x88),    /*  8  :1626 */
    E(0x438, 0x440, 0x1800),  /*  9  :1627 */
    E(0x410, 0x418, 0x1800),  /* 10  :1628 */
    E(0x3e8, 0x3f0, 0x1800),  /* 11  :1629 */
    E(0x3c0, 0x3c8, 0x1800),  /* 12  :1630 */
    E(0x4d8, 0x4e0, 0x1800),  /* 13  :1631 */
    E(0x4b0, 0x4b8, 0x1800),  /* 14  :1632 */
    E(0x488, 0x490, 0x1800),  /* 15  :1633 */
    E(0x460, 0x468, 0x1800),  /* 16  :1634 */
    E(0x578, 0x580, 0x1800),  /* 17  :1635 */
    E(0x550, 0x558, 0x1800),  /* 18  :1636 */
    E(0x528, 0x530, 0x1800),  /* 19  :1637 */
    E(0x500, 0x508, 0x1800),  /* 20  :1638 */
    E(0xa78, 0xa98, 0x4c0),   /* 21  :1639 role-0 state block -> qword 3 */
    E(0xad0, 0xad8, 0x4000),  /* 22  :1640 */
    E(0xba8, 0xbc8, 0x4c0),   /* 23  :1641 role-1 state block (allocated, role 1 not booted) */
    E(0xc00, 0xc08, 0x4000),  /* 24  :1642 role-1 partner of 22 */
};

/* Table 2 [PROVEN byte level]; the observation prints two columns, entries 0-18 left, 19-37 right */
const agx_fwinit_entry agx_fwinit_t2[AGX_FWINIT_T2_ENTRIES] = {
    E(0x428, 0x430, 0x30),    /*  0 */
    E(0x400, 0x408, 0x30),    /*  1 */
    E(0x3d8, 0x3e0, 0x30),    /*  2 */
    E(0x3b0, 0x3b8, 0x30),    /*  3 */
    E(0x4c8, 0x4d0, 0x30),    /*  4 */
    E(0x4a0, 0x4a8, 0x30),    /*  5 */
    E(0x478, 0x480, 0x30),    /*  6 */
    E(0x450, 0x458, 0x30),    /*  7 */
    E(0x568, 0x570, 0x30),    /*  8 */
    E(0x540, 0x548, 0x30),    /*  9 */
    E(0x518, 0x520, 0x30),    /* 10 */
    E(0x4f0, 0x4f8, 0x30),    /* 11 */
    E(0xac0, 0xac8, 0x30),    /* 12 */
    E(0xcb0, 0xcc0, 0xe730),  /* 13 -> qword 22, role 0 */
    E(0xcb8, 0xcc8, 0x780),   /* 14 -> qword 23, role 1 */
    E(0xaa8, 0xab0, 0x20),    /* 15 -> qword 21, role 0 */
    E(0xae0, 0xb20, 0x30),    /* 16 */
    E(0xae8, 0xb28, 0x1b0),   /* 17 */
    E(0xaf0, 0xb30, 0x30),    /* 18 */
    E(0xaf8, 0xb38, 0x30),    /* 19 */
    E(0xb00, 0xb40, 0x4800),  /* 20 */
    E(0xb08, 0xb48, 0x28800), /* 21 */
    E(0xa90, 0xaa0, 0x79800), /* 22 */
    E(0xb10, 0xb50, 0x9000),  /* 23 */
    E(0xb18, 0xb58, 0x4800),  /* 24 */
    E(0xbd8, 0xbe0, 0x20),    /* 25 -> qword 21, role 1 */
    E(0xc10, 0xc50, 0x30),    /* 26 */
    E(0xc18, 0xc58, 0x1b0),   /* 27 */
    E(0xc20, 0xc60, 0x30),    /* 28 */
    E(0xc28, 0xc68, 0x30),    /* 29 */
    E(0xc30, 0xc70, 0x4800),  /* 30 */
    E(0xc38, 0xc78, 0x28800), /* 31 */
    E(0xbc0, 0xbd0, 0x79800), /* 32 */
    E(0xc40, 0xc80, 0x9000),  /* 33 */
    E(0xc48, 0xc88, 0x4800),  /* 34 */
    E(0xbf0, 0xbf8, 0x30),    /* 35 */
    E(0x388, 0x390, 0xa8),    /* 36 -> qword 24, role 1 */
    E(0x398, 0x3a0, 0x8),     /* 37 */
};

const agx_fwinit_entry agx_fwinit_cfg = E(0x378, 0x380, 0x1ca0); /* [PROVEN] */
const agx_fwinit_entry agx_fwinit_e4 = E(0xf80, 0xf78, 0xe4);    /* [PROVEN] */

static uint64_t round_up(uint64_t v, uint64_t a)
{
    return (v + a - 1) & ~(a - 1);
}

/* offset[i] = (offset[i-1] + size[i-1] + 0x3f) & ~0x3f; the resource is the page-rounded total
 *.  A size-0 entry (table 1 entry 7) therefore takes no 64-byte slot: the running offset is
 * already 64-aligned, so the rule adds nothing and the next entry gets the same offset says the same
 * ("entry 7 packs to zero length (entry 8 follows immediately)", the kext allocates on and does not stop there).  No
 * special case in the loop, and the entry keeps its own GPU-out slot value (= entry 8's). */
static uint64_t pack(uint32_t (*bytes)(unsigned, _Bool), unsigned n, _Bool fw1, uint32_t *off)
{
    uint64_t at = 0;

    for (unsigned i = 0; i < n; i++) {
        off[i] = (uint32_t)at;
        at = round_up(at + bytes(i, fw1), AGX_FWINIT_SUB_ALIGN);
    }
    return round_up(at, AGX_FWINIT_PAGE);
}

uint32_t agx_fwinit_t1_bytes(unsigned entry, _Bool fw1)
{
    if (entry >= AGX_FWINIT_T1_ENTRIES)
        return 0;
    return fw1 && entry == AGX_FWINIT_T1_HW ? AGX_FWINIT_T1_HW_BYTES_FW1 : agx_fwinit_t1[entry].size;
}

uint32_t agx_fwinit_t2_bytes(unsigned entry, _Bool fw1)
{
    if (entry >= AGX_FWINIT_T2_ENTRIES)
        return 0;
    return fw1 && entry == AGX_FWINIT_T2_780 ? AGX_FWINIT_T2_780_BYTES_FW1 : agx_fwinit_t2[entry].size;
}

/* explicit zero-fill: the kext bzeroes the shared-data tables and relies on the VM layer for the
 * IOBuffers; the agx_os contract says zeroed, a port does not depend on it */
static void zero_buf(const agx_fwinit_buf *b)
{
    uint8_t *p = b->va;

    for (size_t i = 0; i < b->bytes; i++)
        p[i] = 0;
}

static agx_status alloc_buf(agx_os *os, agx_fwinit_buf *b, size_t bytes, uint64_t fwva)
{
    b->bytes = bytes;
    b->fwva = fwva;
    b->va = agx_alloc_coherent(os, bytes, AGX_FWINIT_PAGE, &b->pa);
    if (!b->va)
        return AGX_ENOMEM;
    zero_buf(b);
    agx_dcache_clean(os, b->va, bytes);
    return AGX_OK;
}

/* alloc_buf, or the adoption of a surviving buffer (fw->adopt_pa): the memory is the firmware's live data and must not be touched */
static agx_status get_buf(agx_dev *dev, struct agx_fwinit *fw, agx_fwinit_buf *b, size_t bytes, uint64_t fwva, unsigned idx)
{
    if (fw->adopt_pa == NULL)
        return alloc_buf(dev->os, b, bytes, fwva);
    if (dev->os->adopt_coherent == NULL)
        return AGX_EUNRESOLVED;
    b->bytes = bytes;
    b->fwva = fwva;
    b->pa = fw->adopt_pa[idx];
    b->va = b->pa ? dev->os->adopt_coherent(dev->os, b->pa, bytes) : NULL;
    return b->va ? AGX_OK : AGX_ENOMEM;
}

static void free_buf(agx_os *os, agx_fwinit_buf *b)
{
    if (b->va)
        agx_free_coherent(os, b->va, b->bytes);
    b->va = NULL;
}

/* AU4-3: the kext class of each firmware resource (see struct agx_fwres_kext in agx_fwinit.h for the sources, all PROVEN). */
static const struct agx_fwres_kext res_kext[AGX_FWRES_COUNT] = {
    [AGX_FWRES_T1] = {AGX_UAT_CLASS_SHARED_RW, 0x3, 0x20900000084ULL, 9},   /* allocFirmwareData kext code */
    [AGX_FWRES_T2] = {AGX_UAT_CLASS_FWBUF_RW, 0xb, 0x800000084ULL, 8},      /* :627 */
    [AGX_FWRES_CFG] = {AGX_UAT_CLASS_FWBUF_RO, 0x9, 0x10800000084ULL, 8},   /* :642 */
    [AGX_FWRES_E4] = {AGX_UAT_CLASS_SHARED_RW, 0x3, 0x20900000084ULL, 9},   /* :654 */
    [AGX_FWRES_RECORD] = {AGX_UAT_CLASS_FWBUF_RO, 0x9, 0x10800000005ULL, 8}, /* ba83a8 store <kext address> */
    [AGX_FWRES_BLOCK] = {AGX_UAT_CLASS_FWBUF_RO, 0x9, 0x10800000005ULL, 8},  /* ba83a8 store <kext address> */
};

agx_status agx_fwinit_alloc(agx_dev *dev, struct agx_fwinit *fw)
{
    agx_os *os = dev->os;
    uint64_t bytes[AGX_FWRES_COUNT], fwva[AGX_FWRES_COUNT];
    /* plan AU4-4, A8-MM: [next free VA, end) of the fwinit parts of gart ranges 8 and 9; agx_mm_map owns the rest of range 8 and the middle of range 9
     * (from AGX_MM_FW8_MAP_BASE / AGX_MM_FW9_MAP_BASE) and the RTKit buffers take range 9 from AGX_MM_FW9_RTKIT_BASE */
    uint64_t at8 = fw->params.va8_base ? fw->params.va8_base : AGX_MM_FW8_BASE, end8 = AGX_MM_FW8_MAP_BASE;
    uint64_t at9 = fw->params.va9_base ? fw->params.va9_base : AGX_MM_FW9_BASE, end9 = AGX_MM_FW9_MAP_BASE;
    agx_status st = AGX_OK;

    if (fw->role != 0) {
        agx_log(os, "agx_fwinit: role %u not booted: the 3D/TA/CL path needs role 0 only\n",
                fw->role);
        return AGX_EUNRESOLVED;
    }
    bytes[AGX_FWRES_T1] = pack(agx_fwinit_t1_bytes, AGX_FWINIT_T1_ENTRIES, fw->params.fw1_present, fw->t1_off);
    bytes[AGX_FWRES_T2] = pack(agx_fwinit_t2_bytes, AGX_FWINIT_T2_ENTRIES, fw->params.fw1_present, fw->t2_off);
    bytes[AGX_FWRES_CFG] = round_up(agx_fwinit_cfg.size, AGX_FWINIT_PAGE);
    bytes[AGX_FWRES_E4] = round_up(agx_fwinit_e4.size, AGX_FWINIT_PAGE);
    bytes[AGX_FWRES_RECORD] = AGX_FWINIT_BLOCK_BYTES;
    bytes[AGX_FWRES_BLOCK] = AGX_FWINIT_BLOCK_BYTES;
    if (((at8 | at9) & (AGX_FWINIT_PAGE - 1)) || at8 < AGX_MM_FW8_BASE || at8 >= end8 || at9 < AGX_MM_FW9_BASE || at9 >= end9) {
        agx_log(os, "agx_fwinit: VA bases 0x%llx / 0x%llx not 16 KiB aligned inside the fwinit parts of kext gart ranges 8 / 9\n", (unsigned long long)at8,
                (unsigned long long)at9);
        return AGX_EINVAL;
    }
    for (int i = 0; i < AGX_FWRES_COUNT; i++) {
        uint64_t *at = res_kext[i].gart_range == 8 ? &at8 : &at9, end = res_kext[i].gart_range == 8 ? end8 : end9;

        if (bytes[i] > end - *at) {
            agx_log(os, "agx_fwinit: buffer %d (0x%llx bytes) does not fit gart range %u from 0x%llx\n", i, (unsigned long long)bytes[i],
                    (unsigned)res_kext[i].gart_range, (unsigned long long)*at);
            return AGX_EINVAL;
        }
        fwva[i] = *at;
        *at += bytes[i];
    }
    /* the role-1 init block: range 8 right after the role-0 block (driver placement, INFERRED like the rest of the range) */
    if (fw->params.fw1_present && AGX_FWINIT_BLOCK_BYTES > end8 - at8) {
        agx_log(os, "agx_fwinit: the role-1 init block does not fit gart range 8 from 0x%llx\n", (unsigned long long)at8);
        return AGX_EINVAL;
    }

    for (int i = 0; i < AGX_FWRES_COUNT && st == AGX_OK; i++)
        st = get_buf(dev, fw, &fw->res[i], (size_t)bytes[i], fwva[i], (unsigned)i);
    if (st == AGX_OK && fw->params.fw1_present) {
        st = get_buf(dev, fw, &fw->block1, AGX_FWINIT_BLOCK_BYTES, at8, AGX_FWRES_COUNT);
        if (st == AGX_OK)
            st = agx_winram_dev_check(dev, fw->block1.pa, fw->block1.bytes);
    }
    if (st == AGX_OK) {
        /* S1-B: every firmware buffer must be Windows-owned RAM below the top of the memory map
         * (the glue's bound; 0 = not supplied, unchecked). A PA above the top names a carve-out the
         * invariant forbids: refuse before any buffer is mapped and before ASC RUN, never answer
         * with or map an uncovered page. */
        for (int i = 0; i < AGX_FWRES_COUNT && st == AGX_OK; i++) {
            st = agx_winram_dev_check(dev, fw->res[i].pa, fw->res[i].bytes);
            if (st != AGX_OK)
                agx_log(os, "agx_fwinit: buffer %d PA 0x%llx+0x%llx outside Windows-owned RAM (top 0x%llx): refused before any map "
                            "or ASC RUN (S1-B)\n", i, (unsigned long long)fw->res[i].pa, (unsigned long long)fw->res[i].bytes,
                        (unsigned long long)dev->winram_top);
        }
    }
    if (st != AGX_OK) {
        agx_fwinit_free(dev, fw);
        return st;
    }

    {
        uint64_t t1 = fw->res[AGX_FWRES_T1].fwva, t2 = fw->res[AGX_FWRES_T2].fwva;

        fw->params.role = fw->role;
        fw->params.record_area_fwva = fw->res[AGX_FWRES_RECORD].fwva;
        fw->params.shared_state_fwva = t1 + fw->t1_off[AGX_FWINIT_T1_STATE_ROLE0];
        fw->params.tuning_fwva = fw->res[AGX_FWRES_CFG].fwva;
        fw->params.flags_fwva = t2 + fw->t2_off[AGX_FWINIT_T2_FLAGS_ROLE0];
        fw->params.region_e730_fwva = t2 + fw->t2_off[AGX_FWINIT_T2_E730];
        fw->params.region_780_fwva = t2 + fw->t2_off[AGX_FWINIT_T2_780];
        fw->params.region_a8_fwva = t2 + fw->t2_off[AGX_FWINIT_T2_A8];
    }
    for (int i = 0; i < AGX_INIT_GART_QWORDS; i++)
        fw->params.gart[i] = fw->gart[i];
    fw->record_cursor = 0;
    return AGX_OK;
}

/* ---- 3b. the role-0 0x4c0 state block and the 0x1ca0 config block, observation.3 ---- */

/* The GPU VA the kext reads back from a table entry's GPU-out slot: resource GPU base + packed offset
 * (`**gpu_slot = base + offset` [PROVEN]; convertGPUVAToFWVA is the identity). */
static uint64_t t1_va(const struct agx_fwinit *fw, unsigned entry) { return fw->res[AGX_FWRES_T1].fwva + fw->t1_off[entry]; }
static uint64_t t2_va(const struct agx_fwinit *fw, unsigned entry) { return fw->res[AGX_FWRES_T2].fwva + fw->t2_off[entry]; }

/* The shared-data directory written by AGXArmFirmware::initFirmwareSharedData 0x8b942ac into the role-0 block (blk0 =
 * fw+0xa78 CPU VA), the byte-exact store list of (disasm 0x8b942c4-0x8b943ec [PROVEN]): each value is the
 * content of the named fw slot, i.e. the GPU VA of the table entry whose GPU-out slot it is (slot -> entry from the tables
 * above). Offsets and values as the observation gives them. */
static const struct { uint16_t off; uint8_t t1_entry; } state_t1_ptrs[] = {
    {0x000, 0}, /* fw+0x308: entry 0, the 0x2850 block */
    {0x008, 7}, /* fw+0x340: entry 7, the FWBRN table (size 0, so the same VA as entry 8) */
    {0x010, 8}, /* fw+0x348: entry 8 */
    /* +0x254..+0x274 = fw+0x310/0x318/0x320/0x330/0x338 = entries 1, 2, 3, 5, 6 (entry 4's fw+0x328 goes to the role-1 block
     * only, blk1+0x481, not written: role 1 is not booted). The observation gives the range and five values, not the stride: 8 is
     * INFERRED (0x254 + 4 * 8 = 0x274). The qwords are unaligned. */
    {0x254, 1}, {0x25c, 2}, {0x264, 3}, {0x26c, 5}, {0x274, 6},
};
#define STATE_T2_OFF 0x200 /* = *(fw+0xaa0) = the GPU-out slot of table 2 entry 22 {0xa90, 0xaa0, 0x79800}, AGX_FWINIT_T2_STATE200_ROLE0; role 1's blk1+0x200 =
                            * *(fw+0xbd0) = entry 32, not booted. [PROVEN bytes, 0x8b94384-0x8b943d0]: the 0x79800 blocks, NOT the 0x20 flag
                            * blocks (entries 15 / 25, GPU-out fw+0xab0 / fw+0xbe0, which reach the firmware through init qword 21): 24.3's "(the 0x20 partner
                            * blocks)" is wrong. */
#define STATE_ZERO_250 0x250       /* "+0x250 = 0", width not given: u32 is the only width that fits before the qword at +0x254 (INFERRED) */
#define STATE_HIST_FF 0x3e0        /* initFirmwareData: byte 0xff (DM context-switch histogram mask) */
#define STATE_HIST_FIRST 0x3e1     /* "+0x3e1..+0x461 ~ 0, ~17 qwords": 17 qwords from +0x3e1, extent INFERRED; ends below the
                                    * firmware-written counters at +0x471 / +0x479 */
#define STATE_HIST_QWORDS 17

/* initFirmwareData's resource pointers and mode. +0x2f8 = 0. */
static void build_state(struct agx_fwinit *fw)
{
    uint8_t *b = (uint8_t *)fw->res[AGX_FWRES_T1].va + fw->t1_off[AGX_FWINIT_T1_STATE_ROLE0];
    const agx_fwinit_state_in *in = &fw->params.state;

    for (size_t i = 0; i < sizeof state_t1_ptrs / sizeof state_t1_ptrs[0]; i++)
        le_put(b, state_t1_ptrs[i].off, t1_va(fw, state_t1_ptrs[i].t1_entry), 8);
    le_put(b, STATE_T2_OFF, t2_va(fw, AGX_FWINIT_T2_STATE200_ROLE0), 8);
    le_put(b, STATE_ZERO_250, 0, 4);
    le_put(b, 0x2d0, in->dsid_fwva, 8);
    for (unsigned i = 0; i < 4; i++)
        le_put(b, 0x2d8 + 8 * i, in->obj_fwva[i], 8);
    if (fw->params.ksm.pbd_gpu) { /* kext: +0x2d8 = GPU VA, +0x2e0 = FW VA of the PB descriptor table */
        le_put(b, 0x2d8, fw->params.ksm.pbd_gpu, 8);
        le_put(b, 0x2e0, fw->params.ksm.pbd_fwva, 8);
    }
    if (fw->params.ksm.uma_gpu) { /* kext: +0x2e8 = GPU VA, +0x2f0 = FW VA of the UMA descriptor table */
        le_put(b, 0x2e8, fw->params.ksm.uma_gpu, 8);
        le_put(b, 0x2f0, fw->params.ksm.uma_fwva, 8);
    }
    le_put(b, 0x2f8, 0, 8);
    le_put(b, 0x304, in->gvdm_mode, 4);
    le_put(b, STATE_HIST_FF, 0xff, 1);
    for (unsigned i = 0; i < STATE_HIST_QWORDS; i++)
        le_put(b, STATE_HIST_FIRST + 8 * i, 0, 8);
}

/* The config single (CPU slot fw+0x378) Fields written with no value in the observation (+0x88 = "locked this+0xf28/f24
 * value", the ASC perf-state table +0xa84..+0xb58, whatever setupConfig stores from the gpu-* properties) are not written. */
static void build_cfg(struct agx_fwinit *fw)
{
    uint8_t *c = fw->res[AGX_FWRES_CFG].va;
    const agx_fwinit_cfg_in *in = &fw->params.cfg;

    le_put(c, 0x2c, in->accel_6e0, 4);
    le_put(c, 0x30, in->accel_6b0 & 1, 4);
    le_put(c, 0x34, (in->accel_6b0 >> 1) & 1, 4); /* VR 2 S3 <kext address>-0x6858 [PROVEN] */
    le_put(c, 0x38, fw->params.fw1_absent && !fw->params.fw1_present ? 1 : (in->accel_6b9 >> 2) & 1, 4); /* VR 2 S3, same range [PROVEN]; fw1_absent: agx_fwinit.h */
    le_put(c, 0x66, 1, 4); /* initFirmwareData kext: (accel[0x1c870] & 3) == 0 -> 1 on macOS. Role 0 F:0x6780 runs the quiesce half of
                            * recovery (type 6 to GFX1, worker event 0x1000000) only when this is non-zero; with 0 the resume half ran alone and
                            * GFX1 never left its polls (recover-research-consult.md) */
    le_put(c, 0x40, 120, 4);                      /* VR 2 S3 <kext address> [PROVEN]; the keepalive words +0x1c3c/+0x1c40 (100) are INFERRED and
                                                   * the host cookie +0x1c99 (AU1-7) are NOT written */
    if (in->accel_6dc != 0) { /* "(if != 0)" */
        le_put(c, 0x98, (uint32_t)in->accel_6dc, 4);
        le_put(c, 0xb0, (uint32_t)in->accel_6dc, 4);
    }
    le_put(c, 0xa0, 0, 8); /* "+0xa0 = 0", qword width INFERRED (a zero into the zero-filled block either way) */
    for (unsigned i = 0; i < 5; i++) /* "+0xa08..+0xa28 = 0": 5 qwords, width INFERRED */
        le_put(c, 0xa08 + 8 * i, 0, 8);
    for (unsigned i = 0; i < 3; i++)
        le_put(c, 0x9a0 + 8 * i, in->accel_115f8[i], 8);
    le_put(c, 0x9cc, 0, 4); /* initFirmwareData: `str wzr` family, u32 width INFERRED from wzr */
    if (fw->params.dvfs_caps && fw->params.pwr_fill && agx_pwrblk_valid(&fw->params.pwr)) { /* agx_dvfs.h: the controller's caps */
        (void)agx_dvfs_fill_cfg(c, fw->params.pwr.max_state);
        if (fw->params.dvfs_lim1_off) /* no AFR table: the domain-1 limiter must stay off (agx_dvfs.h, F1:0x1a9c8) */
            agx_dvfs_fill_afr_lim_off(c);
    }
    if (fw->params.pwr_idle_off && fw->params.fw1_present && fw->params.fw1_pwrctl) /* agx_dvfs.h: GPU idle power-off per job */
        (void)agx_dvfs_fill_idle_off(c, fw->params.idle_off_ms, fw->params.fender_off_ms, fw->params.early_wake_ms);
}

/* ---- 3b2. kext init words of the e730 / 0x780 / flag regions, VR 3 V-4 (initFirmwareData <kext address>, :525-529 [PROVEN]) ----
 * FUN_24140 reads **(e730+0xe720) unconditionally once it runs (fw 24140:19-22), FUN_306c copies e730+0xe714 (306c:80), FUN_23b68 tests
 * flags+0x4 (23b68:7-10). Flag word 0 (the trace enable, fw 306c:8) and the power-off word +0x10 stay 0. Both table-2 entries are
 * allocated for both roles, so the words are written regardless of the role (the kext writes both regions in one init). */
static void build_init_words(struct agx_fwinit *fw)
{
    uint8_t *e730 = (uint8_t *)fw->res[AGX_FWRES_T2].va + fw->t2_off[AGX_FWINIT_T2_E730];
    uint8_t *e780 = (uint8_t *)fw->res[AGX_FWRES_T2].va + fw->t2_off[AGX_FWINIT_T2_780];

    le_put(e730, 0x8, 0, 4);
    le_put(e730, 0xe714, 1, 4);
    le_put(e730, 0xe71c, 0, 4);
    if (fw->params.fw1_present) { /* kext 363.3.1 kext, the macOS values (agx_fwinit.h AGX_FWINIT_R1_*) */
        le_put(e730, 0xe720, t2_va(fw, AGX_FWINIT_T2_780) + AGX_FWINIT_R1_SEM_FW1, 8);
        le_put(e780, AGX_FWINIT_R1_SEM_FW1, 1, 4);
        le_put(e780, AGX_FWINIT_R1_PEER_FW1, t2_va(fw, AGX_FWINIT_T2_E730) + 0xe71c, 8);
        if (fw->params.fw1_pwrctl) /* agx_fwinit.h fw1_pwrctl */
            le_put((uint8_t *)fw->res[AGX_FWRES_T1].va + fw->t1_off[0], AGX_FWINIT_BLK0_FW_PWRCTL, 1, 4);
        if (fw->params.hw_afr)
            le_put((uint8_t *)fw->res[AGX_FWRES_T1].va + fw->t1_off[AGX_FWINIT_T1_HW], AGX_FWINIT_HW_AFR, fw->params.hw_afr, 4);
    } else {
        le_put(e730, 0xe720, t2_va(fw, AGX_FWINIT_T2_780) + AGX_FWINIT_R1_SEM_OLD, 8);
        le_put(e780, AGX_FWINIT_R1_SEM_OLD, fw->params.fw1_absent ? 0 : 1, 4); /* 0: the role-0 power-up step does not wait for GFX1 (agx_fwinit.h fw1_absent) */
        le_put(e780, AGX_FWINIT_R1_PEER_OLD, t2_va(fw, AGX_FWINIT_T2_E730) + 0xe71c, 8);
    }
    le_put((uint8_t *)fw->res[AGX_FWRES_T2].va + fw->t2_off[AGX_FWINIT_T2_FLAGS_ROLE0], 0x4, 1, 4);
    le_put((uint8_t *)fw->res[AGX_FWRES_T2].va + fw->t2_off[AGX_FWINIT_T2_FLAGS_ROLE1], 0x4, 1, 4);
}

/* ---- 3b3. the role-1 state block and init block (params.fw1_present), agx_fwinit.h "the role-1 firmware" ---- */

static void build_state1(struct agx_fwinit *fw)
{
    uint8_t *b = (uint8_t *)fw->res[AGX_FWRES_T1].va + fw->t1_off[AGX_FWINIT_T1_STATE_ROLE1];

    le_put(b, 0x000, t1_va(fw, 0), 8);                            /* kext: *(fw+0x310), the shared 0x2850 block */
    le_put(b, 0x008, t1_va(fw, AGX_FWINIT_T1_FWBRN), 8);          /* *(fw+0x348) */
    le_put(b, 0x010, t1_va(fw, 8), 8);                            /* *(fw+0x350) */
    le_put(b, STATE_T2_OFF, t2_va(fw, AGX_FWINIT_T2_STATE200_ROLE1), 8); /* *(fw+0xbd8), table 2 entry 32 */
    le_put(b, STATE_ZERO_250, 0, 4);
    le_put(b, AGX_FWINIT_BLK1_HW, t1_va(fw, AGX_FWINIT_T1_HW), 8); /* *(fw+0x330), the power block */
    le_put(b, 0x2d8, fw->params.ksm.pbd_gpu ? fw->params.ksm.pbd_gpu : fw->params.state.obj_fwva[0], 8); /* :173: blk0's +0x2d8; GFX1 writes it to register 0x10218 (F1:0x9c7c:1147) */
    le_put(b, 0x2e8, fw->params.ksm.uma_gpu ? fw->params.ksm.uma_gpu : fw->params.state.obj_fwva[2], 8); /* :175: blk0's +0x2e8; GFX1 reads it (F1:0x9c7c:1485) for register 0x14000 */
    le_put(b, 0x2f8, 0, 8);                                       /* :176 */
    le_put(b, 0x300, fw->params.blk0_300, 4); /* :188 accel+0x1151c: no input in this driver, 0 unless the blk0_300 knob gives it (agx_fwinit.h) */
}

/* the role-1 init block (kext): qword 3 = blk1 (fw+0xbd0), 4 = the config block (fw+0x388), 21 = the role-1 flag
 * region (fw+0xbe8), 5 = 0x100000001, 23 = the role-1 region (fw+0xcd0, table 2 entry 14), 24 = the 0xa8 region (fw+0x398, entry 36); qword 1,
 * the GART qwords and the magic as role 0's; 22 = 0 */
static agx_status build_block1(agx_dev *dev, struct agx_fwinit *fw)
{
    agx_fwinit_params p = fw->params;
    agx_status st;

    p.role = 1;
    p.shared_state_fwva = t1_va(fw, AGX_FWINIT_T1_STATE_ROLE1);
    p.flags_fwva = t2_va(fw, AGX_FWINIT_T2_FLAGS_ROLE1);
    p.region_780_fwva = t2_va(fw, AGX_FWINIT_T2_780);
    p.region_a8_fwva = t2_va(fw, AGX_FWINIT_T2_A8);
    zero_buf(&fw->block1);
    st = agx_fwinit_build(&p, (uint64_t *)fw->block1.va);
    agx_dcache_clean(dev->os, fw->block1.va, fw->block1.bytes);
    return st;
}

/* ---- 3c. the region table of the 0x2850 block (table 1 entry 0), VR S1 / V-1 [PROVEN layout, agx_fwinit.h] ---- */

/* the +0x08 word of entry i: 0 for an absent region, for i == 41, and when base, length or flags bit 0 say "no mapping"
 * (<kext address>); the caller's fwva otherwise. agx_fwinit_regwin_check uses the same rule, so the gate and the block agree. */
static uint64_t region_fwva_word(unsigned i, const agx_fwinit_region *r)
{
    if (!r->present || i == AGX_FWINIT_BLK0_REGION_NOVA || r->base == 0 || r->length == 0 || (r->flags & 1u))
        return 0;
    return r->fwva;
}

/* ---- 3b'. the PROVEN constants of the 0x2850 block (table 1 entry 0), plan AU1-4, F-10a ---- */

/* One row per constant: block offset, width in bytes, value. Source: recon-unk-S1 Table A (agx kext, AGXFirmware::initFirmwareData
 * <kext address> and AGXArmFirmware::initFirmwareData <kext address>), instruction-checked in unknowns-verdict-r1.md S1, design
 * round 1 A.4. The rodata-sourced rows were re-read at <kext address>..<kext address> and <kext address>. Every row is
 * PROVEN. Rows sourced from accelerator fields or object VAs, and the INFERRED rows (S1 1.12, 1.14, 1.17, 1.18, 2.10, 2.29, 2.37), are
 * NOT here: they stay 0, the UNRESOLVED inputs of S1 section 7. */
static const struct { uint16_t off; uint8_t width; uint64_t v; } blk0_const[] = {
    {0x0000, 8, 0x6f00000000ULL},       /* VR S1 row 1.01 [PROVEN] rodata <kext address> */
    {0x0008, 8, 0xffc00000ULL},         /* row 1.02 [PROVEN] rodata <kext address> */
    {0x0010, 8, 0x1000000000ULL},       /* row 1.03 [PROVEN] b7c580:388 */
    {0x0018, 8, 0x1000000000ULL},       /* row 1.04 [PROVEN] b7c580:387 */
    {0x0020, 8, 0x2ffffff8000ULL},      /* row 1.05 [PROVEN] b7c580:389 */
    {0x0028, 8, 0xfffffc2181400000ULL}, /* row 1.06 [PROVEN] vt+0x2d0 is the identity (ba115c: mov x0,x1; ret), b7c580:514,516 */
    {0x0fcc, 8, 0},                     /* row 1.10 [PROVEN] rodata <kext address> = 0 */
    {0x0fd4, 8, 0x100000000ULL},        /* row 1.11 [PROVEN] rodata <kext address> */
    {0x0fe4, 4, 1},                     /* row 1.16 [PROVEN] b7c580:326 */
    {0x0fec, 4, 24000},                 /* row 2.04 [PROVEN] ba6f80:72, str w8,[x9,#0xfec] at <kext address> after mov w8,#0x5dc0 */
    {0x0ffc, 4, 1},                     /* row 2.30 [PROVEN] ba6f80:225 */
    {0x1000, 8, 0x100000001ULL},        /* row 2.06 [PROVEN] ba6f80:74 */
    {0x1020, 4, 0x1f},                  /* row 2.07 [PROVEN] ba6f80:75 */
    {0x104c, 8, 0x100000000ULL},        /* row 2.14 [PROVEN] rodata <kext address> */
    {0x1054, 8, 1},                     /* row 2.15 [PROVEN] rodata <kext address> */
    {0x2694, 4, 1},                     /* row 2.55 [PROVEN] ba6f80:351 */
    {0x26bc, 4, 1},                     /* row 2.62 [PROVEN] ba6f80:479 */
    {0x26c8, 8, 0x100000001ULL},        /* row 2.76 [PROVEN] ba6f80:496 */
    {0x26d8, 8, ~0ULL},                 /* row 2.63 [PROVEN] ba6f80:480 */
    {0x26e0, 8, ~0ULL},                 /* row 2.64 [PROVEN] ba6f80:482 */
    {0x26e8, 8, ~0ULL},                 /* row 2.65 [PROVEN] ba6f80:481 */
    {0x26f0, 8, ~0ULL},                 /* row 2.67 [PROVEN] ba6f80:485 */
    {0x26f8, 8, ~0ULL},                 /* row 2.68 [PROVEN] ba6f80:484 */
    {0x2700, 8, ~0ULL},                 /* row 2.66 [PROVEN] ba6f80:483 */
    {0x271c, 4, 0x96},                  /* row 2.12 [PROVEN] ba6f80:83 */
    {AGX_FWINIT_BLK0_GATE_2728, 4, 0},  /* U-14 [PROVEN VR2 Q1] readChipInfo <kext address>: written 0, the macOS value; fw FUN_f2e8 uses the window only when 0 */
    {0x27e8, 4, 1},                     /* row 2.78 [PROVEN] ba6f80:520 */
    {0x2818, 8, 1},                     /* row 2.80 [PROVEN] rodata <kext address> */
};

/* Table 1 entry 0: zero the whole block (the firmware reads 275 fields of it; every one the kext sources from the accelerator or from an
 * object stays 0 until its input is resolved), then write the constants. build_regions runs after this and owns +0x640..+0xfa0. */
static void build_blk0(struct agx_fwinit *fw)
{
    uint8_t *b = (uint8_t *)fw->res[AGX_FWRES_T1].va + fw->t1_off[0];

    for (unsigned i = 0; i < agx_fwinit_t1[0].size; i++)
        b[i] = 0;
    for (unsigned i = 0; i < sizeof blk0_const / sizeof blk0_const[0]; i++)
        le_put(b, agx_fwinit_blk0_off(fw->params.init_magic, blk0_const[i].off), blk0_const[i].v, blk0_const[i].width);
    /* agx_fwinit.h core_cfg: all offsets are below +0x2720, so agx_fwinit_blk0_off does not move them */
    if (fw->params.core_cfg & AGX_FWINIT_CORECFG_COUNT) {
        le_put(b, AGX_FWINIT_BLK0_NCORES, fw->params.ncores, 4);
        le_put(b, AGX_FWINIT_BLK0_NCORES2, fw->params.ncores, 4);
    }
    if (fw->params.core_cfg & AGX_FWINIT_CORECFG_MASK) {
        le_put(b, AGX_FWINIT_BLK0_COREMASK, fw->params.core_mask[0], 8);
        le_put(b, AGX_FWINIT_BLK0_COREMASK + 8, fw->params.core_mask[1], 8);
    }
    if (fw->params.core_cfg & AGX_FWINIT_CORECFG_CRE) {
        le_put(b, AGX_FWINIT_BLK0_CRE, 1, 4);
        le_put(b, AGX_FWINIT_BLK0_CRE + 4, 0, 4);
    }
    for (unsigned i = 0; i < fw->params.perf_n && i < 16; i++) { /* gate 9: initPowerAndPerformanceData kext, both offsets below +0x2720 so no image shift */
        le_put(b, 0x10e4 + 4 * i, fw->params.perf_mhz[i], 4);
        le_put(b, 0x1924 + 4 * i, fw->params.perf_mhz1[i], 4);
    }
    if (fw->params.pwr_fill && agx_pwrblk_valid(&fw->params.pwr))
        agx_pwrblk_fill_blk0(b, &fw->params.pwr);
    if (fw->params.dvfs_fixed) /* agx_dvfs.h AGX_DVFS_BLK0_FIXED, below +0x2720 so no image shift */
        le_put(b, AGX_DVFS_BLK0_FIXED, 1, 4);
    /* agx_dvfs.h: below +0x2720, no image shift; the table has one entry per state incl. 0 (off): perf_n = +0x10e0 + 1 (14 on the M5 Pro) */
    if (fw->params.dvfs_perf_pct && fw->params.pwr_fill && fw->params.perf_n != 0 && fw->params.perf_n == fw->params.pwr.max_state + 1)
        (void)agx_dvfs_fill_perf_pct(b, fw->params.perf_mhz, fw->params.perf_n, fw->params.pwr.base_pstate);
    if (fw->params.dvfs_util && fw->params.init_magic == AGX_INIT_MAGIC_3514_60) /* the raw 3514.60.8 offset (F1:0x26b60:94) */
        le_put(b, AGX_DVFS_BLK0_UTIL_EN, 1, 4);
}

agx_status agx_fwinit_core_cfg(uint32_t mgpus, uint32_t per, uint32_t *ncores, uint64_t mask[2])
{
    uint32_t n = mgpus * per;

    if (!ncores || !mask || mgpus == 0 || per == 0 || per > 128 || n > 128)
        return AGX_EINVAL;
    mask[0] = mask[1] = 0;
    for (uint32_t i = 0; i < n; i++)
        mask[i >> 6] |= 1ull << (i & 63);
    *ncores = n;
    return AGX_OK;
}

/* gate 9b: the power block (table 1 entry 4) as initPowerAndPerformanceData fills it; runs after build_init_words so the +0xa8 AFR request keeps its value */
static void build_pwrblk(struct agx_fwinit *fw, uint32_t chip_id)
{
    uint8_t *pb = (uint8_t *)fw->res[AGX_FWRES_T1].va + fw->t1_off[AGX_FWINIT_T1_HW];

    if (fw->params.pwr_fill && agx_pwrblk_valid(&fw->params.pwr))
        (void)agx_pwrblk_fill(pb, &fw->params.pwr);
    if (fw->params.pwr_fill && fw->params.pwr_fill2) { /* gate 9c: after the base fill; the two tables never share a word (test_pwrblk2) */
        agx_pwrblk2_in in2 = {.b = fw->params.pwr, .chip_id = chip_id, .sample_ms = fw->params.pwr_sample_ms};

        (void)agx_pwrblk2_fill(pb, &in2);
    }
    if (fw->params.fw1_present && fw->params.hw_on_state) /* after the fills: the extended words write the same word (1) */
        le_put(pb, AGX_FWINIT_HW_ON_STATE, fw->params.hw_on_state, 4);
    if (fw->params.pwr_fill && agx_pwrblk_valid(&fw->params.pwr)) { /* agx_dvfs.h step bits, after both fills (they own none of these words) */
        if (fw->params.dvfs_nolimit)
            (void)agx_dvfs_fill_nolimit(pb, fw->params.pwr.max_state);
        if (fw->params.dvfs_fixcaps)
            (void)agx_dvfs_fill_fixcaps(pb, fw->params.pwr.max_state);
        if (fw->params.dvfs_floor)
            (void)agx_dvfs_fill_floor(pb, fw->params.dvfs_floor, fw->params.pwr.base_pstate, fw->params.pwr.max_state);
    }
}

/* The 0x2850 block of the RTKit 3514.60.8 image (interface magic AGX_INIT_MAGIC_3514_60) has a new u32 at +0x2720 (forced-idle
 * timeout in ms, 0 = off; kext 363.3.1 writes seconds * 1000), so every field the table above names at +0x2720 or higher sits 4 bytes
 * further: the firmware reads old +0x2728 at +0x272c, +0x27e8 at +0x27ec, +0x2818 at +0x281c, and so on (static diff of both images,
 * 2026-11-17: init function 0x21470 -> 0x21444, e.g. old 0x216f0.. / new 0x216c4..; kext stores at +0x272c, +0x27ec, +0x281c)
 * [PROVEN]. Fields below +0x2720 did not move. */
uint32_t agx_fwinit_blk0_off(uint64_t init_magic, uint32_t off)
{
    return (init_magic == AGX_INIT_MAGIC_3514_60 && off >= 0x2720u) ? off + 4u : off;
}

/* the KSM fields (agx_fwinit.h); agx_fwinit_init_data has checked the magic and the VAs */
static void build_ksm(struct agx_fwinit *fw)
{
    uint8_t *b = (uint8_t *)fw->res[AGX_FWRES_T1].va + fw->t1_off[0];
    const agx_fwinit_ksm_in *k = &fw->params.ksm;

    le_put(b, AGX_FWINIT_KSM_HOSTKICK, 1, 4);
    le_put(b, AGX_FWINIT_KSM_TS0, 1, 8);
    le_put(b, AGX_FWINIT_KSM_QENTRIES, 0x100, 4);
    for (unsigned i = 0; i < AGX_FWINIT_KSM_CQS; i++) {
        unsigned o = AGX_FWINIT_KSM_CQ + 0x20 * i;

        le_put(b, o, k->cq_gpu[i], 8);
        le_put(b, o + 8, k->cq_fwva[i], 8);
        le_put(b, o + 0x10, 0x800, 4);
        le_put(b, o + 0x14, 0x40, 4);
        le_put(b, o + 0x18, i, 4); /* +0x1c (firmware read index) stays 0 */
    }
    le_put(b, AGX_FWINIT_KSM_SHARED, k->shared_fwva, 8);
    if (k->qos_fwva)
        le_put(b, AGX_FWINIT_KSM_QOS, k->qos_fwva, 8);
}

static void build_regions(struct agx_fwinit *fw)
{
    uint8_t *b = (uint8_t *)fw->res[AGX_FWRES_T1].va + fw->t1_off[0];

    for (unsigned i = 0; i < AGX_FWINIT_BLK0_REGIONS; i++) {
        const agx_fwinit_region *r = &fw->params.regions[i];
        unsigned o = AGX_FWINIT_BLK0_REGION_TABLE + AGX_FWINIT_BLK0_REGION_STRIDE * i;
        int on = r->present;

        le_put(b, o + 0x00, on ? r->base : 0, 8);
        le_put(b, o + 0x08, region_fwva_word(i, r), 8);
        le_put(b, o + 0x10, on ? (uint32_t)(r->count * r->length) : 0, 4); /* u32 product, as the kext's 32-bit multiply */
        le_put(b, o + 0x14, on ? r->length : 0, 4);
        le_put(b, o + 0x18, on ? r->aux : 0, 8);
        le_put(b, o + 0x20, on ? (r->flags & 2u) : 0, 4);
    }
}

agx_status agx_fwinit_region17(uint64_t gpu_win_base, uint64_t fwva, agx_fwinit_region *out)
{
    if (out == NULL || gpu_win_base == 0 || fwva == 0)
        return AGX_EINVAL;
    out->present = 1;
    out->flags = AGX_FWINIT_REGWIN_FLAGS;
    out->count = 1;
    out->length = AGX_FWINIT_REGWIN_LEN;
    out->base = gpu_win_base;
    out->fwva = fwva;
    out->aux = 0;
    return AGX_OK;
}

agx_status agx_fwinit_regwin_precheck(const agx_fwinit_params *p)
{
    if (p == NULL)
        return AGX_EINVAL;
    if (region_fwva_word(AGX_FWINIT_BLK0_REGWIN, &p->regions[AGX_FWINIT_BLK0_REGWIN]) != 0)
        return AGX_OK;
    return AGX_EUNRESOLVED;
}

agx_status agx_fwinit_regwin_check(const struct agx_fwinit *fw)
{
    if (fw == NULL || fw->res[AGX_FWRES_T1].va == NULL)
        return AGX_EINVAL;
    return agx_fwinit_regwin_precheck(&fw->params);
}

agx_status agx_fwinit_init_data(agx_dev *dev, struct agx_fwinit *fw)
{
    agx_fwinit_buf *blk = &fw->res[AGX_FWRES_BLOCK];
    agx_status st;

    if (!blk->va)
        return AGX_EINVAL;
    if (fw->params.ksm.present) { /* checked before anything is written */
        const agx_fwinit_ksm_in *k = &fw->params.ksm;

        if (fw->params.init_magic != AGX_INIT_MAGIC_3514_60)
            return AGX_EUNRESOLVED; /* the KSM offsets are known for the 3514.60.8 block only */
        if (k->shared_fwva == 0)
            return AGX_EINVAL;
        for (unsigned i = 0; i < AGX_FWINIT_KSM_CQS; i++)
            if (k->cq_gpu[i] == 0 || k->cq_fwva[i] == 0)
                return AGX_EINVAL;
    }
    if (fw->params.fw1_present && !fw->block1.va)
        return AGX_EINVAL;
    zero_buf(blk); /* the whole 0x4000 bytes, not only the 25 qwords */
    st = agx_fwinit_build(&fw->params, (uint64_t *)blk->va);
    agx_dcache_clean(dev->os, blk->va, blk->bytes);
    if (st != AGX_OK)
        return st;
    build_state(fw);
    build_blk0(fw);
    if (fw->params.ksm.present)
        build_ksm(fw);
    build_regions(fw);
    build_cfg(fw);
    build_init_words(fw);
    build_pwrblk(fw, dev->chip_id);
    if (fw->params.fw1_present) {
        build_state1(fw);
        st = build_block1(dev, fw);
        if (st != AGX_OK)
            return st;
    }
    agx_dcache_clean(dev->os, fw->res[AGX_FWRES_T2].va, fw->res[AGX_FWRES_T2].bytes);
    agx_dcache_clean(dev->os, fw->res[AGX_FWRES_T1].va, fw->res[AGX_FWRES_T1].bytes);
    agx_dcache_clean(dev->os, fw->res[AGX_FWRES_CFG].va, fw->res[AGX_FWRES_CFG].bytes);
    return AGX_OK;
}

agx_status agx_fwinit_prepare_boot(agx_dev *dev, struct agx_fwinit *fw)
{
    agx_fwinit_buf *rec = &fw->res[AGX_FWRES_RECORD];
    uint8_t *p = rec->va;

    if (!p)
        return AGX_EINVAL;
    fw->record_cursor = 0;
    for (unsigned i = 0; i < AGX_FWINIT_RECORD_BYTES; i++) /* qword 0 = 0, qword 1 = 0, u32 +0x10 = 0 */
        p[fw->record_cursor + i] = 0;
    fw->record_cursor += AGX_FWINIT_RECORD_BYTES;
    agx_dcache_clean(dev->os, rec->va, rec->bytes);
    return AGX_OK;
}

void agx_fwinit_free(agx_dev *dev, struct agx_fwinit *fw)
{
    free_buf(dev->os, &fw->block1);
    for (int i = AGX_FWRES_COUNT - 1; i >= 0; i--)
        free_buf(dev->os, &fw->res[i]);
}

const void *agx_fwinit_flag_region(const struct agx_fwinit *fw)
{
    const agx_fwinit_buf *t2 = &fw->res[AGX_FWRES_T2];

    return t2->va ? (const uint8_t *)t2->va + fw->t2_off[AGX_FWINIT_T2_FLAGS_ROLE0] : NULL;
}

uint64_t agx_fwinit_block_gpu_va(const struct agx_fwinit *fw)
{
    return fw->res[AGX_FWRES_BLOCK].fwva;
}

uint64_t agx_fwinit_block1_gpu_va(const struct agx_fwinit *fw)
{
    return fw->block1.va ? fw->block1.fwva : 0;
}

/* ---- 4. PIO regions ---- */

/* Rows of AGFPIOGFXHALRelativeOffsetTableG17X <kext address>; form A when entry +0x10 ==
 * 0xdadadada, else form B (base = +0x10, size = +0x14). ; registers.tsv:3947-3959
 * [PROVEN].  Purposes in the comments are INFERRED from the registers each range holds. */
const agx_fw_pio_region agx_fw_pio_regions[AGX_FW_PIO_REGIONS] = {
    {0x11, 0x000000, 0},       /* form B, size 0: inert (+0x08 said 0x21500)      */
    {0x35, 0x023d00, 0x200},   /* region 53 (row says +0x08 = 0x200): GFX1's recovery power-off F1:0xec18 reads [region 53 fwva + 0x160] and F1:0xf950 writes +0x158/+0x160;
                                * with the entry absent (this row inert until gpu-real-recover-16/17) GFX1 data-aborts there with FAR 0x160 and role 0 never sees its reply */
    {0x1f, 0xd04000, 0x8000},  /* CHIP_INFO 0xd04000.., UAT/MMU 0xd08000..        */
    {0x22, 0xd10000, 0x4000},  /* not named                                       */
    {0x24, 0xd40000, 0x4000},  /* MCW block                                       */
    {0x26, 0xd44000, 0x4000},  /* not named                                       */
    {0x27, 0xd4c000, 0x200},   /* not named                                       */
    {0x21, 0xd50000, 0x10000}, /* not named                                       */
    {0x25, 0xd60000, 0x20000}, /* not named                                       */
    {0x28, 0xe00000, 0x4000},  /* Fender/GPC: 0xe01000, 0xe01010/14, 0xe01500/08  */
    {0x2a, 0xe40000, 0x4000},  /* "0xe4 block"                                    */
    {0x30, 0xe60000, 0x58},    /* not named                                       */
    {0x14, 0xffffffff, 0},     /* 12..18 unused on G17X                           */
    {0x15, 0xffffffff, 0},
    {0x12, 0xffffffff, 0},
    {0x13, 0xffffffff, 0},
    {0x18, 0xffffffff, 0},
    {0x17, 0xffffffff, 0},
    {0x3b, 0xffffffff, 0},
    {0x32, 0xd24000, 0x100},   /* form B: SAPT block 0xd24044..0xd24054           */
};

/* agx_fwinit.h agx_fw1_regions; kext 363.3.1 [PROVEN statics unless marked] */
const agx_fw1_region agx_fw1_regions[AGX_FW1_REGIONS] = {
    {0, 1, {0x280414000ULL}, 0, 0x4000},   /* AICSWIntRegs kext (F1:0x2bb74 writes +0x630) */
    {11, 1, {0x284258000ULL}, 0, 0x4000},  /* PushTelemetryDashboardConfigRegs :338-342 (+0x254, +0x758) */
    /* AFRRegs :150-160: count 2 and these bases for chip id 0x18 (the M5 Pro's g17s, INFERRED from the CHIP_INFO_0 decode), length 0x40000 */
    {20, 2, {0x2303000000ULL, 0x2303200000ULL}, 0, 0x40000},
    /* AFR DVFM Regs :509-521: G + 0xf00000 (+0x4000000000 per die), count = accel+0x4e4 (dies): 1 (GUESS, one die) */
    {23, 1, {0xf00000ULL}, 1, 0x10000},
    /* MGPU DVFM Regs kext: G + 0xec0000 + 0x10000 * j, count = accel+0x4dc: 2 (GUESS, the firmware writes instances 0 and 1) */
    {24, 2, {0xec0000ULL, 0xed0000ULL}, 1, 0x10000},
    /* ThrottleStatisticCounterRegs kext and ...CSRegs kext: G + 0xe33800 / G + 0xe73800, count 1,
     * length 0x49c rounded to a page. Run gpu-real-m3f: GFX1 data-aborts at F1:0x22a08 (base 0, FAR 0xa0) on the first DataMaster kick without them */
    {46, 1, {0xe33800ULL}, 1, 0x4000},
    {58, 1, {0xe73800ULL}, 1, 0x4000},
    /* Run gpu-real-m3f2: with 46/58 the DataMaster kick completes; on the first KSM kick GFX1's power-up path data-aborts at F1:0x1df64 on
     * region 22 (base 0, FAR 0x4004). From here every descriptor the kext fills with static values for this chip is supplied:
     * kext (22), kext (44, 52), :105-121 (18, one per die: 1, GUESS), :317-343 (4, 9, 10, 14),
     * :578-600 (12, 15). Counts of 4, 10 and 14 are not in the analysed text (1, GUESS). Not supplied: 3 (MCache, base computed), 13/59 (chip 0x1a only) */
    {22, 1, {0x1000000ULL}, 1, 0x8000},              /* GFXCAXI2AFRegs */
    {44, 2, {0xe08000ULL, 0xe10000ULL}, 1, 0x8000},  /* MetrologySensorRegs */
    {52, 1, {0xe48000ULL}, 1, 0x8000},               /* AFRMetrologySensorRegs */
    {18, 1, {0xeb4000ULL}, 1, 0x4000},               /* AFRClkGenRegs */
    {4, 1, {0x280468000ULL}, 0, 0x4000},             /* AICBankedRegisters */
    {9, 1, {0x284250000ULL}, 0, 0x4000},             /* PushTelemetryDashboardRegs */
    {10, 1, {0x284240000ULL}, 0, 0x4000},            /* PushTelemetryDashboardReadRegs */
    {14, 1, {0x2380300000ULL}, 0, 0x8000},           /* PMSMetrologySensorRegs */
    {12, 1, {0x50965c000ULL}, 0, 0x4000},            /* ANE0Doorbell */
    {15, 1, {0x28cdc0000ULL}, 0, 0x24000},           /* AONPTDSpace */
};

void agx_fwinit_e730_memdesc(void *e730, uint64_t ring_fwva)
{
    if (!e730)
        return;
    le_put(e730, AGX_FWINIT_E730_MEMDESC_HDR, ring_fwva, 8);
    le_put(e730, AGX_FWINIT_E730_MEMDESC_ENT, ring_fwva ? ring_fwva + 0x40 : 0, 8); /* AGX_MEMDESC_ENT_OFF */
    le_put(e730, 0x4ad0, 0, 8);
    le_put(e730, 0x4ae0, 0, 4);
    le_put(e730, 0x4af0, 0, 4);
}

/* ---- plan AU3-6: 0x2850 Table D PROVEN fills (VR3 Q4, F-10a-D) ---- */

#ifdef AGX_NO_FLOAT
/* A host built without FP registers (the EL2 bring-up image, -mgeneral-regs-only): Table D is on no armed path (agx_bringup.h), so the
 * entry point refuses instead of pulling float code into that image. */
agx_status agx_fwinit_blk0_tabled(void *blk, const struct agx_fwinit_tabled_in *in)
{
    (void)blk;
    (void)in;
    return AGX_EPOLICY;
}
#else
static void le_f32(void *blk, unsigned off, float x)
{
    uint32_t u;

    memcpy(&u, &x, 4);
    le_put(blk, off, u, 4);
}

static void zero_range(void *blk, unsigned from, unsigned to_incl)
{
    uint8_t *b = blk;

    for (unsigned o = from; o <= to_incl; o++)
        b[o] = 0;
}

agx_status agx_fwinit_blk0_tabled(void *blk, const struct agx_fwinit_tabled_in *in)
{
    int g4fe;
    uint32_t n_row;

    if (blk == NULL || in == NULL || in->n1 > 16 || in->n2 > 16 || in->n_1e314 > 2 || in->src_1c870 == NULL)
        return AGX_EINVAL;
    if (in->n1 != 0 && (in->cur >= in->n1 || in->t_1d140 == NULL))
        return AGX_EINVAL;
    g4fe = (in->g4fe & 1u) != 0;
    n_row = in->n_1e314;
    if (g4fe && in->n2 != 0 && (in->src_1e318 == NULL || (n_row != 0 && (in->src_1e358 == NULL || in->src_1e3d8 == NULL))))
        return AGX_EINVAL;
    if (in->n2 != 0 && in->g4e0 != 0)
        return AGX_EUNRESOLVED; /* D5 formula with g4e0 != 0 is INFERRED: nothing written */

    /* D6 */
    zero_range(blk, 0x1ae4, 0x1b63);
    for (unsigned k = 0; k < 32; k++)
        le_put(blk, 0x1ae4 + 4 * k, in->src_1c870[k], 4);
    /* D4 fourth */
    if (in->n1 != 0) {
        const uint32_t *T = in->t_1d140;

        for (unsigned i = 0; i < in->n1; i++)
            le_put(blk, 0x1a24 + 4 * i, 0, 4);
        for (unsigned i = in->cur; i + 1 < in->n1; i++)
            le_f32(blk, 0x1a24 + 4 * i,
                   100.0f * (float)((uint64_t)T[i] - T[in->cur]) / (float)((uint64_t)T[in->n1 - 1] - T[in->cur]));
        le_put(blk, 0x1a24 + 4 * (in->n1 - 1), 0x42c80000u, 4);
    }
    /* D5 (g4e0 == 0 here) */
    for (unsigned i = 0; i < in->n2; i++)
        le_put(blk, 0x1a64 + 4 * i, 0x7fc00000u, 4);
    /* D8 / D5b */
    if (g4fe) {
        zero_range(blk, 0x1cac, 0x1df3);
        le_put(blk, 0x1cac, in->n2 - 1u, 4); /* unconditional: 0xffffffff when n2 == 0 (kext ba4190-ba4194) */
        le_put(blk, 0x1cb0, in->f1c, 4);
        for (unsigned i = 0; i < in->n2; i++) {
            le_put(blk, 0x1cb4 + 4 * i, in->src_1e318[i] / 1000000u, 4);
            for (unsigned k = 0; k < n_row; k++) {
                le_put(blk, 0x1cf4 + 8 * i + 4 * k, in->src_1e358[2 * i + k], 4);
                le_put(blk, 0x1d74 + 8 * i + 4 * k, in->src_1e3d8[2 * i + k], 4);
            }
        }
    }
    return AGX_OK;
}
#endif /* AGX_NO_FLOAT */

agx_status agx_fwinit_res_kext(enum agx_fwinit_res r, struct agx_fwres_kext *out)
{
    if (out == NULL || (unsigned)r >= AGX_FWRES_COUNT)
        return AGX_EINVAL;
    *out = res_kext[r];
    return AGX_OK;
}

/* ---- interface magic scan -------------------------------------------------------------------------------------------------- */

#define MOVWIDE_MASK 0xff800000u
#define MOVZ_X 0xd2800000u /* sf=1 opc=10 100101 */
#define MOVK_X 0xf2800000u /* sf=1 opc=11 100101 */

agx_status agx_fwinit_magic_scan(const uint32_t *text, size_t words, uint64_t *magic)
{
    uint64_t found = 0;
    int have = 0;

    if (text == NULL || words == 0 || magic == NULL)
        return AGX_EINVAL;
    for (size_t i = 0; i + 4 <= words; i++) {
        uint32_t w = text[i];
        uint64_t v;
        unsigned seen = 0;
        int ok = 1;

        if ((w & MOVWIDE_MASK) != MOVZ_X || ((w >> 21) & 3) != 0)
            continue;
        v = (w >> 5) & 0xffff;
        for (size_t k = 1; k < 4 && ok; k++) {
            uint32_t x = text[i + k];
            unsigned hw = (x >> 21) & 3;

            if ((x & MOVWIDE_MASK) != MOVK_X || (x & 0x1f) != (w & 0x1f) || hw == 0 || (seen & (1u << hw)))
                ok = 0;
            else {
                seen |= 1u << hw;
                v |= (uint64_t)((x >> 5) & 0xffff) << (16 * hw);
            }
        }
        if (!ok || (v & 0xffff) != 0x04c0 || ((v >> 16) & 0xffff) != 0x8728 || (v >> 48) != 0x0c8e)
            continue;
        if (have && found != v)
            return AGX_EINVAL;
        found = v;
        have = 1;
    }
    if (!have)
        return AGX_EUNRESOLVED;
    *magic = found;
    return AGX_OK;
}

agx_status agx_fwinit_magic_known(uint64_t magic)
{
    return (magic == AGX_INIT_MAGIC || magic == AGX_INIT_MAGIC_3514_60) ? AGX_OK : AGX_EUNRESOLVED;
}
