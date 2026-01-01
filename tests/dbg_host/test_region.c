// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "dbg_test.h"
#include "lifeline.h"
#include "dbg/dbg_region.h"
#include "uefi_launch.h"

TEST(region_offsets_match_spec) {
    CHECK_EQ(DBG_DMA_OFF + DBG_DMA_SIZE, DBG_DART_OFF);
    CHECK_EQ(DBG_STACK_OFF + DBG_STACK_SIZE, 0x24C000);
    CHECK(DBG_STACK_OFF + DBG_STACK_SIZE <= DBG_REGION_SIZE);
    u32 offs[] = {DBG_CFG_OFF, DBG_MBOX_OFF, DBG_CRASH_OFF, DBG_DMA_OFF, DBG_DART_OFF, DBG_REASM_OFF,
                  DBG_TCP_OFF, DBG_RSP_OFF, DBG_TRACE_OFF, DBG_STACK_OFF};
    for (unsigned i = 0; i < sizeof offs / sizeof offs[0]; i++) CHECK_EQ(offs[i] & 0x3fff, 0);
    CHECK_EQ(DBG_RSP_OFF - DBG_TCP_OFF, 8 * (0x10000 + 0x20000));
}

TEST(region_below_lifeline) { CHECK(DBG_REGION_BASE + DBG_REGION_SIZE <= LIFELINE_REGION_BASE); }

TEST(regions_clear_of_any_slide) {
    CHECK(DBG_REGION_BASE >= 0x10019d3c000ull);
    CHECK_EQ(LIFELINE_LOG_BASE - DBG_REGION_BASE, 0x500000);
    CHECK(DBG_REGION_BASE >= UEFI_FD_BASE_LEGACY && LIFELINE_LOG_BASE + LIFELINE_LOG_SIZE <= UEFI_FD_BASE_LEGACY + UEFI_WINDOW_SIZE);
}

TEST(cfgpage_fits_16k) { CHECK(sizeof(struct dbg_cfgpage) <= 0x4000); }

TEST(ranges_overlap_edges) {
    CHECK(!dbg_ranges_overlap(0x1000, 0x1000, 0x2000, 0x10));
    CHECK(dbg_ranges_overlap(0x1000, 0x1001, 0x2000, 0x10));
}

TEST(kis_area_inside_freed_tcp_span) {
    CHECK(DBG_LINK_DEFER_OFF + DBG_LINK_BUF_SIZE <= DBG_RSP_OFF);
    CHECK_EQ(DBG_LINK_OFF % 0x4000, 0);
}

TEST(fbshot_window_after_stack_inside_region) {
    CHECK(DBG_FBSHOT_OFF >= DBG_STACK_OFF + DBG_STACK_SIZE);
    CHECK(DBG_FBSHOT_OFF + DBG_FBSHOT_SIZE <= DBG_REGION_SIZE);
    CHECK_EQ(DBG_FBSHOT_OFF & 0x3fff, 0);
}
