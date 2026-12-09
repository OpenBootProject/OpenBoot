// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dcp_zc_dart.c: see dcp_zc_dart.h */
#include "dcp_zc_dart.h"

#define PG_SHIFT 14
#define PG_SZ    (1ull << PG_SHIFT)
#define TBL_N    2048
#define PTE_VALID 1ull
#define PTE_OFF   (((1ull << 40) - 1) & ~((1ull << 10) - 1)) /* bits 39:10 */
#define PTE_SP    (0xffffffffffful << 40)                   /* sp_end 51:40, sp_start 63:52 */
#define IOVA_LIM  (1ull << 47) /* 14 offset bits + 3 levels of 11 index bits */
#define PA_LIM    (1ull << 44) /* the leaf and the table pointer hold PA bits 43:4 / 43:14 */

u64 dcpzc_leaf(u64 pa, bool uncachable)
{
    return (0xfffull << 40) | (pa >> 4) | (uncachable ? 0x3 : 0x1);
}

u32 dcpzc_idx(u64 iova, u32 lvl)
{
    return (u32)((iova >> (PG_SHIFT + 11 * (2 - lvl))) & (TBL_N - 1));
}

static u64 table_ptr(u64 pa)
{
    return ((pa >> PG_SHIFT) << 10) | PTE_VALID;
}

static u64 ptr_pa(u64 e)
{
    return ((e & PTE_OFF) >> 10) << PG_SHIFT;
}

static bool ptr_ok(u64 e)
{
    return (e & PTE_VALID) && !(e & PTE_SP);
}

/* Walk to the leaf table of iova. 0 = *slot is the leaf's address; 1 = a table is missing, *missing is
 * the level (1 or 2) of the first absent table; -1 = bad table entry */
/* True if a range of pages pages from base fits below lim without wrapping */
static bool range_fits(u64 base, u32 pages, u64 lim)
{
    return base < lim && (u64)pages <= (lim - base) >> PG_SHIFT;
}

static int walk(const struct dcpzc_pt_ops *o, u64 l0pa, u64 iova, u64 *slot, u32 *missing)
{
    u64 t = l0pa;

    if (iova >= IOVA_LIM)
        return -1;
    for (u32 l = 0; l < 2; l++) {
        u64 e = o->rd(o->ctx, t + 8 * dcpzc_idx(iova, l));
        if (!e) {
            *missing = l + 1;
            return 1;
        }
        if (!ptr_ok(e))
            return -1;
        t = ptr_pa(e);
    }
    *slot = t + 8 * dcpzc_idx(iova, 2);
    return 0;
}

int dcpzc_lookup(const struct dcpzc_pt_ops *o, u64 l0pa, u64 iova, u64 *pte)
{
    u64 slot, e;
    u32 miss;
    int rc = walk(o, l0pa, iova, &slot, &miss);

    if (rc)
        return rc;
    e = o->rd(o->ctx, slot);
    if (!e)
        return 1;
    *pte = e;
    return 0;
}

bool dcpzc_range_free(const struct dcpzc_pt_ops *o, u64 l0pa, u64 iova, u32 pages)
{
    u64 pte;

    for (u32 i = 0; i < pages; i++)
        if (dcpzc_lookup(o, l0pa, iova + (u64)i * PG_SZ, &pte) != 1)
            return false;
    return true;
}

int dcpzc_map_range(const struct dcpzc_pt_ops *o, u64 l0pa, u64 iova, u64 pa, u32 pages, bool uncachable,
                    u32 *tables_allocated)
{
    u64 pend[DCPZC_MAX_TABLES], slot;
    u32 need = 0, used = 0, miss;

    if (!pages || ((iova | pa) & (PG_SZ - 1)) || !range_fits(iova, pages, IOVA_LIM) ||
        !range_fits(pa, pages, PA_LIM))
        return -1;
    /* 1: validate, counting each missing table once (the range is consecutive, so a table is
     * first needed at the page where its index changes) */
    for (u32 i = 0; i < pages; i++) {
        u64 v = iova + (u64)i * PG_SZ;
        int rc = walk(o, l0pa, v, &slot, &miss);

        if (rc < 0)
            return -1;
        if (rc == 0) {
            if (o->rd(o->ctx, slot))
                return -1;
            continue;
        }
        bool first_l1 = i == 0 || dcpzc_idx(v, 0) != dcpzc_idx(v - PG_SZ, 0);
        bool first_l2 = first_l1 || dcpzc_idx(v, 1) != dcpzc_idx(v - PG_SZ, 1);

        need += (miss == 1 && first_l1) + first_l2; /* here an L2 is always absent */
        if (need > DCPZC_MAX_TABLES)
            return -1;
    }
    /* 2: take every table from the pool before touching any entry */
    for (u32 i = 0; i < need; i++) {
        u64 t = o->alloc_table(o->ctx);

        if (!t || (t & (PG_SZ - 1)) || t >= PA_LIM)
            return -1;
        for (u32 j = 0; j < i; j++)
            if (pend[j] == t)
                return -1;
        pend[i] = t;
    }
    /* 3: write */
    for (u32 i = 0; i < pages; i++) {
        u64 v = iova + (u64)i * PG_SZ, t = l0pa;

        for (u32 l = 0; l < 2; l++) {
            u64 ea = t + 8 * dcpzc_idx(v, l), e = o->rd(o->ctx, ea);

            if (!e) {
                if (used >= need)
                    return -1; /* cannot happen: step 1 counted every missing table */
                e = table_ptr(pend[used++]);
                o->wr(o->ctx, ea, e);
            }
            t = ptr_pa(e);
        }
        o->wr(o->ctx, t + 8 * dcpzc_idx(v, 2), dcpzc_leaf(pa + (u64)i * PG_SZ, uncachable));
    }
    if (tables_allocated)
        *tables_allocated = need;
    return 0;
}

int dcpzc_unmap_range(const struct dcpzc_pt_ops *o, u64 l0pa, u64 iova, u64 pa, u32 pages, bool uncachable)
{
    u64 slot;
    u32 miss;

    if (!pages || ((iova | pa) & (PG_SZ - 1)) || !range_fits(iova, pages, IOVA_LIM) || !range_fits(pa, pages, PA_LIM))
        return -1;
    /* 1: every leaf is ours, before any write */
    for (u32 i = 0; i < pages; i++) {
        u64 v = iova + (u64)i * PG_SZ;

        if (walk(o, l0pa, v, &slot, &miss) || o->rd(o->ctx, slot) != dcpzc_leaf(pa + (u64)i * PG_SZ, uncachable))
            return -1;
    }
    /* 2: clear them */
    for (u32 i = 0; i < pages; i++) {
        if (walk(o, l0pa, iova + (u64)i * PG_SZ, &slot, &miss))
            return -1; /* cannot happen: step 1 walked the same tables */
        o->wr(o->ctx, slot, 0);
    }
    return 0;
}
