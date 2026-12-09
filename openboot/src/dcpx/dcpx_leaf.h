/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * dcpx_leaf.h: the leaf rules of the W3 no-wait DART primitives of dcpx.c (guard items G-1 and G-2), as pure functions over the page-table
 * accessors of dcp_zc_dart.h, so that a host test runs exactly what dcpx.c calls.
 *
 *  - A leaf is written (dcpx_leaf_map) only inside the slot window of the display (iova = DCPX_SLOT_IOVA_BASE + slot * DCPX_SLOT_SPAN, the
 *    whole run inside that one slot's span), and only for a PA range that lies wholly inside the range admitted for THAT slot. The admission
 *    (dcpx_map_check: guest window, not EL2 / hidden / pool / table pages; the flip core's size rule; the stage-2 guest-RAM check) is done by
 *    the glue before the range is recorded; this file never admits anything.
 *  - A leaf is cleared (dcpx_leaf_unmap) only when it is exactly the leaf dcpx wrote for that PA (dcpzc_unmap_range: all-or-nothing, an iBoot
 *    or foreign leaf, an empty slot or another PA refuses and writes nothing), and under the same window and range rule.
 *  - dcpx_leaf_probe is a read: 1 = exactly our leaf, 0 = empty, < 0 = anything else (or outside the window).
 */
#ifndef DCPX_LEAF_H
#define DCPX_LEAF_H

#include "types.h"
#include "dcp_zc_dart.h"
#include "dcpx/dcpx_proto.h"

/* the same numbers as dcp_flip.h's DCPF_IOVA_BASE / DCPF_SLOT_SPAN / DCPF_PAGE / DCPF_SLOTS / DCPF_MAX_PAGES (asserted in dcpx_svc_core.c) */
#define DCPX_SLOT_IOVA_BASE 0x10020000000ull
#define DCPX_SLOT_SPAN      (64ull << 20)
#define DCPX_SLOT_PAGE      0x4000ull
#define DCPX_SLOT_COUNT     8u
#define DCPX_SLOT_MAX_PAGES 4096u

/* 1 when [iova, iova + pages pages) is page aligned and lies inside the span of one slot (*slot gets it, may be NULL) */
int dcpx_slot_iova_ok(u64 iova, u32 pages, u32 *slot);
/* the numbers of a set_layer (dcpx_ib_post_layer): iova inside one slot's span for stride * h bytes, w and h non-zero, stride >= w * 4, one
 * slot's worth at most. 1 or 0. */
int dcpx_layer_ok(u64 iova, u32 w, u32 h, u32 stride);

#define DCPX_LEAF_E_BOUND (-2) /* window or admitted-range rule refused it: nothing was done */
/* 0 done; DCPX_LEAF_E_BOUND; or dcpzc_map_range's -1 (a leaf already there, no table, ...) */
int dcpx_leaf_map(const struct dcpzc_pt_ops *o, u64 l0, const struct dcpx_range *adm, unsigned nadm, u64 iova, u64 pa, u32 pages, bool uncachable);
/* 0 done (every leaf was ours and is cleared); DCPX_LEAF_E_BOUND; -1 with nothing written (a leaf is not exactly ours) */
int dcpx_leaf_unmap(const struct dcpzc_pt_ops *o, u64 l0, const struct dcpx_range *adm, unsigned nadm, u64 iova, u64 pa, u32 pages, bool uncachable);
int dcpx_leaf_probe(const struct dcpzc_pt_ops *o, u64 l0, u64 iova, u64 pa, bool uncachable);

#endif
