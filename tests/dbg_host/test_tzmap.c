// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* tz_map.c: which DRAM ranges leave EL2's maps and the guest's stage 2 (the TrustZone regions, their guard bands, the carve-outs EL2 does not use),
 * on the real runtime ADT of the M5 Pro (OPENBOOT_RUNTIME_ADT, default <repo>/out/adt.runtime.bin; those tests print SKIP
 * without it) and on ADTs built here. The real ADT is read through the firmware's own adt.c. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dbg_test.h"
#include "adt.h"
#include "tz_map.h"
#include "el2_agx_map.h"
#include "xnuboot.h"

struct boot_args cur_boot_args;
extern u32 adt_shim_size;
void *adt;

#define DRAM_LO  0x10000000000ULL
#define DRAM_END 0x10c00000000ULL
#define TOP      0x10bc89f8000ULL
#define FB       0x10bd15f4000ULL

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

static bool in(u64 a, u64 base, u64 size)
{
    return a >= base && a - base < size;
}

TEST(real_adt_tz_regions_are_ids_2_4_and_15_and_the_dart_tz_page_is_id_15) {
    u8 *a = real_adt();
    struct tz_region tz[TZ_MAX];
    u32 n;

    if (!a) {
        CHECK(1);
        return;
    }
    n = tz_collect(a, DRAM_LO, DRAM_END, tz, TZ_MAX);
    CHECK_EQ(n, 3); /* nothing but the three named ones: every DART tz page is inside one of them */
    CHECK_EQ(tz[0].id, 2);
    CHECK_EQ(tz[0].base, 0x10bd9a60000ULL);
    CHECK_EQ(tz[0].size, 0x25800000ULL);
    CHECK_EQ(tz[1].id, 4);
    CHECK_EQ(tz[1].base, 0x10bc8aa8000ULL);
    CHECK_EQ(tz[1].size, 0x2048000ULL);
    CHECK_EQ(tz[2].id, 15);
    CHECK_EQ(tz[2].base, 0x10bd15f0000ULL);
    CHECK_EQ(tz[2].size, 0x4000);
    for (u32 i = 0; i < 3; i++) {
        CHECK_EQ(tz[i].src, TZ_SRC_ID);
        CHECK_EQ(tz[i].status, TZ_OK);
    }
    CHECK_STR(tz[2].who, "dart-disp0"); /* the first DART whose tz page it holds */
    CHECK_STR(tz[0].who, "");
    CHECK_STR(tz[1].who, "");
    free(a);
}

TEST(real_adt_every_dart_tz_property_is_reconciled_with_a_listed_region) {
    u8 *a = real_adt();
    struct tz_region tz[TZ_MAX];
    int io;
    u32 n, seen = 0;

    if (!a) {
        CHECK(1);
        return;
    }
    n = tz_collect(a, DRAM_LO, DRAM_END, tz, TZ_MAX);
    io = adt_path_offset(a, "/arm-io");
    CHECK(io > 0);
    for (int c = io, k = adt_get_child_count(a, io); k > 0; k--) {
        u32 len = 0;
        const u32 *w;

        c = k == adt_get_child_count(a, io) ? adt_first_child_offset(a, io) : adt_next_sibling_offset(a, c);
        w = adt_getprop(a, c, "tz", &len);
        if (!w)
            continue;
        seen++;
        CHECK(len >= 16);
        CHECK_EQ(w[1], 1); /* one range */
        u64 first = (u64)w[2] << 12, last = ((u64)w[3] + 1) << 12;
        bool held = false;

        for (u32 i = 0; i < n; i++)
            if (tz[i].status == TZ_OK && first >= tz[i].base && last <= tz[i].base + tz[i].size)
                held = true;
        CHECK(held);
        CHECK_EQ(first, 0x10bd15f0000ULL);
    }
    CHECK_EQ(seen, 2); /* dart-disp0 and dart-dcp, nobody else has a tz property */
    free(a);
}

TEST(real_adt_guard_bands_lie_above_the_top_and_clear_of_everything_el2_uses) {
    u8 *a = real_adt();
    struct tz_region tz[TZ_MAX];
    static struct tz_deny d[TZ_DENY_MAX];
    u32 n, nd, skipped;
    u64 bb, bs;

    if (!a) {
        CHECK(1);
        return;
    }
    n = tz_collect(a, DRAM_LO, DRAM_END, tz, TZ_MAX);
    nd = tz_deny_collect(a, DRAM_LO, DRAM_END, TOP, FB, tz, n, d, TZ_DENY_MAX, &skipped);
    CHECK(tz_band(tz[2].base, TOP, &bb, &bs)); /* region-id-15 */
    CHECK_EQ(bb, 0x10bd15f0000ULL - 16 * 0x4000);
    CHECK_EQ(bs, 16 * 0x4000);
    /* the hardware saw errors 4 to 14 pages below it: all inside the band; the DCP segment (id 157) and the page tables of ids 122/124 are in it */
    for (u64 p = 4; p <= 14; p++)
        CHECK(in(0x10bd15f0000ULL - p * 0x4000, bb, bs));
    CHECK(tz_band(tz[0].base, TOP, &bb, &bs));
    CHECK(bb >= TOP && bb + bs == tz[0].base);
    CHECK(tz_band(tz[1].base, TOP, &bb, &bs));
    CHECK(bb >= TOP && bb + bs == tz[1].base);
    /* no band overlaps an entry EL2 keeps mapped */
    for (u32 t = 0; t < n; t++) {
        CHECK(tz_band(tz[t].base, TOP, &bb, &bs));
        for (u32 i = 0; i < nd; i++)
            if (d[i].allowed)
                CHECK(!(bb < d[i].base + d[i].size && d[i].base < bb + bs));
    }
    /* normal RAM is never banded */
    CHECK(!tz_band(TOP, TOP, &bb, &bs));
    CHECK(!tz_band(TOP + 0x4000, TOP + 0x8000, &bb, &bs));
    CHECK(tz_band(TOP + 0x8000, TOP, &bb, &bs));
    CHECK_EQ(bb, TOP);
    CHECK_EQ(bs, 0x8000);
    free(a);
}

TEST(real_adt_deny_set_is_every_entry_above_the_top_but_the_framebuffer_and_the_display_dart_tables) {
    u8 *a = real_adt();
    struct tz_region tz[TZ_MAX];
    static struct tz_deny d[TZ_DENY_MAX];
    u32 n, nd, skipped, allowed = 0, denied = 0;
    u64 gone = 0;

    if (!a) {
        CHECK(1);
        return;
    }
    n = tz_collect(a, DRAM_LO, DRAM_END, tz, TZ_MAX);
    nd = tz_deny_collect(a, DRAM_LO, DRAM_END, TOP, FB, tz, n, d, TZ_DENY_MAX, &skipped);
    CHECK_EQ(skipped, 0);
    CHECK_EQ(nd, 88); /* 91 entries above the top less the 3 TZ regions */
    for (u32 i = 0; i < nd; i++) {
        CHECK(d[i].base >= TOP);
        CHECK(d[i].id != 2 && d[i].id != 4 && d[i].id != 15); /* those are removed as TZ regions */
        if (d[i].allowed)
            allowed++;
        else {
            denied++;
            gone += d[i].size;
        }
    }
    CHECK_EQ(allowed, 23); /* the framebuffer (14) and 22 pt-region entries of dart-dcp*, dart-disp* */
    CHECK_EQ(denied, 65);
    /* what is denied includes the neighbours of the TZ page: the DCP segment 157 and the tables of 122 and 124 */
    u32 want[] = {157, 122, 124};
    for (u32 w = 0; w < 3; w++) {
        bool found = false;

        for (u32 i = 0; i < nd; i++)
            if (d[i].id == want[w] && !d[i].allowed)
                found = true;
        CHECK(found);
    }
    /* what EL2 uses is not denied, by address: the framebuffer, every pt-region of the display DARTs of this machine, and the L1 tables they hold */
    {
        u64 used[][2] = {{FB, 0x72c4000ULL},     {0x10bffed0000ULL, 0x20000},  {0x10bffe80000ULL, 0x20000}, {0x10bffe60000ULL, 0x20000},
                         {0x10bffe20000ULL, 0x10000}, {0x10bffea0000ULL, 0x30000}, {0x10bffe30000ULL, 0x30000}};

        for (unsigned u = 0; u < sizeof used / sizeof used[0]; u++)
            for (u64 p = used[u][0]; p < used[u][0] + used[u][1]; p += 0x4000)
                for (u32 i = 0; i < nd; i++)
                    if (!d[i].allowed)
                        CHECK(!in(p, d[i].base, d[i].size));
    }
    CHECK(gone > 0 && gone < 886ULL * 0x100000);
    printf("deny: %u entries, 0x%lx bytes denied, %u allowed\n", denied, gone, allowed);
    free(a);
}

/* The OpenBoot settings are read in place from /chosen nvram-proxy-data (ob_settings_adt.c): the property lies inside the ADT blob, which iBoot put
 * in normal RAM (/chosen/memory-map DeviceTree). Neither the blob nor the property may lie in any carve-out entry the deny set takes out of EL2's map. */
TEST(real_adt_nvram_proxy_data_lies_in_the_device_tree_below_the_top_and_in_no_denied_entry) {
    u8 *a = real_adt();
    struct tz_region tz[TZ_MAX];
    static struct tz_deny d[TZ_DENY_MAX];
    u32 n, nd, skipped, len = 0, mlen = 0;
    int chosen, mm;
    const u8 *bank;
    const void *dtp;
    u64 dt[2], start, end;

    if (!a) {
        CHECK(1);
        return;
    }
    n = tz_collect(a, DRAM_LO, DRAM_END, tz, TZ_MAX);
    nd = tz_deny_collect(a, DRAM_LO, DRAM_END, TOP, FB, tz, n, d, TZ_DENY_MAX, &skipped);
    chosen = adt_path_offset(a, "/chosen");
    mm = adt_path_offset(a, "/chosen/memory-map");
    CHECK(chosen >= 0 && mm >= 0);
    bank = adt_getprop(a, chosen, "nvram-proxy-data", &len);
    dtp = adt_getprop(a, mm, "DeviceTree", &mlen);
    CHECK(bank != NULL && len > 0);
    CHECK(dtp != NULL && mlen == 16);
    if (!bank || !dtp)
        return;
    memcpy(dt, dtp, sizeof dt);
    CHECK(bank >= a && bank + len <= a + dt[1]);
    start = dt[0] + (u64)(bank - a);
    end = start + len;
    CHECK(dt[0] >= DRAM_LO && dt[0] + dt[1] <= TOP);
    CHECK(end <= TOP);
    for (u32 i = 0; i < nd; i++)
        CHECK(!(start < d[i].base + d[i].size && d[i].base < end));
    free(a);
}

/* ---- ADTs built here ---- */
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

static void dart(struct blob *k, const char *name, u32 pfn_first, u32 pfn_last)
{
    u32 tz[14] = {0, 1, pfn_first, pfn_last};

    head(k, 2, 0, name);
    prop(k, "tz", tz, sizeof tz);
}

/* carve-outs: 2 (ANS), 4, 15 (not present: missing), plus 90 a 64 KiB entry above the top, 91 an unaligned one, 92 a 32 MiB entry holding a tz page */
static struct blob build(bool with_15, u32 darts)
{
    struct blob k = {0};

    head(&k, 1, 2, "device-tree");
    head(&k, 1, 1, "chosen");
    head(&k, 1 + 7 + (with_15 ? 1 : 0), 0, "carveout-memory-map");
    region(&k, 2, 0x10bd9a60000ULL, 0x25800000);
    region(&k, 4, 0x10bc8aa8000ULL, 0x2048000);
    if (with_15)
        region(&k, 15, 0x10bd15f0000ULL, 0x4000);
    region(&k, 90, 0x10bd0000000ULL, 0x10000);
    region(&k, 91, 0x10bd1000800ULL, 0x4000);   /* not 16 KiB aligned */
    region(&k, 92, 0x10bcc000000ULL, 0x2000000); /* 32 MiB */
    region(&k, 93, 0x10bd2000000ULL, 0x8000);    /* the framebuffer's entry */
    region(&k, 94, 0x10b00000000ULL, 0x4000);    /* below the top */
    head(&k, 1, darts, "arm-io");
    return k;
}

TEST(a_dart_tz_page_inside_an_entry_that_is_not_named_adds_that_entry) {
    struct blob k = build(true, 1);
    struct tz_region tz[TZ_MAX];
    u32 n;

    dart(&k, "dart-foo", 0x10bd0000, 0x10bd0000); /* the page 0x10bd0000000: inside id 90 */
    adt_shim_size = k.n;
    n = tz_collect(k.b, DRAM_LO, DRAM_END, tz, TZ_MAX);
    CHECK_EQ(n, 4);
    CHECK_EQ(tz[3].src, TZ_SRC_DART);
    CHECK_EQ(tz[3].id, 90);
    CHECK_EQ(tz[3].base, 0x10bd0000000ULL);
    CHECK_EQ(tz[3].size, 0x10000);
    CHECK_STR(tz[3].who, "dart-foo");
    free(k.b);
}

TEST(a_dart_tz_page_in_a_big_entry_or_in_none_is_just_the_page) {
    struct blob k = build(true, 2);
    struct tz_region tz[TZ_MAX];
    u32 n;

    dart(&k, "dart-big", 0x10bcc100, 0x10bcc100);  /* 0x10bcc100000 inside the 32 MiB id 92 */
    dart(&k, "dart-hole", 0x10bd3002, 0x10bd3002); /* 0x10bd3002000: in no entry, not 16 KiB aligned */
    adt_shim_size = k.n;
    n = tz_collect(k.b, DRAM_LO, DRAM_END, tz, TZ_MAX);
    CHECK_EQ(n, 5);
    CHECK_EQ(tz[3].id, 0);
    CHECK_EQ(tz[3].base, 0x10bcc100000ULL);
    CHECK_EQ(tz[3].size, 0x4000);
    CHECK_EQ(tz[4].id, 0);
    CHECK_EQ(tz[4].base, 0x10bd3000000ULL);
    CHECK_EQ(tz[4].size, 0x4000);
    free(k.b);
}

TEST(a_dart_tz_page_outside_dram_is_ignored_and_a_missing_or_bad_id_is_reported) {
    struct blob k = build(false, 1);
    struct tz_region tz[TZ_MAX];
    u32 n;

    dart(&k, "dart-mmio", 0x00290c00, 0x00290c00);
    adt_shim_size = k.n;
    n = tz_collect(k.b, DRAM_LO, DRAM_END, tz, TZ_MAX);
    CHECK_EQ(n, 3); /* ids 2, 4 and the missing 15 */
    CHECK_EQ(tz[2].id, 15);
    CHECK_EQ(tz[2].status, TZ_MISSING);
    CHECK_EQ(tz[2].size, 0);
    CHECK_EQ(tz[0].status, TZ_OK);
    /* bounds: a DRAM end below the entries makes them bad, not unmapped */
    n = tz_collect(k.b, DRAM_LO, 0x10bd9a60000ULL, tz, TZ_MAX);
    CHECK_EQ(tz[0].status, TZ_BADBOUNDS);
    CHECK_EQ(tz[0].size, 0);
    free(k.b);
}

TEST(deny_skips_unaligned_entries_keeps_the_framebuffer_and_never_touches_normal_ram) {
    struct blob k = build(true, 0);
    struct tz_region tz[TZ_MAX];
    struct tz_deny d[TZ_DENY_MAX];
    u32 n, nd, skipped;

    adt_shim_size = k.n;
    adt_shim_size = k.n;
    n = tz_collect(k.b, DRAM_LO, DRAM_END, tz, TZ_MAX);
    nd = tz_deny_collect(k.b, DRAM_LO, DRAM_END, TOP, 0x10bd2000000ULL + 0x1000, tz, n, d, TZ_DENY_MAX, &skipped);
    CHECK_EQ(skipped, 1); /* id 91 */
    CHECK_EQ(nd, 3);      /* 90, 92, 93; not 2, 4, 15 (TZ), not 94 (below the top) */
    for (u32 i = 0; i < nd; i++) {
        CHECK(d[i].id == 90 || d[i].id == 92 || d[i].id == 93);
        CHECK_EQ(d[i].allowed, d[i].id == 93);
    }
    /* a top above every entry denies nothing */
    nd = tz_deny_collect(k.b, DRAM_LO, DRAM_END, DRAM_END, 0, tz, n, d, TZ_DENY_MAX, &skipped);
    CHECK_EQ(nd, 0);
    free(k.b);
}

TEST(a_damaged_adt_gives_nothing_to_unmap) {
    struct tz_region tz[TZ_MAX];
    struct tz_deny d[4];
    u32 skipped;
    u8 junk[64] = {0};

    junk[0] = 200; /* a root with 200 properties that are not there */
    adt_shim_size = sizeof junk;
    CHECK_EQ(tz_deny_collect(junk, DRAM_LO, DRAM_END, TOP, 0, NULL, 0, d, 4, &skipped), 0);
    (void)tz;
}

/* ---- S1-B: the gpu allow list (el2_agx_map) ---- */

static bool range_overlaps(u64 b1, u64 s1, u64 b2, u64 s2)
{
    return b1 < b2 + s2 && b2 < b1 + s1;
}

/* The runtime-ADT proof of the S1-B inventory: the /arm-io/sgx _DSM carve-outs above the top of normal RAM
 * (gfx-handoff 0x10bfff20000, gfx-shared-region 0x10bfff28000, gfx-shared-l2-region 0x10bfff24000, all
 * PROVEN by HWQ-A9 and adt-t6050.bin) are deny-set entries; the gpu allow list claims them whole and the
 * keep step marks exactly them — no TZ region, no unrelated carve-out is touched. */
TEST(real_adt_the_gpu_allow_list_keeps_the_dsm_carveouts_and_nothing_else) {
    u8 *a = real_adt();
    struct tz_region tz[TZ_MAX];
    static struct tz_deny d[TZ_DENY_MAX];
    static bool was_allowed[TZ_DENY_MAX];
    struct agx_range blockers[TZ_MAX * 2];
    struct el2_agx_map m;
    u32 n, nd, skipped, nb, nreg, kept, gpu_overlap, newly_allowed;

    if (!a) {
        CHECK(1);
        return;
    }
    n = tz_collect(a, DRAM_LO, DRAM_END, tz, TZ_MAX);
    nd = tz_deny_collect(a, DRAM_LO, DRAM_END, TOP, FB, tz, n, d, TZ_DENY_MAX, &skipped);
    nb = el2_agx_blockers(tz, n, TOP, blockers, TZ_MAX * 2);
    CHECK_EQ(el2_agx_map_fill_adt(&m, a, blockers, nb, d, nd, &nreg), EL2_AGX_MAP_OK);
    CHECK(nreg >= 3); /* handoff, shared, shared-l2 at minimum */
    for (u32 j = 0; j < m.n; j++)
        CHECK(el2_agx_map_covers(&m, m.e[j].base, m.e[j].size)); /* the launch gate holds for every region */
    for (u32 i = 0; i < nd; i++)
        was_allowed[i] = d[i].allowed;
    kept = el2_agx_map_keep(d, nd, &m);
    CHECK(kept > 0);
    /* every entry the map overlaps became allowed by the gpu, with its mark; everything else is unchanged */
    gpu_overlap = 0;
    newly_allowed = 0;
    for (u32 i = 0; i < nd; i++) {
        bool overlapped = false;

        for (u32 j = 0; j < m.n; j++)
            if (range_overlaps(d[i].base, d[i].size, m.e[j].base, m.e[j].size))
                overlapped = true;
        if (overlapped) {
            gpu_overlap++;
            CHECK(d[i].allowed);
            if (!was_allowed[i]) {
                CHECK_STR(d[i].why, "gpu allow");
                newly_allowed++;
            }
        } else {
            CHECK(d[i].allowed == was_allowed[i]);
        }
    }
    CHECK_EQ(newly_allowed, kept);
    CHECK(gpu_overlap >= 3); /* handoff, shared, shared-l2: the above-top _DSM pages */
    CHECK_EQ(el2_agx_map_keep(d, nd, &m), 0); /* idempotent */
    free(a);
}

/* The same on an ADT built here: one above-top entry is the gpu's gfx-handoff and is claimed whole, the
 * unrelated neighbour stays denied, a below-top region registers with no keep, and the refusal cases
 * (TZ collision, half a property pair) never register anything. */
TEST(the_gpu_allow_list_claims_whole_entries_and_refuses_tz_collisions) {
    static u64 handoff[2] = { 0x10bfff20000ULL, 0x4000 };
    static const u64 shared[2] = { 0x10bfff28000ULL, 0x80000 };
    static const u64 data[2] = { 0x100024f4000ULL, 0xc0000 };
    struct blob k = {0};
    struct tz_region tz[TZ_MAX];
    struct tz_deny d[TZ_DENY_MAX];
    struct agx_range blockers[TZ_MAX * 2];
    struct el2_agx_map m;
    u32 n, nd, skipped, nb, nreg, kept;

    head(&k, 1, 2, "device-tree");
    head(&k, 1, 1, "chosen");
    head(&k, 1 + 3, 0, "carveout-memory-map");
    region(&k, 2, 0x10bd9a60000ULL, 0x25800000); /* the ANS TZ region */
    region(&k, 60, 0x10bfff20000ULL, 0x4000);    /* above the top: the gpu's handoff page */
    region(&k, 61, 0x10bd0000000ULL, 0x10000);   /* above the top, nobody claims it */
    head(&k, 1, 1, "arm-io");
    head(&k, 7, 0, "sgx");
    prop(&k, "gfx-handoff-base", &handoff[0], 8);
    prop(&k, "gfx-handoff-size", &handoff[1], 8);
    prop(&k, "gfx-shared-region-base", &shared[0], 8);
    prop(&k, "gfx-shared-region-size", &shared[1], 8);
    prop(&k, "gfx-data-base", &data[0], 8);
    prop(&k, "gfx-data-size", &data[1], 8);
    adt_shim_size = k.n;
    n = tz_collect(k.b, DRAM_LO, DRAM_END, tz, TZ_MAX);
    CHECK_EQ(n, 3); /* id 2 plus ids 4 and 15 reported missing */
    CHECK_EQ(tz[0].id, 2);
    CHECK_EQ(tz[0].status, TZ_OK);
    nd = tz_deny_collect(k.b, DRAM_LO, DRAM_END, TOP, 0, tz, n, d, TZ_DENY_MAX, &skipped);
    CHECK_EQ(nd, 2); /* 60 and 61: 2 is the TZ region, the below-top data region is not denied */
    nb = el2_agx_blockers(tz, n, TOP, blockers, TZ_MAX * 2);
    CHECK_EQ(nb, 2); /* the region and its guard band */
    CHECK_EQ(el2_agx_map_fill_adt(&m, k.b, blockers, nb, d, nd, &nreg), EL2_AGX_MAP_OK);
    CHECK_EQ(nreg, 3);
    kept = el2_agx_map_keep(d, nd, &m);
    CHECK_EQ(kept, 1); /* only the claimed entry */
    CHECK(d[0].allowed && d[0].id == 60);
    CHECK_STR(d[0].why, "gpu allow");
    CHECK(!d[1].allowed); /* the unrelated carve-out stays denied */
    /* a gpu region colliding with the TZ region refuses the whole fill (a second blob: prop() copies the
     * value at build time, so the colliding base is baked in) */
    {
        struct blob bad = {0};
        static u64 tz_base[2] = { 0x10bd9a60000ULL, 0x4000 };

        head(&bad, 1, 2, "device-tree");
        head(&bad, 1, 1, "chosen");
        head(&bad, 1 + 3, 0, "carveout-memory-map");
        region(&bad, 2, 0x10bd9a60000ULL, 0x25800000);
        region(&bad, 60, 0x10bfff20000ULL, 0x4000);
        region(&bad, 61, 0x10bd0000000ULL, 0x10000);
        head(&bad, 1, 1, "arm-io");
        head(&bad, 3, 0, "sgx");
        prop(&bad, "gfx-handoff-base", &tz_base[0], 8); /* inside region-id-2 */
        prop(&bad, "gfx-handoff-size", &tz_base[1], 8);
        adt_shim_size = bad.n;
        CHECK_EQ(el2_agx_map_fill_adt(&m, bad.b, blockers, nb, d, nd, &nreg), EL2_AGX_MAP_BLOCK);
        CHECK_EQ(m.n, 0); /* nothing registered on a refusal */
        free(bad.b);
    }
    /* half a property pair is an ADT shape error */
    {
        struct blob half = {0};

        head(&half, 1, 2, "device-tree");
        head(&half, 1, 0, "chosen");
        head(&half, 1, 1, "arm-io");
        head(&half, 2, 0, "sgx");
        prop(&half, "gfx-handoff-base", &handoff[0], 8); /* no size */
        adt_shim_size = half.n;
        CHECK_EQ(el2_agx_map_fill_adt(&m, half.b, blockers, nb, d, nd, &nreg), EL2_AGX_MAP_INVAL);
        free(half.b);
    }
    free(k.b);
}
