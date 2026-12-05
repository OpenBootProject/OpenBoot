// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* avdkmd core: page tables of dart-avd0 (Apple t8110 DART), written fresh from the register facts of AVD.md T3.2 step 4 and the AppleT8110DART observation
 * (4b): 16 KiB pages, 2048 8-byte entries per table, table pointer = ((pa >> 14) << 10) | 1, leaf = same PA field + subpage end 0xfff (bits 51:40) + valid.
 * M5 t8110 DARTs walk 3 levels (index bits 46:36, 35:25, 24:14); 2 levels (bits 35:25, 24:14) is kept as a fallback. Pure logic: table memory comes
 * from a callback, so the host test builds the same tables and walks them back. */
#ifndef AVD_DART_H
#define AVD_DART_H
#include "avd_types.h"

#define AVD_DART_PG_SHIFT 14u
#define AVD_DART_PG_SIZE 0x4000u
#define AVD_DART_ENTRIES 2048u
#define AVD_DART_MAX_TABLES 16u
#define AVD_DART_PA_LIM (1ull << 42)

struct avd_dart_tbl {
    u64 *va;
    u64 pa;
};

struct avd_dart_pt {
    u32 levels;                 /* 2 or 3 */
    u32 ntbl;
    struct avd_dart_tbl tbl[AVD_DART_MAX_TABLES]; /* tbl[0] = root */
    void *ctx;
    u64 *(*alloc)(void *ctx, u64 *pa); /* a zeroed, 16 KiB aligned table page, or NULL */
    void (*release)(void *ctx, u64 *va);
    u64 npages;
};

u64 avd_dart_pte_leaf(u64 pa);
u64 avd_dart_pte_table(u64 pa);
u32 avd_dart_ttbr(u64 root_pa);                 /* TTBR register value: valid | PA[41:14] << 2 */
u64 avd_dart_iova_limit(u32 levels);            /* exclusive */
int avd_dart_init(struct avd_dart_pt *pt, u32 levels, u64 *(*alloc)(void *, u64 *), void (*release)(void *, u64 *), void *ctx); /* allocates the root; 0 = ok */
void avd_dart_release(struct avd_dart_pt *pt);
int avd_dart_map(struct avd_dart_pt *pt, u64 dva, u64 pa, u64 bytes); /* all 16 KiB aligned; refuses overlap and PA >= 2^42; 0 = ok */
int avd_dart_translate(const struct avd_dart_pt *pt, u64 dva, u64 *pa); /* walk through the tables built here; 0 = mapped */
u64 avd_dart_root_pa(const struct avd_dart_pt *pt);

/* dart-tunables-instance-0 of the ADT (22 records, AVD.md T3.2 step 4): read-modify-write at R_DART + off */
struct avd_dart_tun {
    u32 off;
    u32 mask;
    u32 value;
};
extern const struct avd_dart_tun avd_dart_tunables[];
extern const u32 avd_dart_tunables_count;
#endif
