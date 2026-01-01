// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Task H, gap 12 and the launch gate's collectors on the real M5 Pro ADT (OPENBOOT_RUNTIME_ADT, default <repo>/out/adt.runtime.bin; the
 * real-ADT tests print SKIP without it; run them with OPENBOOT_RUNTIME_ADT=~/m1n1-work/dumps/adt-t6050.bin) and on ADTs built here.
 * Built with -DAGX_EXT and, for the guest tests, -DAGX_GUEST (the group CFLAGS, see the Makefile): the same sources (el2_agx_map.c, tz_map.c,
 * agx_reserve.c, agx_guest.c) with the flag off prove the planner / allow list are the old eight regions. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dbg_test.h"
#include "adt.h"
#include "tz_map.h"
#include "el2_agx_map.h"
#include "agx_reserve.h"
#include "agx_guest.h"
#include "xnuboot.h"

struct boot_args cur_boot_args;
extern u32 adt_shim_size;
void *adt;

#define DRAM_LO  0x10000000000ULL
#define DRAM_END 0x10c00000000ULL
#define TOP      0x10bc89f8000ULL
#define FB       0x10bd15f4000ULL

#define RO_BASE 0x10002670000ULL /* gfx1-data-shared-ro of adt-t6050.bin */
#define RO_SIZE 0x8000ULL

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

static bool real_is_t6050(void)
{
    const char *path = getenv("OPENBOOT_RUNTIME_ADT");

    return path && strstr(path, "t6050");
}

/* ---- ADT builders (as test_tzmap_agx.c) ---- */
struct blob {
    u8 b[4096];
    u32 n;
};

static void put_bytes(struct blob *k, const void *p, u32 n)
{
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

    snprintf(nm, sizeof nm, "%s-base", which);
    prop(k, nm, &base, 8);
    snprintf(nm, sizeof nm, "%s-size", which);
    prop(k, nm, &size, 8);
}

/* the macOS-run values: four above-top carve-outs (ids 60/61/62/63 here), two below-top regions, the gfx1 data and its shared-ro page */
static struct blob build_sgx(bool with_ro, u64 ro_base, u64 ro_size, bool ro_half)
{
    struct blob k = {0};

    head(&k, 1, 2, "device-tree");
    head(&k, 1, 1, "chosen");
    head(&k, 1 + 5, 0, "carveout-memory-map");
    region(&k, 2, 0x10bd9a60000ULL, 0x25800000); /* the ANS TZ region */
    region(&k, 60, 0x10bfff20000ULL, 0x4000);
    region(&k, 61, 0x10bfff28000ULL, 0x80000);
    region(&k, 62, 0x10bfffa8000ULL, 0x4000);
    region(&k, 63, 0x10bfff24000ULL, 0x4000);
    head(&k, 1, 1, "arm-io");
    head(&k, 1 + 2 * 6 + (with_ro ? (ro_half ? 1 : 2) : 0), 0, "sgx"); /* name, six pairs, the shared-ro pair (or its base only) */
    pair(&k, "gfx-handoff", 0x10bfff20000ULL, 0x4000);
    pair(&k, "gfx-shared-region", 0x10bfff28000ULL, 0x80000);
    pair(&k, "gpu-region", 0x10bfffa8000ULL, 0x4000);
    pair(&k, "gfx-shared-l2-region", 0x10bfff24000ULL, 0x4000);
    pair(&k, "gfx-data", 0x100024f4000ULL, 0xc0000);
    pair(&k, "gfx1-data", 0x100025bc000ULL, 0xb4000);
    if (with_ro) {
        if (ro_half) {
            prop(&k, "gfx1-data-shared-ro-base", &ro_base, 8);
        } else {
            pair(&k, "gfx1-data-shared-ro", ro_base, ro_size);
        }
    }
    return k;
}

/* ---- the one region table ---- */

TEST(the_region_table_is_one_list_with_the_ninth_entry_only_under_the_flag)
{
#ifdef AGX_GUEST
    CHECK_EQ(EL2_AGX_NREGIONS, 9);
    CHECK_EQ(EL2_AGX_MAP_MAX, 9);
    CHECK_STR(el2_agx_region_prop(8, false), "gfx1-data-shared-ro-base");
    CHECK_STR(el2_agx_region_prop(8, true), "gfx1-data-shared-ro-size");
    CHECK(el2_agx_region_prop(9, false) == NULL);
#else
    CHECK_EQ(EL2_AGX_NREGIONS, 8);
    CHECK_EQ(EL2_AGX_MAP_MAX, 8);
    CHECK(el2_agx_region_prop(8, false) == NULL);
#endif
    CHECK_STR(el2_agx_region_prop(0, false), "gfx-handoff-base");
    CHECK_STR(el2_agx_region_prop(7, true), "gfx1-data-size");
    CHECK(el2_agx_region_prop(0, true) && !strcmp(el2_agx_region_prop(0, true), "gfx-handoff-size"));
    CHECK_EQ(AGX_RSV_DRAM_REGIONS, 8); /* the _DSM / record pairs are the first eight, always */
}

/* ---- the real ADT ---- */

TEST(real_adt_regions_and_the_planner_over_them)
{
    u8 *a = real_adt();
    struct agx_range r[AGX_RSV_MAX_REGIONS];
    struct agx_rsv_plan p;
    u32 n = 99;
    bool ro = false;

    if (!a) {
        CHECK(1);
        return;
    }
    CHECK_EQ(el2_agx_regions_adt(a, r, &n), EL2_AGX_MAP_OK);
    CHECK(n >= 5 && n <= EL2_AGX_NREGIONS);
    for (u32 i = 0; i < n; i++) {
        CHECK(r[i].size && r[i].name);
        if (!strcmp(r[i].name, "gfx1-data-shared-ro-base")) {
            ro = true;
            CHECK_EQ(r[i].size & 0x3fff, 0);
            CHECK_EQ(r[i].base & 0x3fff, 0);
            if (real_is_t6050()) {
                CHECK_EQ(r[i].base, RO_BASE);
                CHECK_EQ(r[i].size, RO_SIZE);
            }
        }
    }
#ifdef AGX_GUEST
    CHECK(ro);
#else
    CHECK(!ro); /* flag off: the ninth property is not looked at */
#endif
    /* the plan over exactly these regions, no busy range: all reserved, nothing overlaps (the planner is told the count) */
    CHECK_EQ(agx_plan_reserve_n(r, n, NULL, 0, &p), AGX_RSV_OK);
    CHECK_EQ(p.n, n);
    /* an absent region (size 0) in the array is skipped, as before */
    {
        struct agx_range q[AGX_RSV_MAX_REGIONS];

        memset(q, 0, sizeof q);
        memcpy(q, r, n * sizeof r[0]);
        CHECK_EQ(agx_plan_reserve_n(q, AGX_RSV_MAX_REGIONS, NULL, 0, &p), AGX_RSV_OK);
        CHECK_EQ(p.n, n);
        CHECK_EQ(agx_plan_reserve_n(q, AGX_RSV_MAX_REGIONS + 1, NULL, 0, &p), AGX_RSV_RANGE);
        CHECK_EQ(p.n, 0);
    }
    free(a);
}

static bool find_region(const struct agx_range *r, u32 n, const char *name, struct agx_range *out)
{
    for (u32 i = 0; i < n; i++)
        if (!strcmp(r[i].name, name)) {
            *out = r[i];
            return true;
        }
    return false;
}

TEST(real_adt_allow_list_registers_the_shared_ro_pair_only_under_the_flag)
{
    u8 *a = real_adt();
    struct tz_region tz[TZ_MAX];
    static struct tz_deny d[TZ_DENY_MAX];
    struct agx_range blockers[TZ_MAX * 2];
    struct el2_agx_map m;
    u32 n, nd, skipped, nb, nreg;

    if (!a) {
        CHECK(1);
        return;
    }
    n = tz_collect(a, DRAM_LO, DRAM_END, tz, TZ_MAX);
    nd = tz_deny_collect(a, DRAM_LO, DRAM_END, TOP, FB, tz, n, d, TZ_DENY_MAX, &skipped);
    nb = el2_agx_blockers(tz, n, TOP, blockers, TZ_MAX * 2);
    CHECK_EQ(el2_agx_map_fill_adt(&m, a, blockers, nb, d, nd, &nreg), EL2_AGX_MAP_OK);
    CHECK_EQ(nreg, m.n);
    if (real_is_t6050()) {
#ifdef AGX_GUEST
        CHECK(el2_agx_map_covers(&m, RO_BASE, RO_SIZE));
#else
        CHECK(!el2_agx_map_covers(&m, RO_BASE, RO_SIZE));
#endif
        /* the page lies below the top of normal RAM: readable by construction, no deny entry holds it, so registering it keeps nothing new */
        CHECK(RO_BASE + RO_SIZE < TOP);
        for (u32 i = 0; i < nd; i++)
            CHECK(!(d[i].base < RO_BASE + RO_SIZE && RO_BASE < d[i].base + d[i].size));
    }
    free(a);
}

/* the gate's inputs from the real ADT, the way el2_agx_guest.c collects them: the regions, the TZ regions and bands as the hidden ranges, the
 * deny-set carve-out entries, the GPU window */
static void real_inputs(u8 *a, struct agx_gate_in *in, struct agx_range *regions, struct agx_range *hidden, struct agx_range *carve)
{
    struct tz_region tz[TZ_MAX];
    static struct tz_deny d[TZ_DENY_MAX];
    u32 n, nd, skipped, nreg = 0;

    memset(in, 0, sizeof *in);
    CHECK_EQ(el2_agx_regions_adt(a, regions, &nreg), EL2_AGX_MAP_OK);
    n = tz_collect(a, DRAM_LO, DRAM_END, tz, TZ_MAX);
    nd = tz_deny_collect(a, DRAM_LO, DRAM_END, TOP, FB, tz, n, d, TZ_DENY_MAX, &skipped);
    in->node_flags = AGX_GATE_NODE_ALL;
    in->window = (struct agx_range){0x2300000000ULL, 0x3fdc000ULL, "gpu window"};
    in->region = regions;
    in->nregion = nreg;
    in->nhidden = el2_agx_blockers(tz, n, TOP, hidden, TZ_MAX * 2);
    in->hidden = hidden;
    in->ncarve = el2_agx_carve_list(d, nd, carve, TZ_DENY_MAX);
    in->carve = carve;
    in->power = AGX_GATE_PWR_OK;
}

TEST(real_adt_gate_allows_and_refuses_on_real_ranges)
{
    u8 *a = real_adt();
    struct agx_gate_in in;
    struct agx_gate_out o;
    struct agx_range regions[AGX_RSV_MAX_REGIONS], hidden[TZ_MAX * 2 + 2], carve[TZ_DENY_MAX];
    struct agx_range extra[TZ_MAX * 2 + 2];
    char text[8192];

    if (!a) {
        CHECK(1);
        return;
    }
    real_inputs(a, &in, regions, hidden, carve);
    CHECK(in.nregion >= 5 && in.nhidden >= 2 && in.ncarve >= 4);
    /* the real launch: allowed (the four above-top carve-outs are claimed whole, nothing overlaps a TZ region or band) */
    CHECK_EQ(agx_guest_gate(&in, &o), AGX_GATE_ALLOW);
    agx_guest_gate_format(&in, &o, text, sizeof text);
    CHECK(strstr(text, "agx guest gate: ALLOW regions="));
    CHECK(strstr(text, "agx guest gate: in region gfx-handoff-base 0x10bfff20000+0x4000\n"));
    CHECK(strstr(text, "agx guest gate: in hidden tz "));
    /* rule 3 on a real region: a hidden range (the ANS pages, say) laid over the middle of gfx-data */
    memcpy(extra, hidden, in.nhidden * sizeof hidden[0]);
    extra[in.nhidden] = (struct agx_range){0x100024f4000ULL + 0x10000, 0x1000, "ans-sart"};
    in.hidden = extra;
    in.nhidden++;
    CHECK_EQ(agx_guest_gate(&in, &o), AGX_GATE_R3_OVERLAP);
    CHECK_STR(o.a.name, "gfx-data-base");
    CHECK_STR(o.b.name, "ans-sart");
    in.nhidden--;
    in.hidden = hidden;
#ifdef AGX_GUEST
    /* ... and over the new region */
    extra[in.nhidden] = (struct agx_range){RO_BASE + 0x4000, 0x1000, "usb dart"};
    in.hidden = extra;
    in.nhidden++;
    if (real_is_t6050()) {
        CHECK_EQ(agx_guest_gate(&in, &o), AGX_GATE_R3_OVERLAP);
        CHECK_STR(o.a.name, "gfx1-data-shared-ro-base");
        CHECK_STR(o.b.name, "usb dart");
    }
    in.nhidden--;
    in.hidden = hidden;
#endif
    /* rule 3 on the window: the TZ band moved onto the GPU window */
    extra[in.nhidden] = (struct agx_range){0x2300e80000ULL, 0x1000, "pmgr band"};
    in.hidden = extra;
    in.nhidden++;
    CHECK_EQ(agx_guest_gate(&in, &o), AGX_GATE_R3_OVERLAP);
    CHECK_STR(o.a.name, "gpu window");
    in.nhidden--;
    in.hidden = hidden;
    /* rule 4: a carve-out entry that sticks out of gfx-handoff (the ADT's own entry is the pair, 0x4000 at 0x10bfff20000) */
    {
        struct agx_range c[TZ_DENY_MAX];

        memcpy(c, carve, in.ncarve * sizeof carve[0]);
        c[in.ncarve] = (struct agx_range){0x10bfff20000ULL - 0x4000, 0x8000, "carve-out"};
        in.carve = c;
        in.ncarve++;
        if (real_is_t6050()) {
            CHECK_EQ(agx_guest_gate(&in, &o), AGX_GATE_R4_PARTIAL);
            CHECK_STR(o.a.name, "gfx-handoff-base");
        }
        in.ncarve--;
        in.carve = carve;
    }
    /* the disk rule and the power rule on the real inputs */
    in.disk_write = true;
    CHECK_EQ(agx_guest_gate(&in, &o), AGX_GATE_R6_DISK);
    in.disk_ok = true;
    CHECK_EQ(agx_guest_gate(&in, &o), AGX_GATE_ALLOW);
    in.power = AGX_GATE_PWR_FAILED;
    CHECK_EQ(agx_guest_gate(&in, &o), AGX_GATE_R5_POWER);
    free(a);
}

TEST(real_adt_carve_list_holds_the_four_dsm_entries_and_marks_the_kept_ones)
{
    u8 *a = real_adt();
    struct agx_range carve[TZ_DENY_MAX];
    struct tz_region tz[TZ_MAX];
    static struct tz_deny d[TZ_DENY_MAX];
    u32 n, nd, skipped, nc;

    if (!a) {
        CHECK(1);
        return;
    }
    n = tz_collect(a, DRAM_LO, DRAM_END, tz, TZ_MAX);
    nd = tz_deny_collect(a, DRAM_LO, DRAM_END, TOP, FB, tz, n, d, TZ_DENY_MAX, &skipped);
    nc = el2_agx_carve_list(d, nd, carve, TZ_DENY_MAX);
    CHECK(nc >= 4 && nc <= nd);
    /* an entry the display keeps (the framebuffer, a display DART table) is not in the list; a kept gpu entry and a denied one are */
    u32 expect = 0;
    for (u32 i = 0; i < nd; i++)
        if (!d[i].allowed || !strcmp(d[i].why, "gpu allow"))
            expect++;
    CHECK_EQ(nc, expect);
    CHECK_EQ(el2_agx_carve_list(d, nd, carve, 2), 2); /* bounded by max */
    CHECK_EQ(el2_agx_carve_list(NULL, nd, carve, 2), 0);
    free(a);
}

/* ---- synthetic ADTs ---- */

TEST(synthetic_nine_regions_register_and_plan_under_the_flag)
{
    struct blob k = build_sgx(true, RO_BASE, RO_SIZE, false);
    struct tz_region tz[TZ_MAX];
    struct tz_deny d[TZ_DENY_MAX];
    struct agx_range blockers[TZ_MAX * 2], r[AGX_RSV_MAX_REGIONS];
    struct agx_rsv_plan p;
    struct el2_agx_map m;
    u32 n, nd, skipped, nb, nreg, nr = 0;

    adt_shim_size = k.n;
    n = tz_collect(k.b, DRAM_LO, DRAM_END, tz, TZ_MAX);
    nd = tz_deny_collect(k.b, DRAM_LO, DRAM_END, TOP, 0, tz, n, d, TZ_DENY_MAX, &skipped);
    nb = el2_agx_blockers(tz, n, TOP, blockers, TZ_MAX * 2);
    CHECK_EQ(el2_agx_map_fill_adt(&m, k.b, blockers, nb, d, nd, &nreg), EL2_AGX_MAP_OK);
    CHECK_EQ(el2_agx_regions_adt(k.b, r, &nr), EL2_AGX_MAP_OK);
    CHECK_EQ(nr, nreg);
    CHECK_EQ(agx_plan_reserve_n(r, nr, NULL, 0, &p), AGX_RSV_OK);
    CHECK_EQ(p.n, nr);
#ifdef AGX_GUEST
    CHECK_EQ(nreg, 7);
    CHECK(el2_agx_map_covers(&m, RO_BASE, RO_SIZE));
    struct agx_range ro;
    CHECK(find_region(r, nr, "gfx1-data-shared-ro-base", &ro) && ro.base == RO_BASE && ro.size == RO_SIZE);
    /* touching gfx1-data (0x100025bc000 + 0xb4000 = 0x10002670000): no overlap; one page into it: the planner names the ninth region */
    r[nr - 1].base = RO_BASE - 0x4000;
    CHECK_EQ(agx_plan_reserve_n(r, nr, NULL, 0, &p), AGX_RSV_OVERLAP);
    CHECK_STR(p.bad_region, "gfx1-data-shared-ro-base");
    CHECK_STR(p.bad_owner, "gfx1-data-base");
    /* against a busy range (EL2's heap, say) */
    r[nr - 1].base = RO_BASE;
    struct agx_range busy = {RO_BASE + 0x4000, 0x1000, "el2 heap"};
    CHECK_EQ(agx_plan_reserve_n(r, nr, &busy, 1, &p), AGX_RSV_OVERLAP);
    CHECK_STR(p.bad_region, "gfx1-data-shared-ro-base");
    CHECK_STR(p.bad_owner, "el2 heap");
    /* a misaligned page */
    r[nr - 1].base = RO_BASE + 0x1000;
    CHECK_EQ(agx_plan_reserve_n(r, nr, NULL, 0, &p), AGX_RSV_ALIGN);
#else
    CHECK_EQ(nreg, 6); /* handoff, shared, gpu-region, shared-l2, gfx-data, gfx1-data: the ninth property is ignored */
    CHECK(!el2_agx_map_covers(&m, RO_BASE, RO_SIZE));
#endif
    (void)find_region;
}

TEST(synthetic_shared_ro_collisions_and_shape_errors)
{
    struct tz_region tz[TZ_MAX];
    struct tz_deny d[TZ_DENY_MAX];
    struct agx_range blockers[TZ_MAX * 2];
    struct el2_agx_map m;
    u32 n, nd, skipped, nb, nreg;
    struct blob k;

    /* inside the TZ region of id 2: blocked */
    k = build_sgx(true, 0x10bd9a60000ULL + 0x100000, 0x8000, false);
    adt_shim_size = k.n;
    n = tz_collect(k.b, DRAM_LO, DRAM_END, tz, TZ_MAX);
    nd = tz_deny_collect(k.b, DRAM_LO, DRAM_END, TOP, 0, tz, n, d, TZ_DENY_MAX, &skipped);
    nb = el2_agx_blockers(tz, n, TOP, blockers, TZ_MAX * 2);
#ifdef AGX_GUEST
    CHECK_EQ(el2_agx_map_fill_adt(&m, k.b, blockers, nb, d, nd, &nreg), EL2_AGX_MAP_BLOCK);
    CHECK_EQ(m.n, 6); /* the six before it stay registered in this map, the caller refuses the launch */
#else
    CHECK_EQ(el2_agx_map_fill_adt(&m, k.b, blockers, nb, d, nd, &nreg), EL2_AGX_MAP_OK);
#endif
    /* half a pair: an ADT shape error under the flag, ignored without it */
    k = build_sgx(true, RO_BASE, RO_SIZE, true);
    adt_shim_size = k.n;
    n = tz_collect(k.b, DRAM_LO, DRAM_END, tz, TZ_MAX);
    nd = tz_deny_collect(k.b, DRAM_LO, DRAM_END, TOP, 0, tz, n, d, TZ_DENY_MAX, &skipped);
    nb = el2_agx_blockers(tz, n, TOP, blockers, TZ_MAX * 2);
#ifdef AGX_GUEST
    CHECK_EQ(el2_agx_map_fill_adt(&m, k.b, blockers, nb, d, nd, &nreg), EL2_AGX_MAP_INVAL);
    {
        struct agx_range r[AGX_RSV_MAX_REGIONS];
        u32 nr;

        CHECK_EQ(el2_agx_regions_adt(k.b, r, &nr), EL2_AGX_MAP_INVAL);
    }
#else
    CHECK_EQ(el2_agx_map_fill_adt(&m, k.b, blockers, nb, d, nd, &nreg), EL2_AGX_MAP_OK);
#endif
    /* no sgx node: nothing, not an error; NULL arguments */
    {
        struct blob e = {0};
        struct agx_range r[AGX_RSV_MAX_REGIONS];
        u32 nr = 5;

        head(&e, 1, 1, "device-tree");
        head(&e, 1, 0, "arm-io");
        adt_shim_size = e.n;
        CHECK_EQ(el2_agx_regions_adt(e.b, r, &nr), EL2_AGX_MAP_OK);
        CHECK_EQ(nr, 0);
        CHECK_EQ(el2_agx_regions_adt(NULL, r, &nr), EL2_AGX_MAP_INVAL);
        CHECK_EQ(el2_agx_regions_adt(e.b, NULL, &nr), EL2_AGX_MAP_INVAL);
        CHECK_EQ(el2_agx_regions_adt(e.b, r, NULL), EL2_AGX_MAP_INVAL);
    }
}

TEST(map_capacity_matches_the_region_count)
{
    struct el2_agx_map m = {0};
    u32 i;

    for (i = 0; i < EL2_AGX_MAP_MAX; i++)
        CHECK_EQ(el2_agx_map_add(&m, 0x10050000000ULL + i * 0x10000ULL, 0x4000, NULL, 0, NULL, 0), EL2_AGX_MAP_OK);
    CHECK_EQ(el2_agx_map_add(&m, 0x10050100000ULL, 0x4000, NULL, 0, NULL, 0), EL2_AGX_MAP_FULL);
    CHECK_EQ(m.n, EL2_AGX_NREGIONS);
}
