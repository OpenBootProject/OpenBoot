// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* devtable.c: the run-time lookup over the table generated from the repository descriptors (devices/ + tools/devgen). The descriptor-vs-ADT
 * agreement tests are in the second half of this file. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dbg_test.h"
#include "adt.h"
#include "devlayout.h"
#include "devtable.h"
#include "j716s_layout.h"

TEST(table_is_generated_and_nonempty) {
    CHECK(devtable_count() >= 1);
    CHECK(devtable_at(0) != NULL);
    CHECK(devtable_at(devtable_count()) == NULL);
}

TEST(m5_pro_found_by_exact_chip_and_board) {
    const struct devtable_entry *e = devtable_find(0x6050, 0x0c);

    CHECK(e != NULL);
    CHECK(strcmp(e->soc, "t6050") == 0);
    CHECK(strcmp(e->board, "j716s") == 0);
    CHECK_EQ(e->tier, DEVTABLE_TIER_SUPPORTED);
    CHECK(devtable_find(0x6051, 0x0c) != e); /* chip-id 0x6051 has its own, experimental descriptor */
    CHECK(devtable_find(0x6051, 0x0c) != NULL);
    CHECK_EQ(devtable_find(0x6051, 0x0c)->tier, DEVTABLE_TIER_EXPERIMENTAL);
}

TEST(unknown_pair_is_tier_unknown_with_no_chip_only_fallback) {
    CHECK(devtable_find(0x6050, 0x0d) == NULL);
    CHECK(devtable_find(0x8103, 0x0c) == NULL);
    CHECK(devtable_find(0, 0) == NULL);
    CHECK(devtable_find(~0u, ~0u) == NULL);
    CHECK_EQ(devtable_tier(0x6050, 0x0d), DEVTABLE_TIER_UNKNOWN);
    CHECK_EQ(devtable_tier(0x6050, 0x0c), DEVTABLE_TIER_SUPPORTED);
}

TEST(find_chip_is_the_soc_level_lookup) {
    CHECK(devtable_find_chip(0x6050) == devtable_find(0x6050, 0x0c));
    CHECK(devtable_find_chip(0x6051) == devtable_find(0x6051, 0x0c));
    CHECK(devtable_find_chip(0x6051) != devtable_find_chip(0x6050));
    CHECK(devtable_find_chip(0x6041) == NULL);
}

TEST(every_entry_is_well_formed) {
    for (unsigned i = 0; i < devtable_count(); i++) {
        const struct devtable_entry *e = devtable_at(i);

        CHECK(e->name && e->soc && e->board);
        CHECK(e->n_chip_ids >= 1 && e->n_chip_ids <= DEVTABLE_MAX_IDS);
        CHECK(e->n_board_ids >= 1 && e->n_board_ids <= DEVTABLE_MAX_IDS);
        CHECK(e->n_quirks <= DEVTABLE_MAX_QUIRKS);
        CHECK(e->tier == DEVTABLE_TIER_SUPPORTED || e->tier == DEVTABLE_TIER_EXPERIMENTAL);
        for (unsigned j = i + 1; j < devtable_count(); j++) {
            const struct devtable_entry *o = devtable_at(j);

            for (u32 a = 0; a < e->n_chip_ids; a++)
                for (u32 b = 0; b < e->n_board_ids; b++)
                    CHECK(devtable_find(e->chip_ids[a], e->board_ids[b]) == e); /* no pair claimed twice */
            CHECK(strcmp(e->board, o->board) != 0 || strcmp(e->soc, o->soc) != 0);
        }
    }
}

/* ---- the descriptor agrees with the ADT fixture of the same board (the CI-style check) ---- */
extern u32 adt_shim_size;
void *adt;

static void load_fixture(void)
{
    const char *path = getenv("OPENBOOT_DEVLAYOUT_ADT");
    FILE *f = fopen(path ? path : "../../devices/t6050/j716s/adt-min.bin", "rb");
    u8 *b;
    long n;

    if (!f) {
        fprintf(stderr, "devtable fixture missing\n");
        exit(2);
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc(n);
    if (fread(b, 1, n, f) != (size_t)n)
        exit(2);
    fclose(f);
    adt_shim_size = (u32)n;
    adt = b;
}

static u32 chosen_u32(const char *name)
{
    int ch = adt_path_offset(adt, "/chosen");
    u32 len = 0;
    const u8 *p = ch >= 0 ? adt_getprop(adt, ch, name, &len) : NULL;

    CHECK(p && len == 4);
    return p ? (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24 : ~0u;
}

TEST(descriptor_matches_the_fixture_adt_identity) {
    const struct devtable_entry *e;

    load_fixture();
    e = devtable_find(chosen_u32("chip-id"), chosen_u32("board-id"));
    CHECK(e != NULL);
    CHECK_EQ(chosen_u32("chip-id"), 0x6050); /* the fixture is the maintainer's T6050 dump */
    CHECK_EQ(chosen_u32("board-id"), 0x0c);
}

TEST(descriptor_layout_equals_the_adt_derivation) {
    const struct devtable_entry *e;
    struct dl_early d;
    u64 b = 0, en = 0, rb = 0, rs = 0;

    load_fixture();
    e = devtable_find(chosen_u32("chip-id"), chosen_u32("board-id"));
    CHECK(e && (e->have & DEVTABLE_HAVE_LAYOUT));
    CHECK_EQ(dl_dram_from_adt(adt, &b, &en), DL_OK);
    CHECK_EQ(e->dram_base, b);
    CHECK_EQ(e->dram_end, en);
    CHECK_EQ(dl_carveout_region(adt, DL_ISLAND_REGION_ID, &rb, &rs), DL_OK);
    CHECK_EQ(e->island_anchor, rb + rs);
    CHECK_EQ(dl_early_regions(adt, 0, &d), DL_OK);
    CHECK_EQ(d.source, DL_PLACE_ISLAND);
    CHECK_EQ(e->island_anchor, d.anchor);
    CHECK_EQ(e->lifeline_log_base, d.lifeline_log_base);
    CHECK_EQ(e->dbg_base, d.dbg_base);
}

TEST(descriptor_layout_equals_the_independent_m5_reference) {
    const struct devtable_entry *e = devtable_find(0x6050, 0x0c);

    CHECK(e && (e->have & DEVTABLE_HAVE_LAYOUT));
    CHECK_EQ(e->dram_base, M5_DRAM_BASE);
    CHECK_EQ(e->dram_end, M5_DRAM_END);
    CHECK_EQ(e->island_anchor, M5_ISLAND_ANCHOR);
    CHECK_EQ(e->lifeline_log_base, M5_LIFELINE_LOG_BASE);
    CHECK_EQ(e->dbg_base, M5_DBG_REGION_BASE);
}

TEST(descriptor_cpu_data_equals_the_old_constants) {
    const struct devtable_entry *e = devtable_find_chip(0x6050);

    CHECK(e && (e->have & DEVTABLE_HAVE_MASK_STRIDE));
    CHECK_EQ(e->mask_stride, 6); /* the old smp.c literal: T6050/T6051 clusters have six cores */
}

TEST(t6051_layout_and_stride_equal_t6050) {
    const struct devtable_entry *a = devtable_find_chip(0x6050), *b = devtable_find_chip(0x6051);

    CHECK(a && b);
    CHECK_EQ(a->dram_base, b->dram_base);
    CHECK_EQ(a->dram_end, b->dram_end);
    CHECK_EQ(a->island_anchor, b->island_anchor);
    CHECK_EQ(a->lifeline_log_base, b->lifeline_log_base);
    CHECK_EQ(a->dbg_base, b->dbg_base);
    CHECK_EQ(a->mask_stride, b->mask_stride);
    CHECK_EQ(b->have & DEVTABLE_HAVE_PSC, 0);
}
