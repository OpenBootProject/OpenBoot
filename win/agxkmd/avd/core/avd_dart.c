// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* avdkmd core: dart-avd0 page-table builder (see avd_dart.h). */
#include "avd_dart.h"

#define PTE_VALID 1ull
#define PTE_PA_MASK 0x3ffffffc00ull /* bits 37:10 = PA[41:14] */
#define PTE_SP_END (0xfffull << 40) /* subpage end 0xfff: the whole 16 KiB page */

const struct avd_dart_tun avd_dart_tunables[] = {
    {0x20c, 0x80000121u, 0x80000121u}, {0x220, 0x00000f0fu, 0x00000f0fu}, {0x224, 0x0000ffffu, 0x00000909u},
    {0x300, 0x00001f31u, 0x00000001u}, {0x308, 0x3ffffffcu, 0x10000000u}, {0x310, 0x3ffffffcu, 0x3ffffffcu},
    {0x800, 0x000f007fu, 0x00010000u}, {0x804, 0x000f007fu, 0x00020002u}, {0x808, 0x000f007fu, 0x00050006u},
    {0x80c, 0x000f007fu, 0x00020026u}, {0x810, 0x000f007fu, 0x0003002au}, {0x814, 0x000f007fu, 0x00040032u},
    {0x818, 0x000f007fu, 0}, {0x81c, 0x000f007fu, 0}, {0x820, 0x000f007fu, 0}, {0x824, 0x000f007fu, 0},
    {0x828, 0x000f007fu, 0}, {0x82c, 0x000f007fu, 0}, {0x830, 0x000f007fu, 0}, {0x834, 0x000f007fu, 0},
    {0x838, 0x000f007fu, 0}, {0x83c, 0x000f007fu, 0},
};
const u32 avd_dart_tunables_count = sizeof(avd_dart_tunables) / sizeof(avd_dart_tunables[0]);

u64 avd_dart_pte_leaf(u64 pa) { return PTE_SP_END | ((pa >> 4) & PTE_PA_MASK) | PTE_VALID; }
u64 avd_dart_pte_table(u64 pa) { return ((pa >> AVD_DART_PG_SHIFT) << 10) | PTE_VALID; }
u32 avd_dart_ttbr(u64 root_pa) { return (u32)(((root_pa >> 12) & 0x3ffffffcull) | 1u); }
u64 avd_dart_iova_limit(u32 levels) { return 1ull << (AVD_DART_PG_SHIFT + 11u * levels); }
u64 avd_dart_root_pa(const struct avd_dart_pt *pt) { return pt->tbl[0].pa; }

/* index of dva at level lvl (0 = root) */
static u32 idx(const struct avd_dart_pt *pt, u64 dva, u32 lvl)
{
    return (u32)((dva >> (AVD_DART_PG_SHIFT + 11u * (pt->levels - 1u - lvl))) & (AVD_DART_ENTRIES - 1u));
}

static u64 pte_pa(u64 e) { return ((e & PTE_PA_MASK) >> 10) << AVD_DART_PG_SHIFT; }

static u64 *tbl_of_pa(const struct avd_dart_pt *pt, u64 pa)
{
    u32 i;
    for (i = 0; i < pt->ntbl; i++)
        if (pt->tbl[i].pa == pa)
            return pt->tbl[i].va;
    return 0;
}

static u64 *new_table(struct avd_dart_pt *pt)
{
    u64 pa = 0, *va;
    u32 i;
    if (pt->ntbl >= AVD_DART_MAX_TABLES)
        return 0;
    va = pt->alloc(pt->ctx, &pa);
    if (!va)
        return 0;
    for (i = 0; i < pt->ntbl; i++)
        if (pt->tbl[i].pa == pa)
            break;
    if ((pa & (AVD_DART_PG_SIZE - 1)) || pa >= AVD_DART_PA_LIM || i != pt->ntbl) {
        pt->release(pt->ctx, va); /* refused: bad alignment, out of range or a duplicate page */
        return 0;
    }
    pt->tbl[pt->ntbl].va = va;
    pt->tbl[pt->ntbl].pa = pa;
    pt->ntbl++;
    return va;
}

int avd_dart_init(struct avd_dart_pt *pt, u32 levels, u64 *(*alloc)(void *, u64 *), void (*release)(void *, u64 *), void *ctx)
{
    u8 *p = (u8 *)pt;
    u32 i;
    for (i = 0; i < sizeof(*pt); i++)
        p[i] = 0;
    if (levels != 2 && levels != 3)
        return -1;
    pt->levels = levels;
    pt->alloc = alloc;
    pt->release = release;
    pt->ctx = ctx;
    return new_table(pt) ? 0 : -1;
}

/* walk to the leaf slot of dva, creating the missing tables; NULL when the table pool or the allocator is exhausted or an entry is malformed */
static u64 *leaf_slot(struct avd_dart_pt *pt, u64 dva, int create)
{
    u64 *t = pt->tbl[0].va;
    u32 l;
    for (l = 0; l + 1 < pt->levels; l++) {
        u64 *e = &t[idx(pt, dva, l)];
        u64 *next;
        if (!*e) {
            if (!create)
                return 0;
            next = new_table(pt);
            if (!next)
                return 0;
            *e = avd_dart_pte_table(pt->tbl[pt->ntbl - 1].pa);
        } else {
            if (!(*e & PTE_VALID) || (*e & ~(PTE_PA_MASK | PTE_VALID)))
                return 0; /* not a table pointer written by avd_dart_pte_table */
            next = tbl_of_pa(pt, pte_pa(*e));
            if (!next)
                return 0;
        }
        t = next;
    }
    return &t[idx(pt, dva, pt->levels - 1u)];
}

int avd_dart_map(struct avd_dart_pt *pt, u64 dva, u64 pa, u64 bytes)
{
    u64 n, i, lim = avd_dart_iova_limit(pt->levels);
    if (!bytes || (bytes & (AVD_DART_PG_SIZE - 1)) || (dva & (AVD_DART_PG_SIZE - 1)) || (pa & (AVD_DART_PG_SIZE - 1)))
        return -1;
    if (dva >= lim || bytes > lim - dva || pa >= AVD_DART_PA_LIM || bytes > AVD_DART_PA_LIM - pa)
        return -1;
    n = bytes >> AVD_DART_PG_SHIFT;
    /* pass 1: no page of the range may be mapped already */
    for (i = 0; i < n; i++) {
        u64 *s = leaf_slot(pt, dva + (i << AVD_DART_PG_SHIFT), 0);
        if (s && *s)
            return -1;
    }
    /* pass 2: write; tables are created on the way, a failure part-way leaves the pages mapped so far (the caller tears the whole tree down) */
    for (i = 0; i < n; i++) {
        u64 *s = leaf_slot(pt, dva + (i << AVD_DART_PG_SHIFT), 1);
        if (!s)
            return -1;
        *s = avd_dart_pte_leaf(pa + (i << AVD_DART_PG_SHIFT));
        pt->npages++;
    }
    return 0;
}

int avd_dart_translate(const struct avd_dart_pt *pt, u64 dva, u64 *pa)
{
    const u64 *t = pt->tbl[0].va;
    u32 l;
    if (dva >= avd_dart_iova_limit(pt->levels))
        return -1;
    for (l = 0; l + 1 < pt->levels; l++) {
        u64 e = t[idx(pt, dva, l)];
        if (!(e & PTE_VALID))
            return -1;
        t = tbl_of_pa(pt, pte_pa(e));
        if (!t)
            return -1;
    }
    {
        u64 e = t[idx(pt, dva, pt->levels - 1u)];
        if (!(e & PTE_VALID))
            return -1;
        *pa = pte_pa(e) | (dva & (AVD_DART_PG_SIZE - 1));
        return 0;
    }
}

/* give every table page back; the tree must not be in use by the hardware any more */
void avd_dart_release(struct avd_dart_pt *pt)
{
    u32 i;
    for (i = 0; i < pt->ntbl; i++)
        pt->release(pt->ctx, pt->tbl[i].va);
    pt->ntbl = 0;
    pt->npages = 0;
}
