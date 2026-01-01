/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The static DART tables of the DBG region (spec 5.2): pure arithmetic over dart.c's PTE and L1
 * formats, so the debug-core boundary check covers it and the host tests walk what it builds.
 * dbg_prepare.c writes them into the region and programs the DART.
 */

#ifndef DBG_DART_H
#define DBG_DART_H

#include "dart.h"
#include "types.h"

/* Maps size bytes at pa to iova, 16 KiB pages, under TTBR 0: l1 is its L1 table and l2 the one L2
 * table (at physical address l2_pa) the range sits in. Both tables are zero on entry, the range is
 * 16 KiB aligned and does not cross a 32 MiB L2 span. */
void dbg_dart_build(u64 *l1, u64 *l2, u64 l2_pa, u64 iova, u64 pa, u64 size, enum dart_type_t type);

/* The walk the hardware makes over those tables: the physical address iova maps to, or ~0ULL. */
u64 dbg_dart_translate(const u64 *l1, const u64 *l2, u64 l2_pa, u64 iova, enum dart_type_t type);

#endif
