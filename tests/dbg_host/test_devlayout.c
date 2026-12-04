// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* devlayout.c: values derived from the ADT / boot_args against the M5 Pro constants they will replace. The ADT is the trimmed M5 Pro
 * fixture ../../devices/t6050/j716s/adt-min.bin (mk_t6050_adt.py; source: the unedited runtime ADT of raw EL2 OpenBoot on T6050). The fixture is
 * read from OPENBOOT_DEVLAYOUT_ADT or ../../devices/t6050/j716s/adt-min.bin next to this test's working directory. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dbg_test.h"
#include "adt.h"
#include "devlayout.h"
#include "dbg/dbg_region.h"
#include "lifeline.h"
#include "el2_stage2.h"
#include "uefi_launch.h"
#include "heap_holes.h"
#include "j716s_layout.h"

extern u32 adt_shim_size;
void *adt;

static u8 *load(const char *def)
{
    const char *path = getenv("OPENBOOT_DEVLAYOUT_ADT");
    FILE *f = fopen(path ? path : def, "rb");
    u8 *b;
    long n;

    if (!f) {
        fprintf(stderr, "devlayout fixture missing: %s\n", path ? path : def);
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
    return b;
}

static u8 *fx(void)
{
    return load("../../devices/t6050/j716s/adt-min.bin");
}

/* A tiny ADT builder for the negative tests. */
static u8 nb[4096];
static u32 nlen;
static void w32(u32 v)
{
    memcpy(nb + nlen, &v, 4);
    nlen += 4;
}
static void node(u32 nprops, u32 nchild)
{
    w32(nprops);
    w32(nchild);
}
static void prop(const char *name, const void *v, u32 len)
{
    memset(nb + nlen, 0, 32);
    strcpy((char *)nb + nlen, name);
    nlen += 32;
    w32(len);
    memcpy(nb + nlen, v, len);
    memset(nb + nlen + len, 0, (4 - len % 4) % 4);
    nlen += (len + 3) / 4 * 4;
}
static void use_nb(void)
{
    adt_shim_size = nlen;
    adt = nb;
}

/* ---- DRAM ---- */
TEST(dram_from_adt_equals_the_stage2_constants) {
    u64 b = 0, e = 0;
    fx();
    CHECK_EQ(dl_dram_from_adt(adt, &b, &e), DL_OK);
    CHECK_EQ(b, M5_DRAM_BASE);
    CHECK_EQ(e, M5_DRAM_END);
    CHECK_EQ(e >> 30, M5_L2_TABLES);
    CHECK(M5_L2_TABLES <= EL2_S2_L2_TABLES); /* the M5 Pro fits the compile-time bound */
}

TEST(dram_from_boot_args_equals_the_adt_and_the_constants) {
    u64 b = 0, e = 0, ab = 0, ae = 0;
    fx();
    CHECK_EQ(dl_dram_from_adt(adt, &ab, &ae), DL_OK);
    /* explicit inputs, not logged values: any phys_base inside the first 4 GiB of DRAM aligns down to the DRAM base */
    CHECK_EQ(dl_dram_from_boot_args(0x10004000000ULL, 0xC00000000ULL, &b, &e), DL_OK);
    CHECK_EQ(b, ab);
    CHECK_EQ(e, ae);
    CHECK_EQ(dl_dram_from_boot_args(0x10000000000ULL, 0xC00000000ULL, &b, &e), DL_OK);
    CHECK_EQ(b, M5_DRAM_BASE);
    CHECK_EQ(e, M5_DRAM_END);
}

TEST(dram_window_equals_the_old_constants_from_adt_and_from_boot_args) {
    u64 b = 0, e = 0;
    int src = 0;
    fx();
    CHECK_EQ(dl_dram_window(adt, 0x10004000000ULL, 0xC00000000ULL, &b, &e, &src), DL_OK);
    CHECK_EQ(b, M5_DRAM_BASE);
    CHECK_EQ(e, M5_DRAM_END);
    CHECK_EQ(src, DL_DRAM_ADT);
    /* an ADT without /chosen dram-*: boot_args give the same window */
    nlen = 0;
    node(1, 0);
    prop("name", "", 1);
    use_nb();
    CHECK_EQ(dl_dram_window(adt, 0x10004000000ULL, 0xC00000000ULL, &b, &e, &src), DL_OK);
    CHECK_EQ(b, M5_DRAM_BASE);
    CHECK_EQ(e, M5_DRAM_END);
    CHECK_EQ(src, DL_DRAM_BOOT_ARGS);
    CHECK_EQ(dl_dram_window(adt, 0, 0, &b, &e, &src), DL_E_RANGE);
    CHECK_EQ(dl_dram_window(adt, 1, 1, NULL, &e, &src), DL_E_ARG);
}

TEST(dram_check_accepts_m5_and_refuses_what_the_static_tables_cannot_hold) {
    CHECK_EQ(dl_dram_check(M5_DRAM_BASE, M5_DRAM_END, EL2_S2_MAX_DRAM_END), DL_OK);
    CHECK_EQ(dl_dram_check(M5_DRAM_BASE, EL2_S2_MAX_DRAM_END, EL2_S2_MAX_DRAM_END), DL_OK); /* exactly the bound */
    CHECK_EQ(dl_dram_check(M5_DRAM_BASE, EL2_S2_MAX_DRAM_END + (1ULL << 30), EL2_S2_MAX_DRAM_END), DL_E_RANGE);
    CHECK_EQ(dl_dram_check(M5_DRAM_BASE, M5_DRAM_BASE, EL2_S2_MAX_DRAM_END), DL_E_RANGE);
    CHECK_EQ(dl_dram_check(0, M5_DRAM_END, EL2_S2_MAX_DRAM_END), DL_E_RANGE);
    CHECK_EQ(dl_dram_check(M5_DRAM_BASE + 0x200000, M5_DRAM_END, EL2_S2_MAX_DRAM_END), DL_E_FORMAT);
    CHECK_EQ(dl_dram_check(M5_DRAM_BASE, M5_DRAM_END - 0x1000, EL2_S2_MAX_DRAM_END), DL_E_FORMAT);
}

TEST(dram_negative_cases_fail_cleanly) {
    u64 b = 7, e = 7;
    u64 zero = 0, sz = 0x100000000ULL, huge = ~0ULL - 5;

    CHECK_EQ(dl_dram_from_boot_args(0x10004000000ULL, 0, &b, &e), DL_E_RANGE);
    CHECK_EQ(dl_dram_from_boot_args(0, 0xC00000000ULL, &b, &e), DL_E_RANGE);
    CHECK_EQ(dl_dram_from_boot_args(huge, 0xC00000000ULL, &b, &e), DL_E_RANGE);
    CHECK_EQ(dl_dram_from_boot_args(0x10004000000ULL, 0xC00000000ULL, NULL, &e), DL_E_ARG);
    CHECK_EQ(dl_dram_from_adt(NULL, &b, &e), DL_E_ARG);
    /* no /chosen */
    nlen = 0;
    node(1, 0);
    prop("name", "", 1);
    use_nb();
    CHECK_EQ(dl_dram_from_adt(adt, &b, &e), DL_E_NOPROP);
    /* /chosen without dram-size */
    nlen = 0;
    node(1, 1);
    prop("name", "", 1);
    node(2, 0);
    prop("name", "chosen", 7);
    prop("dram-base", &sz, 8);
    use_nb();
    CHECK_EQ(dl_dram_from_adt(adt, &b, &e), DL_E_NOPROP);
    /* dram-size zero, and base+size wrapping */
    nlen = 0;
    node(1, 1);
    prop("name", "", 1);
    node(3, 0);
    prop("name", "chosen", 7);
    prop("dram-base", &sz, 8);
    prop("dram-size", &zero, 8);
    use_nb();
    CHECK_EQ(dl_dram_from_adt(adt, &b, &e), DL_E_RANGE);
    nlen = 0;
    node(1, 1);
    prop("name", "", 1);
    node(3, 0);
    prop("name", "chosen", 7);
    prop("dram-base", &huge, 8);
    prop("dram-size", &sz, 8);
    use_nb();
    CHECK_EQ(dl_dram_from_adt(adt, &b, &e), DL_E_RANGE);
    /* a property of the wrong size */
    nlen = 0;
    node(1, 1);
    prop("name", "", 1);
    node(3, 0);
    prop("name", "chosen", 7);
    prop("dram-base", &sz, 4);
    prop("dram-size", &sz, 8);
    use_nb();
    CHECK_EQ(dl_dram_from_adt(adt, &b, &e), DL_E_FORMAT);
}

/* ---- AIC base ---- */
TEST(aic_base_equals_the_runtime_map_constant) {
    u64 a = 0;
    fx();
    CHECK_EQ(dl_aic_base(adt, &a), DL_OK);
    CHECK_EQ(a, 0x280400000ULL); /* uefi_launch.c g_rt[2] "AIC" */
}

TEST(aic_base_negative_cases_fail_cleanly) {
    u64 a = 7;
    u64 reg[2] = {0x80400000ULL, 0x1cc000ULL};
    u64 ranges[3] = {0, 0x200000000ULL, 0x10000000ULL}; /* covers child 0..0x10000000 only */
    u32 two = 2, three = 3;

    CHECK_EQ(dl_aic_base(NULL, &a), DL_E_ARG);
    nlen = 0;
    node(1, 0);
    prop("name", "", 1);
    use_nb();
    CHECK_EQ(dl_aic_base(adt, &a), DL_E_NOPROP);
    /* arm-io whose range does not cover the aic reg */
    nlen = 0;
    node(1, 1);
    prop("name", "", 1);
    node(4, 1);
    prop("name", "arm-io", 7);
    prop("#address-cells", &two, 4);
    prop("#size-cells", &two, 4);
    prop("ranges", ranges, 24);
    node(2, 0);
    prop("name", "aic", 4);
    prop("reg", reg, 16);
    use_nb();
    CHECK_EQ(dl_aic_base(adt, &a), DL_E_RANGE);
    /* an unsupported cell layout */
    nlen = 0;
    node(1, 1);
    prop("name", "", 1);
    node(4, 1);
    prop("name", "arm-io", 7);
    prop("#address-cells", &three, 4);
    prop("#size-cells", &two, 4);
    prop("ranges", ranges, 24);
    node(2, 0);
    prop("name", "aic", 4);
    prop("reg", reg, 16);
    use_nb();
    CHECK_EQ(dl_aic_base(adt, &a), DL_E_FORMAT);
    /* a ranges blob that is not a whole number of entries */
    nlen = 0;
    node(1, 1);
    prop("name", "", 1);
    node(4, 1);
    prop("name", "arm-io", 7);
    prop("#address-cells", &two, 4);
    prop("#size-cells", &two, 4);
    prop("ranges", ranges, 20);
    node(2, 0);
    prop("name", "aic", 4);
    prop("reg", reg, 16);
    use_nb();
    CHECK_EQ(dl_aic_base(adt, &a), DL_E_FORMAT);
}

/* ---- CPU topology ---- */
TEST(topology_of_the_fixture_is_18_cpus_in_3_clusters_of_6) {
    struct dl_topology t;
    fx();
    memset(&t, 0xff, sizeof(t));
    CHECK_EQ(dl_cpu_topology(adt, &t), DL_OK);
    CHECK_EQ(t.cpu_count, 18);
    CHECK_EQ(t.cluster_count, 3);
    CHECK_EQ(t.max_cores_per_cluster, 6);
    CHECK_EQ(t.cluster_cpus[0], 6);
    CHECK_EQ(t.cluster_cpus[1], 6);
    CHECK_EQ(t.cluster_cpus[2], 6);
}

TEST(topology_start_mask_bit_equals_smp_cpu_mask_bit_for_t6050) {
    struct dl_topology t;
    fx();
    CHECK_EQ(dl_cpu_topology(adt, &t), DL_OK);
    /* smp.c cpu_mask_bit: 1 << (6 * cluster + core) for T6050 */
    for (u32 cl = 0; cl < 3; cl++)
        for (u32 co = 0; co < 6; co++)
            CHECK_EQ(dl_cpu_mask_shift(&t, cl, co), 6 * cl + co);
    CHECK_EQ(dl_cpu_mask_shift(&t, 3, 0), 0xffffffffu); /* outside the topology */
    CHECK_EQ(dl_cpu_mask_shift(&t, 0, 6), 0xffffffffu);
}

TEST(topology_negative_cases_fail_cleanly) {
    struct dl_topology t;
    u32 r0 = 0, r1 = 0x100, rbad = 0x1000;

    CHECK_EQ(dl_cpu_topology(NULL, &t), DL_E_ARG);
    nlen = 0;
    node(1, 0);
    prop("name", "", 1);
    use_nb();
    CHECK_EQ(dl_cpu_topology(adt, &t), DL_E_NOPROP); /* no /cpus */
    nlen = 0;
    node(1, 1);
    prop("name", "", 1);
    node(1, 0);
    prop("name", "cpus", 5);
    use_nb();
    CHECK_EQ(dl_cpu_topology(adt, &t), DL_E_RANGE); /* no cpu */
    /* a cpu without reg */
    nlen = 0;
    node(1, 1);
    prop("name", "", 1);
    node(1, 1);
    prop("name", "cpus", 5);
    node(1, 0);
    prop("name", "cpu0", 5);
    use_nb();
    CHECK_EQ(dl_cpu_topology(adt, &t), DL_E_NOPROP);
    /* a cluster number beyond the bound */
    nlen = 0;
    node(1, 1);
    prop("name", "", 1);
    node(1, 1);
    prop("name", "cpus", 5);
    node(2, 0);
    prop("name", "cpu0", 5);
    prop("reg", &rbad, 4);
    use_nb();
    CHECK_EQ(dl_cpu_topology(adt, &t), DL_E_RANGE);
    /* two cpus with the same (cluster, core) */
    nlen = 0;
    node(1, 1);
    prop("name", "", 1);
    node(1, 2);
    prop("name", "cpus", 5);
    node(2, 0);
    prop("name", "cpu0", 5);
    prop("reg", &r0, 4);
    node(2, 0);
    prop("name", "cpu1", 5);
    prop("reg", &r0, 4);
    use_nb();
    CHECK_EQ(dl_cpu_topology(adt, &t), DL_E_FORMAT);
    /* a hole in the cluster numbers (cluster 1 without cluster 0) */
    nlen = 0;
    node(1, 1);
    prop("name", "", 1);
    node(1, 1);
    prop("name", "cpus", 5);
    node(2, 0);
    prop("name", "cpu0", 5);
    prop("reg", &r1, 4);
    use_nb();
    CHECK_EQ(dl_cpu_topology(adt, &t), DL_E_FORMAT);
}

/* ---- overlap of the fixed regions ---- */
TEST(m5_fixed_regions_do_not_overlap_each_other) {
    /* DBG and lifeline sit INSIDE the legacy UEFI window by design (lifeline.h), so the legacy window is checked by containment. */
    const struct dl_range r[] = {
        {"dbg", DBG_REGION_BASE, DBG_REGION_SIZE},
        {"lifeline", LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE},
        {"uefi default window", UEFI_FD_BASE_DEFAULT, M5_DRAM_END - UEFI_FD_BASE_DEFAULT},
    };
    u32 a = 99, b = 99;

    CHECK_EQ(dl_ranges_overlap(r, 3, &a, &b), 0);
    CHECK(DBG_REGION_BASE >= UEFI_FD_BASE_LEGACY && DBG_REGION_BASE + DBG_REGION_SIZE <= UEFI_FD_BASE_LEGACY + UEFI_WINDOW_SIZE);
    CHECK(LIFELINE_REGION_BASE >= UEFI_FD_BASE_LEGACY &&
          LIFELINE_REGION_BASE + LIFELINE_REGION_SIZE <= UEFI_FD_BASE_LEGACY + UEFI_WINDOW_SIZE);
    /* and the legacy window does not reach the default one */
    CHECK(UEFI_FD_BASE_LEGACY + UEFI_WINDOW_SIZE <= UEFI_FD_BASE_DEFAULT);
}

TEST(overlap_check_finds_a_collision_and_rejects_bad_input) {
    const struct dl_range r[] = {
        {"a", 0x1000, 0x1000},
        {"b", 0x3000, 0x1000},
        {"c", 0x3fff, 2},
    };
    const struct dl_range wrap[] = {{"w", ~0ULL - 1, 8}, {"x", 0, 1}};
    const struct dl_range zero[] = {{"z", 0x10, 0}, {"y", 0x10, 4}};
    u32 a = 99, b = 99;

    CHECK_EQ(dl_ranges_overlap(r, 2, &a, &b), 0);
    CHECK_EQ(dl_ranges_overlap(r, 3, &a, &b), 1);
    CHECK_EQ(a, 1);
    CHECK_EQ(b, 2);
    CHECK_EQ(dl_ranges_overlap(wrap, 2, &a, &b), -1); /* base + size wraps: refused, not silently accepted */
    CHECK_EQ(dl_ranges_overlap(zero, 2, &a, &b), -1); /* an empty region is a bug of the caller */
    CHECK_EQ(dl_ranges_overlap(NULL, 2, &a, &b), -1);
}

TEST(fixed_regions_lie_inside_the_derived_dram) {
    u64 b, e;
    fx();
    CHECK_EQ(dl_dram_from_adt(adt, &b, &e), DL_OK);
    CHECK(DBG_REGION_BASE >= b && DBG_REGION_BASE + DBG_REGION_SIZE <= e);
    CHECK(LIFELINE_REGION_BASE >= b && LIFELINE_REGION_BASE + LIFELINE_REGION_SIZE <= e);
    CHECK(UEFI_FD_BASE_LEGACY >= b && UEFI_FD_BASE_LEGACY + UEFI_WINDOW_SIZE <= e);
    CHECK(UEFI_FD_BASE_DEFAULT >= b && UEFI_FD_BASE_DEFAULT < e);
}

/* ---- early regions: rule A (the load island) and its fallback (the top of DRAM) ---- */
static u64 e45_base = 0x10004000000ULL, e45_size = 0x20000000ULL;

/* /chosen {dram-base, dram-size?} + carveout-memory-map {region-id-45?, other?}; the builder of the negative tests */
static void build_early(int with_dram, int with_island, u64 dram_base, u64 dram_size, int island_len)
{
    u64 isl[2] = {e45_base, e45_size};
    u64 other[2] = {0x10110000000ULL, 0x1000};
    u32 np = 1 + (with_dram ? 2 : 0);

    nlen = 0;
    node(1, 1);
    prop("name", "", 1);
    node(np, 1);
    prop("name", "chosen", 7);
    if (with_dram) {
        prop("dram-base", &dram_base, 8);
        prop("dram-size", &dram_size, 8);
    }
    node(2, 0);
    prop("name", "carveout-memory-map", 20);
    if (with_island)
        prop("region-id-45", isl, island_len);
    else
        prop("region-id-9", other, 16);
    use_nb();
}

TEST(early_regions_from_the_m5_island_equal_the_old_constants) {
    struct dl_early e;

    fx();
    CHECK_EQ(dl_early_regions(adt, 0, &e), DL_OK);
    CHECK_EQ(e.source, DL_PLACE_ISLAND);
    CHECK_EQ(e.lifeline_log_base, M5_LIFELINE_LOG_BASE);
    CHECK_EQ(e.lifeline_log_base, LIFELINE_LOG_BASE); /* what the firmware's macro reads (the host layout is the M5 one) */
    CHECK_EQ(LIFELINE_REGION_BASE, e.lifeline_log_base - 0x10000);
    CHECK_EQ(e.dbg_base, M5_DBG_REGION_BASE);
    CHECK_EQ(e.dbg_base, DBG_REGION_BASE);
    CHECK_EQ(e.anchor, 0x10024000000ULL);
    CHECK_EQ(e.dram_base, M5_DRAM_BASE);
    CHECK_EQ(e.dram_end, M5_DRAM_END);
    /* the boot_args fallback argument is not consulted when the ADT answers */
    CHECK_EQ(dl_early_regions(adt, 0x10bc00000000ULL, &e), DL_OK);
    CHECK_EQ(e.lifeline_log_base, M5_LIFELINE_LOG_BASE);
    /* the carveout record itself */
    {
        u64 b = 0, s = 0;
        CHECK_EQ(dl_carveout_region(adt, 45, &b, &s), DL_OK);
        CHECK_EQ(b, 0x10004000000ULL);
        CHECK_EQ(s, 0x20000000ULL);
        CHECK_EQ(dl_carveout_region(adt, 100000, &b, &s), DL_E_NOPROP);
    }
}

TEST(early_regions_fall_back_to_the_dram_top_at_the_same_offsets) {
    struct dl_early e;

    /* no region-45 in the map: the block sits at the same offsets below the top of /chosen's DRAM */
    build_early(1, 0, 0x10000000000ULL, 0xC00000000ULL, 16);
    CHECK_EQ(dl_early_regions(adt, 0, &e), DL_OK);
    CHECK_EQ(e.source, DL_PLACE_DRAM_TOP);
    CHECK_EQ(e.anchor, 0x10c00000000ULL);
    CHECK_EQ(e.lifeline_log_base, 0x10c00000000ULL - 0xb00000);
    CHECK_EQ(e.dbg_base, 0x10c00000000ULL - 0x1000000);
    /* a top that is not on the alignment rounds DOWN (1 MiB for the log, 16 MiB for the debug region), never up toward the carveouts above */
    build_early(1, 0, 0x10000000000ULL, 0xC00123000ULL, 16);
    CHECK_EQ(dl_early_regions(adt, 0, &e), DL_OK);
    CHECK_EQ(e.lifeline_log_base, 0x10bff600000ULL);
    CHECK_EQ(e.dbg_base, 0x10bff000000ULL);
    /* no DRAM in /chosen: the caller's top (boot_args phys_base + mem_size) is used; without it there is nothing to place against */
    build_early(0, 0, 0, 0, 16);
    CHECK_EQ(dl_early_regions(adt, 0x10c00000000ULL, &e), DL_OK);
    CHECK_EQ(e.source, DL_PLACE_DRAM_TOP);
    CHECK_EQ(e.lifeline_log_base, 0x10c00000000ULL - 0xb00000);
    CHECK_EQ(dl_early_regions(adt, 0, &e), DL_E_NOPROP);
    /* no carveout map node at all behaves as "no region-45" */
    nlen = 0;
    node(1, 1);
    prop("name", "", 1);
    node(1, 0);
    prop("name", "chosen", 7);
    use_nb();
    CHECK_EQ(dl_early_regions(adt, 0x10c00000000ULL, &e), DL_OK);
    CHECK_EQ(e.source, DL_PLACE_DRAM_TOP);
}

TEST(early_regions_refuse_what_they_cannot_place) {
    struct dl_early e;
    u64 b = 0, s = 0;

    CHECK_EQ(dl_early_regions(NULL, 0, &e), DL_E_ARG);
    fx();
    CHECK_EQ(dl_early_regions(adt, 0, NULL), DL_E_ARG);
    /* a region-45 record that is not 16 bytes is malformed: refused, not "no island" (a guess would hide a layout change) */
    build_early(1, 1, 0x10000000000ULL, 0xC00000000ULL, 8);
    CHECK_EQ(dl_early_regions(adt, 0, &e), DL_E_FORMAT);
    CHECK_EQ(dl_carveout_region(adt, 45, &b, &s), DL_E_FORMAT);
    /* an island too small for the 16 MiB block below its end */
    e45_size = 0x800000;
    build_early(1, 1, 0x10000000000ULL, 0xC00000000ULL, 16);
    CHECK_EQ(dl_early_regions(adt, 0, &e), DL_E_RANGE);
    /* an island whose rounded debug base falls under its start */
    e45_base = 0x10004100000ULL;
    e45_size = 0x1000000;
    build_early(1, 1, 0x10000000000ULL, 0xC00000000ULL, 16);
    CHECK_EQ(dl_early_regions(adt, 0, &e), DL_E_RANGE);
    /* base + size wraps */
    e45_base = ~0ULL - 0xfff;
    e45_size = 0x2000;
    build_early(1, 1, 0x10000000000ULL, 0xC00000000ULL, 16);
    CHECK_EQ(dl_early_regions(adt, 0, &e), DL_E_RANGE);
    e45_base = 0x10004000000ULL;
    e45_size = 0x20000000ULL;
    /* a DRAM top below the block */
    build_early(1, 0, 0x1000, 0x800000, 16);
    CHECK_EQ(dl_early_regions(adt, 0, &e), DL_E_RANGE);
}

TEST(carveout_hit_finds_what_the_fallback_must_not_overlap) {
    u32 id = 0;

    fx();
    /* the island holds the regions by design; the fallback asks the map, and a range inside any record is a hit */
    CHECK_EQ(dl_carveout_hit(adt, M5_DBG_REGION_BASE, 0x400000, &id), 1);
    CHECK(id != 0);
    /* region-id-24 (0x10003b40000..0x10bc8a00000) spans nearly all of DRAM, so on the M5 map even the default FD window is "inside a record": the
     * map is not a free list, which is why rule A reads one named record and the hit test is only the guard of the fallback */
    CHECK_EQ(dl_carveout_hit(adt, M5_FD_BASE_DEFAULT, 0x800000, &id), 1);
    CHECK_EQ(id, 24);
    /* a map with one small record and a range clear of it */
    build_early(1, 0, 0x10000000000ULL, 0xC00000000ULL, 16); /* region-id-9 = {0x10110000000, 0x1000} */
    CHECK_EQ(dl_carveout_hit(adt, 0x10c00000000ULL - 0x1000000, 0x1000000, &id), 0);
    CHECK_EQ(dl_carveout_hit(adt, 0x10110000000ULL - 0x1000, 0x1001, &id), 1);
    CHECK_EQ(id, 9);
    CHECK_EQ(dl_carveout_hit(adt, 0x10110000000ULL - 0x1000, 0x1000, &id), 0); /* ends where the record starts: no overlap */
    fx();
    /* the top of DRAM is carved up on the M5 too (the high records), so a fallback block there is refused by the caller on this hit */
    CHECK_EQ(dl_carveout_hit(adt, 0x10c00000000ULL - 0x1000000, 0x1000000, &id), 1);
    CHECK_EQ(dl_carveout_hit(NULL, 0, 1, &id), DL_E_ARG);
    CHECK_EQ(dl_carveout_hit(adt, 0x10, 0, &id), DL_E_RANGE);
    CHECK_EQ(dl_carveout_hit(adt, ~0ULL - 1, 8, &id), DL_E_RANGE);
}

/* ---- the overlap check over the early regions, the one the boot path runs ---- */
TEST(early_validate_accepts_the_m5_layout_and_names_a_collision) {
    struct dl_early e;
    u32 a = 99, b = 99;
    const u64 img = 0x10004000000ULL + 0x4000, img_sz = 0x2000000; /* the image is loaded at the bottom of the island (check_image_layout.sh) */

    fx();
    CHECK_EQ(dl_early_regions(adt, 0, &e), DL_OK);
    CHECK_EQ(dl_early_validate(&e, img, img_sz, M5_FD_BASE_DEFAULT, &a, &b), DL_OK);
    /* an image that reaches the debug region */
    CHECK_EQ(dl_early_validate(&e, M5_DBG_REGION_BASE - 0x1000, 0x2000, M5_FD_BASE_DEFAULT, &a, &b), DL_E_RANGE);
    CHECK_EQ(a, 1); /* the debug region ... */
    CHECK_EQ(b, 2); /* ... and the image */
    /* an FD window that starts inside the lifeline region */
    CHECK_EQ(dl_early_validate(&e, img, img_sz, M5_LIFELINE_LOG_BASE, &a, &b), DL_E_RANGE);
    /* an FD base outside DRAM, and a zero one */
    CHECK_EQ(dl_early_validate(&e, img, img_sz, e.dram_end, &a, &b), DL_E_RANGE);
    CHECK_EQ(dl_early_validate(&e, img, img_sz, 0, &a, &b), DL_E_RANGE);
    CHECK_EQ(dl_early_validate(&e, 0, 0, M5_FD_BASE_DEFAULT, &a, &b), DL_OK); /* no image range: the other three are still checked */
    CHECK_EQ(dl_early_validate(&e, 0, 0, M5_LIFELINE_LOG_BASE, &a, &b), DL_E_RANGE);
    CHECK_EQ(a, 0);
    CHECK_EQ(b, 3);
    CHECK_EQ(dl_early_validate(NULL, img, img_sz, M5_FD_BASE_DEFAULT, &a, &b), DL_E_ARG);
}

TEST(early_ranges_sizes_are_the_firmware_region_sizes) {
    CHECK_EQ(DL_LIFELINE_REGION_SIZE, LIFELINE_REGION_SIZE);
    CHECK_EQ(DL_DBG_SIZE, DBG_REGION_SIZE);
    /* the lifeline region starts one log below the log base (lifeline.h: the bounce buffer) */
    CHECK_EQ(DL_LIFELINE_REGION_SIZE, 2 * LIFELINE_LOG_SIZE);
}
