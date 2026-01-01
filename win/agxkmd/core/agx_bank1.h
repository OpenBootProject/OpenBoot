// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* SECNEXT (SECNEXT-DESIGN 4.1 (a), SECPLAN F8 / P1): the read-only bank-1 leaf dump (`agxlog -B`). Header only, no OS call: agx_gpu.c includes it, the host tests include it directly.
 *
 * "Bank 1" = every leaf the GPU sees at VA bit 42 set: the driver's own bank-1 tables of the base UAT (uat->leaf[1], bank-1 PTEs 0x403) and the firmware CPU's slot 2 (the shared-L2 L3 pages this driver
 * linked, uat->shl2_l3: where T1, T2, E4, CFG, RECORD, BLOCK and the RTKit buffers and every render buffer's firmware-side map live). The permission index of a leaf is the one the 0x3680d8 reading
 * uses (agx_uat.h): idx = (PTE[7:6] << 2) | (PTE[54] << 1) | PTE[53]. The class options of agx_uat.c give 0x108 -> 0 (FW), 0x009 -> 4 (FWBUF_RO), 0x00b -> 6 (FWBUF_RW), 0x003 -> 6 (SHARED_RW); F8 says
 * indices 0, 4 and 6 grant a shader requestor no access. A leaf with any other index is printed as `other` and is a static F8 finding of its own (SECNEXT-DESIGN 4.3 step 6). */
#ifndef AGX_BANK1_H
#define AGX_BANK1_H

#include <stdint.h>

#include "agx_uat.h"

struct agx_bank1_hist {
    uint32_t leaves, idx0, idx4, idx6, other;
    uint64_t other_va, other_pte; /* the first leaf whose index is not 0, 4 or 6 */
};

static inline unsigned agx_bank1_pte_idx(uint64_t pte)
{
    return (unsigned)(((pte >> 6) & 3u) << 2 | ((pte >> 54) & 1u) << 1 | ((pte >> 53) & 1u));
}

/* the 2^42-relative form of a firmware VA (SECPLAN section 6, U8): what a shader pointer of the bank-1 window would carry */
static inline uint64_t agx_bank1_form2(uint64_t va)
{
    return va & ((1ull << 42) - 1);
}

static inline const char *agx_bank1_class_name(uint64_t pte)
{
    static const char *const names[AGX_UAT_CLASS_COUNT] = {"FW", "FW_NEG", "SHARED_RW", "SHARED_RW_B8", "NORMAL", "FW_MMIO", "FWBUF_RO", "FWBUF_RW", "GPU_RW", "GPU_RW_CACHED"};
    uint64_t pa;
    enum agx_uat_class cls;
    _Bool b1;

    if (agx_uat_pte_decode(pte, &pa, &cls, &b1) && (unsigned)cls < AGX_UAT_CLASS_COUNT)
        return names[cls];
    return "?"; /* slot-2 leaves carry the SPTM-composed form: the index above is what counts */
}

static inline void agx_bank1_hist_add(struct agx_bank1_hist *h, uint64_t va, uint64_t pte)
{
    const unsigned idx = agx_bank1_pte_idx(pte);

    if (!(pte & 1))
        return;
    h->leaves++;
    if (idx == 0)
        h->idx0++;
    else if (idx == 4)
        h->idx4++;
    else if (idx == 6)
        h->idx6++;
    else {
        if (h->other == 0) {
            h->other_va = va;
            h->other_pte = pte;
        }
        h->other++;
    }
}

/* every bank-1 leaf of the base UAT: the driver's own bank-1 tables, then the slot-2 L3 pages */
static inline void agx_bank1_hist_walk(const struct agx_uat *uat, struct agx_bank1_hist *h)
{
    const uint64_t s2hi = AGX_FWCPU_SLOT2_BASE & ~((1ull << 36) - 1); /* the VA bits above the 64 GiB of one shared-L2 root entry */

    h->leaves = h->idx0 = h->idx4 = h->idx6 = h->other = 0;
    h->other_va = h->other_pte = 0;
    for (unsigned t = 0; t < AGX_UAT_ROOT_ENTRIES; t++) {
        uint64_t **lt = uat->leaf[1][t];

        if (lt == NULL)
            continue;
        for (unsigned k = 0; k < AGX_UAT_TABLE_ENTRIES; k++) {
            if (lt[k] == NULL)
                continue;
            for (unsigned e = 0; e < AGX_UAT_TABLE_ENTRIES; e++)
                agx_bank1_hist_add(h, 1ull << 42 | (uint64_t)t << 36 | (uint64_t)k << 25 | (uint64_t)e << 14, lt[k][e]);
        }
    }
    if (uat->shl2_l3 == NULL)
        return;
    for (unsigned i = 0; i < AGX_UAT_SHL2_ENTRIES; i++) {
        const uint64_t *l3 = uat->shl2_l3[i];

        if (l3 == NULL)
            continue;
        for (unsigned e = 0; e < AGX_UAT_TABLE_ENTRIES; e++)
            agx_bank1_hist_add(h, s2hi | (uint64_t)i << 25 | (uint64_t)e << 14, l3[e]);
    }
}

#endif
