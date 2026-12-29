// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "fake_uat_walk.h"

/* The table field the hardware reads (D:448, D:454 [PROVEN]) names the page of the mirror p. The fake PA of a coherent block is its host VA
 * (FAKE_OS_PA_TAG, or masked into the field with low_pa). Bits 40:14 are compared: low_pa 2 (41-bit PAs, plan AU4-4) drops bit 41 of the host
 * VA and low_pa 1 keeps it; both give the same bits 40:14, which tell two live blocks apart. */
static bool same_page(uint64_t field, const void *p)
{
    return ((field ^ (uint64_t)(uintptr_t)p) & 0x1ffffffc000ULL) == 0;
}

/* Slot 2 of the firmware CPU's TTBR1 (plan AU4-4): root entry 2 is the shared L2 page (the firmware writes that root entry itself, PROVEN armfw
 * 0x43fd4), so the walk starts at the shared-L2 entry of va: a table descriptor (bits 1:0 = 3) naming the L3 page the driver linked, then the
 * leaf. Indices as the SPTM walker [PROVEN sptm vendor function]: L2 = VA[35:25], L3 = VA[24:14]. */
static bool walk_slot2(const struct agx_uat *u, uint64_t va, uint64_t *pa, uint64_t *leaf)
{
    unsigned i = (unsigned)((va >> 25) & 0x7ff), j = (unsigned)((va >> 14) & 0x7ff);
    uint64_t e, l;

    if (!u->shl2 || !u->shl2_l3 || !u->shl2_l3[i])
        return false;
    e = u->shl2[i];
    if ((e & 3) != 3 || !same_page(e, u->shl2_l3[i]))
        return false;
    l = u->shl2_l3[i][j];
    if (!(l & 1))
        return false;
    if (pa)
        *pa = l & AGX_UAT_PA_MASK;
    if (leaf)
        *leaf = l;
    return true;
}

bool fake_uat_walk(const struct agx_uat *u, unsigned ctx, uint64_t va, uint64_t *pa, uint64_t *leaf)
{
    unsigned bank = (va >> 42) & 1;
    unsigned top = (va >> 36) & (AGX_UAT_ROOT_ENTRIES - 1);
    unsigned pd = (va >> 25) & (AGX_UAT_TABLE_ENTRIES - 1);
    unsigned pt = (va >> 14) & (AGX_UAT_TABLE_ENTRIES - 1);
    uint64_t rec, e, l;

    if (u && agx_fwcpu_va_ok(va, 1))
        return walk_slot2(u, va, pa, leaf);
    if (!u || ctx >= AGX_UAT_NCTX || (va >> AGX_UAT_VA_BITS) || !u->gptbat || !u->root[bank])
        return false;
    rec = u->gptbat[2 * ctx + bank]; /* qword 0 = bank-0 root, qword 1 = bank-1 root  D:1263-1264 [PROVEN] */
    if (!(rec & 1) || !same_page(rec, u->root[bank]))
        return false;
    e = u->root[bank][top];
    if ((e & 3) != 3 || !u->pde[bank][top] || !same_page(e, u->pde[bank][top]))
        return false;
    e = u->pde[bank][top][pd];
    if ((e & 3) != 3 || !u->leaf[bank][top] || !u->leaf[bank][top][pd] || !same_page(e, u->leaf[bank][top][pd]))
        return false;
    l = u->leaf[bank][top][pd][pt];
    if (!(l & 1))
        return false;
    if (pa)
        *pa = l & AGX_UAT_PA_MASK;
    if (leaf)
        *leaf = l;
    return true;
}
