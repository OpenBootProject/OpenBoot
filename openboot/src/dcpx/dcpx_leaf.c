/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* dcpx_leaf.c: the leaf rules of the W3 no-wait DART primitives (see dcpx_leaf.h). Pure: no MMIO, no print, no wait, no allocation. */
#include "dcpx/dcpx_leaf.h"

int dcpx_slot_iova_ok(u64 iova, u32 pages, u32 *slot)
{
    u64 off, sl;

    if (!pages || pages > DCPX_SLOT_MAX_PAGES || (iova & (DCPX_SLOT_PAGE - 1)) || iova < DCPX_SLOT_IOVA_BASE)
        return 0;
    off = iova - DCPX_SLOT_IOVA_BASE;
    sl = off / DCPX_SLOT_SPAN;
    if (sl >= DCPX_SLOT_COUNT || (off % DCPX_SLOT_SPAN) + (u64)pages * DCPX_SLOT_PAGE > DCPX_SLOT_SPAN)
        return 0;
    if (slot)
        *slot = (u32)sl;
    return 1;
}

int dcpx_layer_ok(u64 iova, u32 w, u32 h, u32 stride)
{
    u64 bytes = (u64)stride * h, pages = (bytes + DCPX_SLOT_PAGE - 1) / DCPX_SLOT_PAGE;

    if (!w || !h || w > 0x10000u || h > 0x10000u || stride < (u64)w * 4 || !bytes || pages > DCPX_SLOT_MAX_PAGES)
        return 0;
    return dcpx_slot_iova_ok(iova, (u32)pages, NULL);
}

/* the window rule and the range of THAT slot: 0 when both hold */
static int leaf_bound(const struct dcpx_range *adm, unsigned nadm, u64 iova, u64 pa, u32 pages)
{
    u32 slot;

    if (!adm || !dcpx_slot_iova_ok(iova, pages, &slot) || slot >= nadm || (pa & (DCPX_SLOT_PAGE - 1)))
        return DCPX_LEAF_E_BOUND;
    if (!dcpx_range_inside(pa, (u64)pages * DCPX_SLOT_PAGE, adm[slot].pa, adm[slot].len))
        return DCPX_LEAF_E_BOUND;
    return 0;
}

int dcpx_leaf_map(const struct dcpzc_pt_ops *o, u64 l0, const struct dcpx_range *adm, unsigned nadm, u64 iova, u64 pa, u32 pages, bool uncachable)
{
    int rc = leaf_bound(adm, nadm, iova, pa, pages);

    return rc ? rc : dcpzc_map_range(o, l0, iova, pa, pages, uncachable, NULL);
}

int dcpx_leaf_unmap(const struct dcpzc_pt_ops *o, u64 l0, const struct dcpx_range *adm, unsigned nadm, u64 iova, u64 pa, u32 pages, bool uncachable)
{
    int rc = leaf_bound(adm, nadm, iova, pa, pages);

    return rc ? rc : dcpzc_unmap_range(o, l0, iova, pa, pages, uncachable);
}

int dcpx_leaf_probe(const struct dcpzc_pt_ops *o, u64 l0, u64 iova, u64 pa, bool uncachable)
{
    u64 pte;
    int rc;

    if (!dcpx_slot_iova_ok(iova, 1, NULL))
        return -1;
    rc = dcpzc_lookup(o, l0, iova, &pte);
    if (rc == 1)
        return 0;
    if (rc < 0)
        return -1;
    return pte == dcpzc_leaf(pa, uncachable) ? 1 : -1;
}
