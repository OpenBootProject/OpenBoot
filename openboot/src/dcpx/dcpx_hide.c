// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dcpx_hide.c: see dcpx_hide.h. */
#include "dcpx/dcpx_hide.h"

#define PG4K 0x1000ull
#define TBLSZ 0x4000ull /* a DART table page, as the plan lists it */

static int fail_at(struct dcpx_hide_fail *f, int why, u32 idx, u64 pa, u8 kind)
{
    f->why = why;
    f->idx = idx;
    f->pa = pa;
    f->kind = kind;
    return -1;
}

static bool unmap_one(struct el2_s2 *s, const struct dcpx_hide_rng *r)
{
    if (!r->len || (r->pa | r->len) & (PG4K - 1) || r->pa + r->len < r->pa)
        return false;
    switch (r->kind) {
    case DCPX_HR_DRAM_BLOCK:
        return el2_s2_unmap(s, r->pa, r->len);
    case DCPX_HR_DRAM_PAGE:
        return el2_s2_unmap_range(s, r->pa, r->len) >= 0;
    case DCPX_HR_MMIO_PAGE:
        for (u64 a = r->pa; a < r->pa + r->len; a += PG4K)
            if (el2_s2_unmap_page(s, a) < 0)
                return false;
        return true;
    default:
        return false;
    }
}

int dcpx_hide_apply(struct el2_s2 *s, const struct dcpx_hide_plan *p, u32 latched_mask, struct dcpx_hide_fail *f)
{
    static const u8 order[] = {DCPX_HR_DRAM_BLOCK, DCPX_HR_DRAM_PAGE, DCPX_HR_MMIO_PAGE};

    f->why = DCPX_HF_NONE;
    f->idx = 0;
    f->pa = 0;
    f->kind = 0;
    f->tbl_mapped_before = 0;
    if (!dcpx_hide_launch_ok(p, latched_mask))
        return fail_at(f, DCPX_HF_PLAN, 0, 0, 0xff);
    /* an unknown kind is refused before anything is touched */
    for (u32 i = 0; i < p->nrng; i++)
        if (p->rng[i].kind > DCPX_HR_MMIO_PAGE)
            return fail_at(f, DCPX_HF_UNMAP, i, p->rng[i].pa, p->rng[i].kind);
    for (u32 i = 0; i < p->ntbl; i++)
        for (u64 a = p->tbl[i].pa; a < p->tbl[i].pa + TBLSZ; a += PG4K)
            f->tbl_mapped_before += el2_s2_ipa_mapped(s, a);
    /* whole blocks before any page split, then DRAM pages, then the registers */
    for (u32 k = 0; k < sizeof order; k++)
        for (u32 i = 0; i < p->nrng; i++)
            if (p->rng[i].kind == order[k] && !unmap_one(s, &p->rng[i]))
                return fail_at(f, DCPX_HF_UNMAP, i, p->rng[i].pa, p->rng[i].kind);
    /* the second look: every page of every range, and every table page, asked of the tables as built */
    for (u32 i = 0; i < p->nrng; i++)
        for (u64 a = p->rng[i].pa; a < p->rng[i].pa + p->rng[i].len; a += PG4K)
            if (el2_s2_ipa_mapped(s, a))
                return fail_at(f, DCPX_HF_MAPPED, i, a, p->rng[i].kind);
    for (u32 i = 0; i < p->ntbl; i++)
        for (u64 a = p->tbl[i].pa; a < p->tbl[i].pa + TBLSZ; a += PG4K)
            if (el2_s2_ipa_mapped(s, a))
                return fail_at(f, DCPX_HF_MAPPED, p->nrng + i, a, 0xff);
    return 0;
}
