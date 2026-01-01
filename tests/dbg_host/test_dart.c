// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dbg_dart.c: the static DART tables, walked the way the hardware does. */
#include <string.h>
#include "dbg_test.h"
#include "dbg/dbg_dart.h"
#include "dbg/dbg_region.h"

TEST(dart_tables_map_dma_window) {   /* the three types of dart.c:295-303; geometry is dart.c's, so the check walks pages around the window */
    static u64 l1[16384], l2[2048]; enum dart_type_t ts[] = {DART_T8020, DART_T6000, DART_T8110};
    for (unsigned k = 0; k < 3; k++) {
        /* the t8020 PTE and L1 entry hold PA bits 39:14 only, below the region: that type is checked on the same pages 2^40 lower */
        u64 lim = ts[k] == DART_T8020 ? MASK(40) : ~0ULL;
        u64 pa0 = (DBG_REGION_BASE + DBG_DMA_OFF) & lim, l2pa = (DBG_REGION_BASE + DBG_DART_OFF + 0x4000) & lim;
        memset(l1, 0, sizeof l1); memset(l2, 0, sizeof l2);
        dbg_dart_build(l1, l2, l2pa, DBG_IOVA_BASE_DEFAULT, pa0, DBG_DMA_SIZE, ts[k]);
        unsigned mapped = 0;
        for (int p = -64; p < 22 + 64; p++) {
            u64 pa = dbg_dart_translate(l1, l2, l2pa, DBG_IOVA_BASE_DEFAULT + (u64)(s64)p * 0x4000, ts[k]);
            if (p >= 0 && p < 22) { CHECK_EQ(pa, pa0 + (u64)p * 0x4000); mapped++; } else CHECK_EQ(pa, ~0ULL);
        }
        CHECK_EQ(mapped, 22);   /* 0x58000 / 0x4000 */
    }
}
