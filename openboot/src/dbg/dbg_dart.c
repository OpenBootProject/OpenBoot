/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "dbg/dbg_dart.h"

/* dart.c: DART_PTE_*, DART_T8020_PTE_*, DART_T6000_PTE_* and dart_map_page */
#define PAGE_SHIFT   14
#define PAGE_SIZE    SZ_16K
#define PAGE_MASK    (PAGE_SIZE - 1)
#define L2_SHIFT     25 /* one L2 table maps 2048 pages, 32 MiB */
#define INDEX_MASK   0x7ff
#define PTE_VALID    BIT(0)
#define PTE_SP_START GENMASK(63, 52)
#define PTE_SP_END   GENMASK(51, 40)
#define T8020_OFFSET GENMASK(39, 14)
#define T6000_OFFSET GENMASK(39, 10) /* also t8110 */
#define T8020_DISABLE_SP BIT(1)

static u64 offset_mask(enum dart_type_t type)
{
    return type == DART_T8020 ? T8020_OFFSET : T6000_OFFSET;
}

static u64 pte_offset(enum dart_type_t type, u64 pa)
{
    return FIELD_PREP(offset_mask(type), pa >> PAGE_SHIFT);
}

/* the bits every leaf PTE carries besides the offset */
static u64 pte_flags(enum dart_type_t type)
{
    u64 flags = FIELD_PREP(PTE_SP_END, 0xfff) | PTE_VALID;

    return type == DART_T8020 ? flags | T8020_DISABLE_SP : flags;
}

void dbg_dart_build(u64 *l1, u64 *l2, u64 l2_pa, u64 iova, u64 pa, u64 size, enum dart_type_t type)
{
    l1[(iova >> L2_SHIFT) & INDEX_MASK] = pte_offset(type, l2_pa) | PTE_VALID;
    for (u64 off = 0; off < size; off += PAGE_SIZE)
        l2[((iova + off) >> PAGE_SHIFT) & INDEX_MASK] = pte_offset(type, pa + off) | pte_flags(type);
}

u64 dbg_dart_translate(const u64 *l1, const u64 *l2, u64 l2_pa, u64 iova, enum dart_type_t type)
{
    u64 mask = offset_mask(type);
    u64 l1e = l1[(iova >> L2_SHIFT) & INDEX_MASK];
    u64 pte = l2[(iova >> PAGE_SHIFT) & INDEX_MASK];

    /* TTBR 0 only: l1 is the table behind it */
    if ((iova >> 36) & 3)
        return ~0ULL;
    /* the one L2 table the caller built */
    if (!(l1e & PTE_VALID) || (FIELD_GET(mask, l1e) << PAGE_SHIFT) != l2_pa)
        return ~0ULL;
    if (!(pte & PTE_VALID))
        return ~0ULL;
    return (FIELD_GET(mask, pte) << PAGE_SHIFT) | (iova & PAGE_MASK);
}
