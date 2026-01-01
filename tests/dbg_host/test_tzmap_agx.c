// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* S1-H1B regression: the AGX_EXT gpu keep is effective at the real deny/map builder path. Built with -DAGX_EXT
 * (the group CFLAGS), the opposite of the default test_tzmap binary: tz_deny_collect (tz_map.c) must keep the
 * /arm-io/sgx _DSM carve-outs (region-id 8/217/52/56) readable at EL2, and the removal loop plus the real page
 * tables of mmu_pt.c must prove it by translation. On the old code this binary FAILS: the keep lived in mcc.c,
 * where AGX_EXT was never visible (no dbg_config.h include), so it was compiled out and the four carve-outs
 * were denied — exactly what run gpu-s1-h1b-mem showed (hwprobe agxmem: every walk "not EL2-readable at EL2").
 * Default-image parity (no AGX_EXT: 23 kept, the four denied) is test_tzmap's real_adt_deny_set test on the
 * same sources. The real runtime ADT is read through the firmware's own adt.c shim; the pure mmu_pt tables are
 * walked with the architecture's granule formats, as in test_mmu_xn. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dbg_test.h"
#include "adt.h"
#include "tz_map.h"
#include "el2_agx_map.h"
#include "mmu_pt.h"
#include "xnuboot.h" /* struct boot_args */

struct boot_args cur_boot_args;
extern u32 adt_shim_size;
void *adt;

/* mmu_pt.c on the host takes these from mmu_pt_host.h */
bool mmu_host_16k = true;
u64 mmu_host_image_base;
uint64_t ram_base;

/* The M5 Pro layout of run gpu-s1-h1b-mem's console */
#define DRAM_LO   0x10000000000ULL
#define DRAM_END  0x10c00000000ULL
#define DRAM_SIZE 0xc00000000ULL          /* mem_size_actual: the full span incl. the carve-outs above the top */
#define RAM_SIZE  0xbc89f8000ULL          /* top of normal RAM 0x10bc89f8000 - ram_base */
#define TOP       0x10bc89f8000ULL
#define FB        0x10bd15f4000ULL
#define TEXT_LO   0x10005f50000ULL        /* the H1B image */
#define TEXT_HI   0x10006248000ULL

static u8 *real_adt(void)
{
    const char *path = getenv("OPENBOOT_RUNTIME_ADT");
    FILE *f;
    u8 *b;
    long n;

    if (!path)
        path = "<repo>/out/adt.runtime.bin";
    f = fopen(path, "rb");
    if (!f) {
        printf("SKIP real ADT: %s not readable\n", path);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc(n);
    if (fread(b, 1, n, f) != (size_t)n) {
        fclose(f);
        free(b);
        return NULL;
    }
    fclose(f);
    cur_boot_args.devtree_size = (u32)n;
    adt_shim_size = (u32)n;
    adt = b;
    return b;
}

/* The four _DSM carve-outs the keep must hold, PROVEN on the runtime ADT (HWQ-A9, el2_agx_map.h) */
static const struct {
    u32 id;
    u64 base, size;
} gfx[] = {
    { 8,   0x10bfffa8000ULL, 0x4000  }, /* gpu-region */
    { 217, 0x10bfff24000ULL, 0x4000  }, /* gfx-shared-l2-region */
    { 52,  0x10bfff28000ULL, 0x80000 }, /* gfx-shared-region */
    { 56,  0x10bfff20000ULL, 0x4000  }, /* gfx-handoff */
};

static u32 find_id(const struct tz_deny *d, u32 nd, u32 id)
{
    for (u32 i = 0; i < nd; i++)
        if (d[i].id == id)
            return i;
    return nd;
}

TEST(real_adt_agx_keep_marks_the_four_dsm_carveouts_and_nothing_else)
{
    u8 *a = real_adt();
    struct tz_region tz[TZ_MAX];
    static struct tz_deny d[TZ_DENY_MAX];
    u32 n, nd, skipped, allowed = 0, gpu_kept = 0;

    if (!a) {
        CHECK(1);
        return;
    }
    n = tz_collect(a, DRAM_LO, DRAM_END, tz, TZ_MAX);
    nd = tz_deny_collect(a, DRAM_LO, DRAM_END, TOP, FB, tz, n, d, TZ_DENY_MAX, &skipped);
    CHECK_EQ(skipped, 0);
    CHECK_EQ(nd, 88); /* entry count is AGX_EXT-invariant: the keep changes marks, not membership */
    for (u32 g = 0; g < sizeof gfx / sizeof gfx[0]; g++) {
        u32 i = find_id(d, nd, gfx[g].id);

        CHECK(i < nd); /* the old code fails here: they are denied */
        if (i >= nd)
            continue;
        CHECK(d[i].allowed);
        CHECK_EQ(d[i].base, gfx[g].base);
        CHECK_EQ(d[i].size, gfx[g].size);
        CHECK_STR(d[i].why, "gpu allow");
    }
    for (u32 i = 0; i < nd; i++) {
        if (d[i].allowed) {
            allowed++;
            if (!strcmp(d[i].why, "gpu allow"))
                gpu_kept++;
            else
                CHECK(!strcmp(d[i].why, "framebuffer") || !strcmp(d[i].why, "display DART tables"));
        }
    }
    CHECK_EQ(gpu_kept, 4);  /* exactly the four carve-outs: the expected gpu-keep diagnostics */
    CHECK_EQ(allowed, 27);  /* 23 framebuffer/display-DART of the default image + the 4 gpu */
    printf("agx keep: 4 gpu carve-outs kept, %u allowed total (default image: 23)\n", allowed);
    free(a);
}

/* The architecture's walk of mmu_pt's tables, written from the granule formats (as test_mmu_xn). */
#define AP_RO     (1ULL << 7)
#define AP_EL0    (1ULL << 6)
#define VALID     1ULL
#define TYPE_PAGE 2ULL

static int walk_level(u64 va)
{
    u64 *t = mmu_pt_root();
    static const int shift[4] = {47, 36, 25, 14}, bits[4] = {1, 11, 11, 11};

    for (int l = 0; l < 4; l++) {
        u64 ddesc = t[(va >> shift[l]) & ((1ULL << bits[l]) - 1)];

        if (!(ddesc & VALID))
            return 0;
        if (l == 3 || !(ddesc & TYPE_PAGE))
            return l + 1;
        t = (u64 *)(uintptr_t)(ddesc & 0x0000fffffffff000ULL);
    }
    return 0;
}

/* Applies the real deny loop's removal set (every !allowed entry, mmu_rm_carveout's exact input) to the real
 * page-table builder and answers, by translation, whether the four carve-outs are effectively readable at EL2. */
static void deny_and_remove(const struct tz_deny *d, u32 nd)
{
    for (u32 i = 0; i < nd; i++)
        if (!d[i].allowed)
            CHECK(mmu_pt_rm_carveout(d[i].base, d[i].size) == 0);
}

static void build_tables(void)
{
    mmu_host_image_base = TEXT_LO;
    ram_base = DRAM_LO;
    mmu_pt_init();
    CHECK(mmu_pt_build_ram(DRAM_LO, DRAM_SIZE, RAM_SIZE, TEXT_LO, TEXT_HI, true, 0, 0, NULL) >= 0);
}

TEST(real_adt_agx_keep_is_effective_translation_of_the_four_regions)
{
    u8 *a = real_adt();
    struct tz_region tz[TZ_MAX];
    static struct tz_deny d[TZ_DENY_MAX];
    u32 n, nd, skipped, ctrl = 0;

    if (!a) {
        CHECK(1);
        return;
    }
    n = tz_collect(a, DRAM_LO, DRAM_END, tz, TZ_MAX);
    nd = tz_deny_collect(a, DRAM_LO, DRAM_END, TOP, FB, tz, n, d, TZ_DENY_MAX, &skipped);
    build_tables();
    deny_and_remove(d, nd);
    for (u32 g = 0; g < sizeof gfx / sizeof gfx[0]; g++)
        for (u64 p = gfx[g].base; p < gfx[g].base + gfx[g].size; p += 0x4000)
            CHECK(walk_level(p) != 0); /* the old code fails here: the removal took the pages out */
    /* a denied entry really is gone: the removal still bites what the keep did not claim */
    for (u32 i = 0; i < nd && !ctrl; i++)
        if (!d[i].allowed)
            ctrl = i;
    CHECK(ctrl < nd);
    if (ctrl < nd)
        CHECK(walk_level(d[ctrl].base) == 0);
    free(a);
}

/* ---- ADTs built here: the keep claims whole entries only and refuses collisions ---- */
struct blob {
    u8 *b;
    u32 n, cap;
};

static void put_bytes(struct blob *k, const void *p, u32 n)
{
    if (k->n + n > k->cap) {
        k->cap = (k->n + n) * 2;
        k->b = realloc(k->b, k->cap);
    }
    memcpy(k->b + k->n, p, n);
    k->n += n;
}

static void put_u32(struct blob *k, u32 v)
{
    put_bytes(k, &v, 4);
}

static void prop(struct blob *k, const char *name, const void *val, u32 len)
{
    char nm[32] = {0};
    static const u8 pad[4] = {0};

    strncpy(nm, name, 31);
    put_bytes(k, nm, 32);
    put_u32(k, len);
    put_bytes(k, val, len);
    put_bytes(k, pad, ((len + 3) & ~3u) - len);
}

static void head(struct blob *k, u32 nprops, u32 nchildren, const char *name)
{
    put_u32(k, nprops);
    put_u32(k, nchildren);
    prop(k, "name", name, (u32)strlen(name) + 1);
}

static void region(struct blob *k, u32 id, u64 base, u64 size)
{
    char nm[32];
    u64 v[2] = {base, size};

    snprintf(nm, sizeof nm, "region-id-%u", id);
    prop(k, nm, v, 16);
}

static void pair(struct blob *k, const char *which, u64 base, u64 size)
{
    char nm[40];
    u64 v[2] = {base, size};

    snprintf(nm, sizeof nm, "%s-base", which);
    prop(k, nm, &v[0], 8);
    snprintf(nm, sizeof nm, "%s-size", which);
    prop(k, nm, &v[1], 8);
}

/* carve-outs: id 2 the ANS TZ region; ids 60/62 the two sgx _DSM pages; id 61 an unrelated neighbour.
 * sgx props: gfx-handoff (== id 60) and gpu-region (== id 62); the below-top gfx-data region (id 63 in
 * normal RAM) is not a deny candidate at all. */
static struct blob build_ok(void)
{
    struct blob k = {0};

    head(&k, 1, 2, "device-tree");
    head(&k, 1, 1, "chosen");
    head(&k, 1 + 5, 0, "carveout-memory-map");
    region(&k, 2, 0x10bd9a60000ULL, 0x25800000);
    region(&k, 60, 0x10bfff20000ULL, 0x4000);
    region(&k, 61, 0x10bd0000000ULL, 0x10000);
    region(&k, 62, 0x10bfffa8000ULL, 0x4000);
    region(&k, 63, 0x100024f4000ULL, 0xc0000); /* below the top: normal RAM */
    head(&k, 1, 1, "arm-io");
    head(&k, 7, 0, "sgx"); /* name + 3 pairs */
    pair(&k, "gfx-handoff", 0x10bfff20000ULL, 0x4000);
    pair(&k, "gpu-region", 0x10bfffa8000ULL, 0x4000);
    pair(&k, "gfx-data", 0x100024f4000ULL, 0xc0000);
    return k;
}

TEST(agx_keep_claims_whole_entries_and_leaves_the_unrelated_neighbour_denied)
{
    struct blob k = build_ok();
    struct tz_region tz[TZ_MAX];
    struct tz_deny d[TZ_DENY_MAX];
    u32 n, nd, skipped;

    adt_shim_size = k.n;
    n = tz_collect(k.b, DRAM_LO, DRAM_END, tz, TZ_MAX);
    CHECK_EQ(n, 3); /* id 2 plus ids 4 and 15 reported missing */
    nd = tz_deny_collect(k.b, DRAM_LO, DRAM_END, TOP, 0, tz, n, d, TZ_DENY_MAX, &skipped);
    CHECK_EQ(nd, 3); /* 60, 61, 62: 2 is the TZ region, 63 is below the top */
    CHECK(d[0].allowed && d[0].id == 60 && !strcmp(d[0].why, "gpu allow"));
    CHECK(!d[1].allowed && d[1].id == 61); /* the unrelated carve-out stays denied */
    CHECK(d[2].allowed && d[2].id == 62 && !strcmp(d[2].why, "gpu allow"));
    /* and the removal set reflects it: the neighbour's pages leave the map, the claimed ones stay */
    build_tables();
    deny_and_remove(d, nd);
    CHECK(walk_level(0x10bfff20000ULL) != 0);
    CHECK(walk_level(0x10bfffa8000ULL) != 0);
    CHECK(walk_level(0x10bd0000000ULL) == 0);
    free(k.b);
}

/* A deny entry the gfx region covers only partially refuses the whole fill: nothing is kept at all (the
 * launch re-validation refuses with the same named policy), and the entry stays denied. */
TEST(agx_keep_refuses_a_partial_claim_and_keeps_nothing)
{
    struct blob k = {0};
    struct tz_region tz[TZ_MAX];
    struct tz_deny d[TZ_DENY_MAX];
    u32 n, nd, skipped;

    head(&k, 1, 2, "device-tree");
    head(&k, 1, 1, "chosen");
    head(&k, 1 + 3, 0, "carveout-memory-map");
    region(&k, 2, 0x10bd9a60000ULL, 0x25800000);
    region(&k, 60, 0x10bfff20000ULL, 0x8000); /* twice the gfx-handoff property: a partial claim */
    region(&k, 61, 0x10bd0000000ULL, 0x10000);
    head(&k, 1, 1, "arm-io");
    head(&k, 3, 0, "sgx");
    pair(&k, "gfx-handoff", 0x10bfff20000ULL, 0x4000);
    adt_shim_size = k.n;
    n = tz_collect(k.b, DRAM_LO, DRAM_END, tz, TZ_MAX);
    nd = tz_deny_collect(k.b, DRAM_LO, DRAM_END, TOP, 0, tz, n, d, TZ_DENY_MAX, &skipped);
    CHECK_EQ(nd, 2);
    CHECK(!d[0].allowed); /* id 60 stays denied: the claim was refused, no partial keep */
    CHECK(!d[1].allowed); /* id 61 as before */
    free(k.b);
}

/* A gfx region on a TZ region (or its guard band) refuses the fill the same way: nothing kept. */
TEST(agx_keep_refuses_a_tz_collision_and_keeps_nothing)
{
    struct blob k = {0};
    struct tz_region tz[TZ_MAX];
    struct tz_deny d[TZ_DENY_MAX];
    u32 n, nd, skipped;

    head(&k, 1, 2, "device-tree");
    head(&k, 1, 1, "chosen");
    head(&k, 1 + 2, 0, "carveout-memory-map");
    region(&k, 2, 0x10bd9a60000ULL, 0x25800000);
    region(&k, 60, 0x10bfff20000ULL, 0x4000);
    head(&k, 1, 1, "arm-io");
    head(&k, 3, 0, "sgx");
    pair(&k, "gfx-handoff", 0x10bd9a60000ULL, 0x4000); /* inside region-id-2 */
    adt_shim_size = k.n;
    n = tz_collect(k.b, DRAM_LO, DRAM_END, tz, TZ_MAX);
    nd = tz_deny_collect(k.b, DRAM_LO, DRAM_END, TOP, 0, tz, n, d, TZ_DENY_MAX, &skipped);
    CHECK_EQ(nd, 1);
    CHECK(!d[0].allowed); /* the collision refused the fill; id 60 stays denied */
    free(k.b);
}

/* Two sgx regions overlapping each other are EL2_AGX_MAP_BUSY inside the fill: again nothing kept. */
TEST(agx_keep_refuses_overlapping_gpu_regions_and_keeps_nothing)
{
    struct blob k = {0};
    struct tz_region tz[TZ_MAX];
    struct tz_deny d[TZ_DENY_MAX];
    u32 n, nd, skipped;

    head(&k, 1, 2, "device-tree");
    head(&k, 1, 1, "chosen");
    head(&k, 1 + 2, 0, "carveout-memory-map");
    region(&k, 2, 0x10bd9a60000ULL, 0x25800000);
    region(&k, 60, 0x10bfff20000ULL, 0x4000);
    head(&k, 1, 1, "arm-io");
    head(&k, 5, 0, "sgx");
    pair(&k, "gfx-handoff", 0x10bfff20000ULL, 0x4000);
    pair(&k, "gpu-region", 0x10bfff21000ULL, 0x4000); /* 4 KiB into the handoff pair: a partial overlap (an
        identical pair would be idempotent by design, el2_agx_map.h) */
    adt_shim_size = k.n;
    n = tz_collect(k.b, DRAM_LO, DRAM_END, tz, TZ_MAX);
    nd = tz_deny_collect(k.b, DRAM_LO, DRAM_END, TOP, 0, tz, n, d, TZ_DENY_MAX, &skipped);
    CHECK_EQ(nd, 1);
    CHECK(!d[0].allowed);
    free(k.b);
}
