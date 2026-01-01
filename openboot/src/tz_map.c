/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "tz_map.h"
#include <string.h>
#include "adt.h"
#ifndef DBG_HOST
#include "../build/build_cfg.h" /* RELEASE */
#endif
#include "dbg/dbg_config.h" /* PMP_M5B */

/* PMP_M5B/PMP_M5C images (never RELEASE) adopt the iBoot-configured dart-pmp0 and add mappings to its tables
 * (pmp_m5b_main.c, rtkit buffers), so EL2 must read and write the table pages iBoot placed in the carve-out
 * (pt-region-0/1 of dart-pmp0, 16 KiB each): run pmp-m5b-memorder took a level-3 translation fault at the adopted
 * TTBR0 table (FAR 0x10bffadc040) on the PMP's first buffer request. Every other image keeps them denied. */
#if defined(PMP_M5B) && !defined(RELEASE)
#define TZ_KEEP_PMP_DART 1
#else
#define TZ_KEEP_PMP_DART 0
#endif

#include "dbg/dbg_config.h" /* AGX_EXT: defined only via build/dbg_cfg.h; include this before testing it */

/* AGX_EXT images (the Windows GPU device surface) run agxmem/UAT/_DSM probes against the /arm-io/sgx gfx carve-outs
 * above the top of normal RAM (gpu-region, gfx-shared-l2-region, gfx-shared-region, gfx-handoff = region-id 8/217/52/56),
 * so the deny set keeps them readable at EL2; the guest's stage 2 keeps them regardless (the KMD map_phys's them).
 * S1-H1B: this keep lives here, in the deny-set builder the effective deny loop consumes — the mcc.c copy was compiled
 * out because mcc.c includes no dbg_config.h and never saw AGX_EXT, so the four carve-outs left EL2's map and
 * hwprobe agxmem read nothing (run gpu-s1-h1b-mem). Modelled on the dart-pmp* keep of 67d883ea: one gate in tz_map.c,
 * effective for every caller of tz_deny_collect (mcc.c deny loop, uefi_launch prepare). */
#ifdef AGX_EXT
#define TZ_KEEP_AGX_GFX 1
#include "el2_agx_map.h" /* the allow policy: el2_agx_blockers/fill_adt/keep */
#else
#define TZ_KEEP_AGX_GFX 0
#endif

#define GRANULE 0x4000ULL
#define CARVEOUT_NODE "/chosen/carveout-memory-map"

static const char *const tz_ids[] = {"region-id-2", "region-id-4", "region-id-15"};

static bool bounds_ok(u64 base, u64 size, u64 dram_lo, u64 dram_end)
{
    return size && !((base | size) & (GRANULE - 1)) && base >= dram_lo && base < dram_end && size <= dram_end - base;
}

static bool is_16(const void *p, u32 len)
{
    return p && len == 16;
}

/* The smallest region-id entry that holds [pa, pa + len); false if none. */
static bool covering_entry(const void *adt, int node, u64 pa, u64 len, u64 *base, u64 *size, u32 *id)
{
    bool found = false;

    ADT_FOREACH_PROPERTY(adt, node, prop)
    {
        u64 reg[2];
        u32 n = 0;

        if (strncmp(prop->name, "region-id-", 10) || prop->size != 16)
            continue;
        memcpy(reg, prop->value, 16);
        if (pa < reg[0] || pa - reg[0] >= reg[1] || len > reg[1] - (pa - reg[0]))
            continue;
        if (found && reg[1] >= *size)
            continue;
        for (const char *c = prop->name + 10; *c >= '0' && *c <= '9'; c++)
            n = n * 10 + (*c - '0');
        *base = reg[0];
        *size = reg[1];
        *id = n;
        found = true;
    }
    return found;
}

static bool covered_by(const struct tz_region *r, u32 n, u64 base, u64 size)
{
    for (u32 i = 0; i < n; i++)
        if (r[i].status == TZ_OK && base >= r[i].base && base - r[i].base < r[i].size && size <= r[i].size - (base - r[i].base))
            return true;
    return false;
}

static void copy_name(char *dst, u32 cap, const char *src)
{
    u32 i = 0;

    for (; src && src[i] && i + 1 < cap; i++)
        dst[i] = src[i];
    dst[i] = 0;
}

/* One DART node's tz property: u32 words [0]=?, [1]=count, then count pairs of (first, last) page frame numbers of 4 KiB, inclusive. */
static u32 dart_tz(const void *adt, int node, int dart, u64 dram_lo, u64 dram_end, struct tz_region *out, u32 n, u32 max)
{
    u32 len = 0;
    const u8 *p = adt_getprop(adt, dart, "tz", &len);
    u32 w[16], count;

    if (!p || len < 16 || len > sizeof w || (len & 3))
        return n;
    memcpy(w, p, len);
    count = w[1];
    for (u32 i = 0; i < count && 3 + 2 * i < len / 4; i++) {
        u64 first = (u64)w[2 + 2 * i] << 12, last = ((u64)w[3 + 2 * i] + 1) << 12, base, size;
        u32 id = 0;

        if (last <= first || first < dram_lo || last > dram_end)
            continue; /* not DRAM (or empty): nothing to unmap */
        if (covered_by(out, n, first, last - first)) {
            for (u32 k = 0; k < n; k++)
                if (out[k].status == TZ_OK && first >= out[k].base && first - out[k].base < out[k].size && !out[k].who[0])
                    copy_name(out[k].who, sizeof out[k].who, adt_get_name(adt, dart));
            continue;
        }
        if (n >= max)
            break;
        if (!covering_entry(adt, node, first, last - first, &base, &size, &id) || size > TZ_ENTRY_MAX) {
            base = first & ~(GRANULE - 1);
            size = ((last + GRANULE - 1) & ~(GRANULE - 1)) - base;
            id = 0;
        }
        if (!bounds_ok(base, size, dram_lo, dram_end))
            continue;
        out[n] = (struct tz_region){base, size, id, TZ_SRC_DART, TZ_OK, {0}};
        copy_name(out[n].who, sizeof out[n].who, adt_get_name(adt, dart));
        n++;
    }
    return n;
}

static u32 walk_darts(const void *adt, int node, int parent, u32 depth, u64 dram_lo, u64 dram_end, struct tz_region *out, u32 n, u32 max)
{
    int child = parent;

    if (depth > 3)
        return n;
    ADT_FOREACH_CHILD(adt, child)
    {
        const char *name = adt_get_name(adt, child);

        if (name && !strncmp(name, "dart", 4))
            n = dart_tz(adt, node, child, dram_lo, dram_end, out, n, max);
        n = walk_darts(adt, node, child, depth + 1, dram_lo, dram_end, out, n, max);
    }
    return n;
}

u32 tz_collect(const void *adt, u64 dram_lo, u64 dram_end, struct tz_region *out, u32 max)
{
    int node = adt_path_offset(adt, CARVEOUT_NODE), io;
    u32 n = 0;

    memset(out, 0, max * sizeof *out);
    for (u32 i = 0; i < sizeof tz_ids / sizeof tz_ids[0] && n < max; i++) {
        u32 len = 0;
        const void *p = node >= 0 ? adt_getprop(adt, node, tz_ids[i], &len) : NULL;
        u64 reg[2] = {0, 0};
        u32 id = 0;

        for (const char *c = tz_ids[i] + 10; *c; c++)
            id = id * 10 + (*c - '0');
        out[n].id = id;
        out[n].src = TZ_SRC_ID;
        if (!is_16(p, len)) {
            out[n++].status = TZ_MISSING;
            continue;
        }
        memcpy(reg, p, 16);
        if (!bounds_ok(reg[0], reg[1], dram_lo, dram_end)) {
            out[n++].status = TZ_BADBOUNDS;
            continue;
        }
        out[n].base = reg[0];
        out[n].size = reg[1];
        out[n++].status = TZ_OK;
    }
    io = adt_path_offset(adt, "/arm-io");
    if (node >= 0 && io >= 0)
        n = walk_darts(adt, node, io, 0, dram_lo, dram_end, out, n, max);
    return n;
}

bool tz_band(u64 base, u64 floor, u64 *band_base, u64 *band_size)
{
    u64 want = TZ_BAND_PAGES * GRANULE, lo;

    if (base < floor || base - floor < GRANULE)
        return false;
    lo = base - floor < want ? floor : base - want;
    *band_base = lo;
    *band_size = base - lo;
    return true;
}

static bool overlaps(u64 b1, u64 s1, u64 b2, u64 s2)
{
    return b1 < b2 + s2 && b2 < b1 + s1;
}

/* Does the entry overlap a pt-region of a display/DCP DART (or, in a PMP start image, of a dart-pmp*)? */
static bool dart_pt_entry(const void *adt, int io, u64 base, u64 size)
{
    int child = io;

    ADT_FOREACH_CHILD(adt, child)
    {
        const char *name = adt_get_name(adt, child);

        if (!name || (strncmp(name, "dart-dcp", 8) && strncmp(name, "dart-disp", 9) &&
                      !(TZ_KEEP_PMP_DART && !strncmp(name, "dart-pmp", 8))))
            continue;
        ADT_FOREACH_PROPERTY(adt, child, prop)
        {
            u64 r[2];

            if (strncmp(prop->name, "pt-region-", 10) || prop->size != 16)
                continue;
            memcpy(r, prop->value, 16);
            if (r[1] > r[0] && overlaps(base, size, r[0], r[1] - r[0]))
                return true;
        }
    }
    return false;
}

u32 tz_deny_collect(const void *adt, u64 dram_lo, u64 dram_end, u64 top, u64 fb_base, const struct tz_region *tz, u32 ntz, struct tz_deny *out,
                    u32 max, u32 *skipped)
{
    int node = adt_path_offset(adt, CARVEOUT_NODE), io = adt_path_offset(adt, "/arm-io");
    u32 n = 0;

    *skipped = 0;
    if (node < 0)
        return 0;
    ADT_FOREACH_PROPERTY(adt, node, prop)
    {
        u64 reg[2];
        u32 id = 0;
        bool hit = false;
        struct tz_deny *d;

        if (strncmp(prop->name, "region-id-", 10) || prop->size != 16)
            continue;
        memcpy(reg, prop->value, 16);
        if (reg[0] < top || reg[0] < dram_lo || !reg[1] || reg[0] >= dram_end || reg[1] > dram_end - reg[0])
            continue;
        if ((reg[0] | reg[1]) & (GRANULE - 1)) {
            (*skipped)++;
            continue;
        }
        for (u32 i = 0; i < ntz; i++)
            if (tz[i].status == TZ_OK && overlaps(reg[0], reg[1], tz[i].base, tz[i].size))
                hit = true;
        if (hit || n >= max)
            continue;
        for (const char *c = prop->name + 10; *c >= '0' && *c <= '9'; c++)
            id = id * 10 + (*c - '0');
        d = &out[n++];
        *d = (struct tz_deny){reg[0], reg[1], id, false, {0}};
        if (fb_base >= reg[0] && fb_base - reg[0] < reg[1]) {
            d->allowed = true;
            copy_name(d->why, sizeof d->why, "framebuffer");
        } else if (io >= 0 && dart_pt_entry(adt, io, reg[0], reg[1])) {
            d->allowed = true;
            copy_name(d->why, sizeof d->why, "display DART tables");
        }
    }
#if TZ_KEEP_AGX_GFX
    /* The gpu keep, at the effective point: the same allow policy uefi_launch re-validates at prepare
     * (el2_agx_map.h claims whole deny entries only, refuses TZ/guard-band collisions and partial claims)
     * applied to the set returned here, so the deny loop of every caller keeps exactly the claimed entries.
     * A refused fill keeps nothing: the carve-outs stay denied and the launch refuses later with the named
     * line — never an allow-all. Permissions: kept entries stay at the RW attributes of EL2's identity DRAM
     * map; mmu_pt has no read-only remap, so this is the smallest whole-entry exception (el2_agx_map.h). */
    if (n) {
        struct agx_range blockers[TZ_MAX * 2];
        struct el2_agx_map gpu_map = {0};
        u32 nb = el2_agx_blockers(tz, ntz, top, blockers, TZ_MAX * 2);
        u32 nreg = 0;

        if (el2_agx_map_fill_adt(&gpu_map, adt, blockers, nb, out, n, &nreg) == EL2_AGX_MAP_OK)
            el2_agx_map_keep(out, n, &gpu_map);
    }
#endif
    return n;
}
