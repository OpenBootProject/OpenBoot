/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef TZ_MAP_H
#define TZ_MAP_H

#include "types.h"

/*
 * Which DRAM ranges leave EL2's maps (and the guest's stage 2), from the ADT alone: pure, no printf, no register, so a host test runs it on
 * the real runtime ADT of the M5 Pro. tz_collect names the ranges the hardware refuses to the application processor (region-id-2 the ANS
 * region, region-id-4 the SEP TZ0, region-id-15 a display/DCP DART TrustZone page: all three read as a synchronous external abort), and cross-checks
 * them against the `tz` property of every DART node, which names its TrustZone page by page frame number; a `tz` page that no listed region
 * holds is added (the smallest carve-out entry that holds it, or the page alone). tz_deny_collect lists every carve-out entry above the top
 * of normal RAM that EL2 does not need (the coprocessors' private memory), with the allowlist of what it does.
 */

#define TZ_MAX 8
#define TZ_DENY_MAX 128
#define TZ_BAND_PAGES 16 /* 16 KiB pages below a TZ region that a prefetcher running up a stream reaches (hardware: 4 to 14 pages) */
#define TZ_ENTRY_MAX 0x100000ULL /* a carve-out entry holding a tz page counts as the TZ region itself only up to this size */

enum tz_src {
    TZ_SRC_ID = 1,   /* named explicitly: region-id-N of /chosen/carveout-memory-map */
    TZ_SRC_DART = 2, /* found through the tz property of a DART node */
};

enum tz_status {
    TZ_OK = 0,
    TZ_MISSING,   /* no such property, or not 16 bytes */
    TZ_BADBOUNDS, /* empty, not 16 KiB aligned, or not inside DRAM */
};

struct tz_region {
    u64 base, size;
    u32 id;      /* region-id-N, 0 when the region is a bare page found through a DART */
    u8 src, status;
    char who[32]; /* the DART node that names it (src DART), or that confirmed it (src ID), else "" */
};

/* Fills out[] (at most max) and returns how many; an explicit id that is missing or bad is returned with its status and base/size 0. */
u32 tz_collect(const void *adt, u64 dram_lo, u64 dram_end, struct tz_region *out, u32 max);

/* The guard band below a TZ region: the TZ_BAND_PAGES pages under base, clipped to start at or above floor (the top of normal RAM: normal RAM
 * is never banded). False if nothing is left. */
bool tz_band(u64 base, u64 floor, u64 *band_base, u64 *band_size);

struct tz_deny {
    u64 base, size;
    u32 id;
    bool allowed;  /* kept mapped: the framebuffer or a display DART page table */
    char why[24];
};

/* Every region-id entry lying wholly in DRAM at or above top, 16 KiB aligned and not overlapping a TZ region, in ADT order. Allowed entries: the one
 * holding fb_base (the framebuffer EL2 draws into: fb.c, display.c), those overlapping a pt-region-N of a DART node named dart-dcp* or dart-disp*
 * (display.c: dart_setup_pt_region, dart.c keep_pts: EL2 reads and writes the tables iBoot built), and, only in an AGX_EXT image, the entries the
 * gpu allow list claims whole (the /arm-io/sgx gfx _DSM carve-outs, why "gpu allow": tz_map.c applies el2_agx_map at the end of the collect, so the
 * keep is effective for every consumer of the deny set). *skipped counts the entries left out for alignment. */
u32 tz_deny_collect(const void *adt, u64 dram_lo, u64 dram_end, u64 top, u64 fb_base, const struct tz_region *tz, u32 ntz, struct tz_deny *out,
                    u32 max, u32 *skipped);

#endif
