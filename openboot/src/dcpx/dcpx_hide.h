/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * dcpx_hide.h (OB_DCPX=1): the stage 2 side of the hide plan (dcpx_svc_core.h, section 5). The plan lists what the dcpext sessions' DMA
 * and registers reach; this takes every listed range out of the guest's tables before its first instruction and then asks the tables
 * again, page by page, whether anything of it is still mapped. Pure over struct el2_s2: no console, no parking (the caller parks).
 */
#ifndef DCPX_HIDE_H
#define DCPX_HIDE_H

#include "types.h"
#include "el2_stage2.h"
#include "dcpx/dcpx_svc_core.h"

enum {
    DCPX_HF_NONE,
    DCPX_HF_UNMAP,  /* stage 2 refused to unmap a range (not whole blocks, not in DRAM, no table left for a split) */
    DCPX_HF_MAPPED, /* after the unmaps a page of a listed range or table page is still mapped */
    DCPX_HF_PLAN,   /* no plan, a plan that is not ok, or a session latched now that the plan did not hold (R-D4) */
};

struct dcpx_hide_fail {
    int why;   /* DCPX_HF_* */
    u32 idx;   /* the range (DCPX_HF_UNMAP) or the table page (DCPX_HF_MAPPED, after the ranges: idx = nrng + table index) */
    u64 pa;    /* the page that failed, or the range base */
    u8 kind;   /* DCPX_HR_* of the range, 0xff for a table page */
    u32 tbl_mapped_before; /* 4 KiB pages of the plan's table pages the guest's tables mapped before the hide (counted, any outcome) */
};

/*
 * Blocks first (el2_s2_unmap, whole 2 MiB blocks), then DRAM pages (el2_s2_unmap_range), then register pages below DRAM
 * (el2_s2_unmap_page, one per 4 KiB). Then every 4 KiB page of every range and every table page of the plan is checked unmapped
 * (el2_s2_ipa_mapped). 0, or -1 with *f filled; what was unmapped before a failure stays unmapped. The caller flushes (TLBI).
 * latched_mask is the set of sessions latched now (R-D4): a plan that does not hold every one of them is refused before anything is unmapped.
 */
int dcpx_hide_apply(struct el2_s2 *s, const struct dcpx_hide_plan *p, u32 latched_mask, struct dcpx_hide_fail *f);

#endif
