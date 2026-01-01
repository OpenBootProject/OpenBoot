/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* devident.c: the device identity and the quirk query. A query before the init is loud (a trap here, a firmware panic on the image), an unknown
 * device has mask 0, and the exact (chip, board) pair is the scope of a quirk. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "devident.h"
#include "quirk_ids.h"

static char said[512];

int debug_printf(const char *fmt, ...)
{
    va_list ap;
    size_t n = strlen(said);

    va_start(ap, fmt);
    vsnprintf(said + n, sizeof said - n, fmt, ap);
    va_end(ap);
    return 0;
}

static void fresh(void)
{
    devident_test_reset();
    said[0] = 0;
}

TEST(devident_query_before_init_is_loud) {
    fresh();
    CHECK_EQ(devident_trap_count(), 0);
    CHECK(!quirk_on(QUIRK_PMC_DVFS_VOTER));
    CHECK_EQ(devident_trap_count(), 1);
}

TEST(devident_init_prints_quirks_line) {
    fresh();
    devident_init(0x8103, 0x0c);
    CHECK(devident()->entry == NULL);
    CHECK_EQ(devident()->tier, DEVTABLE_TIER_UNKNOWN);
    CHECK_EQ(devident()->quirk_mask, 0);
    CHECK_STR(said, "quirks: none (unknown device)\n");
    CHECK_EQ(devident_trap_count(), 0);
}

TEST(quirks_t6050_other_board_has_none) {
    fresh();
    devident_init(0x6050, 0x0d); /* the recorded scope change: a T6050 on another board loses both quirks */
    CHECK(devident()->entry == NULL);
    CHECK_EQ(devident()->tier, DEVTABLE_TIER_UNKNOWN);
    CHECK_EQ(devident()->quirk_mask, 0);
    CHECK(!quirk_on(QUIRK_PMC_DVFS_VOTER));
    CHECK(!quirk_on(QUIRK_MCC_ADT_CARVEOUTS));
}

TEST(devident_board_id_unreadable_gives_unknown) {
    fresh();
    devident_init(0x6050, ~0u);
    CHECK(devident()->entry == NULL);
    CHECK_EQ(devident()->quirk_mask, 0);
}

TEST(devident_m5_pro_mask) {
    fresh();
    devident_init(0x6050, 0x0c);
    CHECK(devident()->entry != NULL);
    CHECK_EQ(devident()->tier, DEVTABLE_TIER_SUPPORTED);
    CHECK_EQ(devident()->quirk_mask, QUIRK_PMC_DVFS_VOTER | QUIRK_MCC_ADT_CARVEOUTS);
    CHECK(quirk_on(QUIRK_PMC_DVFS_VOTER));
    CHECK(quirk_on(QUIRK_MCC_ADT_CARVEOUTS));
    CHECK_STR(said, "quirks: pmc-dvfs-voter mcc-adt-carveouts\n");
    CHECK_EQ(devident_trap_count(), 0);
}

TEST(quirks_t6051_has_none) {
    fresh();
    devident_init(0x6051, 0x0c);
    CHECK(devident()->entry != NULL);
    CHECK_EQ(devident()->tier, DEVTABLE_TIER_EXPERIMENTAL);
    CHECK_EQ(devident()->quirk_mask, 0);
    CHECK_STR(said, "quirks: none\n");
}
