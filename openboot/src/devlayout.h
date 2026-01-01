/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Device layout derived from the ADT and boot_args instead of M5 Pro literals (device-config phase 0).
 * Pure: no globals, no heap, no printf; every function takes what it reads and returns a DL_* code, never panics.
 * The boot path calls them one constant at a time, each behind an equality test against the old M5 Pro value (tests/dbg_host/j716s_layout.h). */
#ifndef DEVLAYOUT_H
#define DEVLAYOUT_H

#include "types.h"
#include "devtopo.h"

/* DRAM from /chosen dram-base and dram-size (the end is exclusive). */
int dl_dram_from_adt(const void *adt, u64 *base, u64 *end);
/* DRAM from boot_args: base = phys_base aligned down to 4 GiB (memory.c ram_base), end = base + mem_size_actual. */
int dl_dram_from_boot_args(u64 phys_base, u64 mem_size_actual, u64 *base, u64 *end);

/* The DRAM window of this boot (A3/A4): /chosen dram-base + dram-size, else boot_args (dl_dram_from_boot_args). *source = DL_DRAM_ADT or DL_DRAM_BOOT_ARGS.
 * DL_E_* when neither names a usable window. */
#define DL_DRAM_ADT       1
#define DL_DRAM_BOOT_ARGS 2
int dl_dram_window(const void *adt, u64 phys_base, u64 mem_size_actual, u64 *base, u64 *end, int *source);
/* Does the window fit what stage 2 is built for: base and end 1 GiB aligned (one level-2 table per level-1 entry), base < end <= max_end.
 * DL_OK, DL_E_FORMAT (not aligned), DL_E_RANGE (empty, or end above max_end: more DRAM than the static tables hold), DL_E_ARG. */
int dl_dram_check(u64 base, u64 end, u64 max_end);

/* The AIC register base as a CPU physical address: /arm-io/aic reg[0] through the /arm-io ranges (2/2/2 cells only). */
int dl_aic_base(const void *adt, u64 *addr);

/* From /cpus/cpuN reg: cluster = reg >> 8, core = reg & 0xff (edk2_handoff.c produce_aic reads the same). */
int dl_cpu_topology(const void *adt, struct dl_topology *t);
/* Bit position of (cluster, core) in a start mask: cluster * max_cores_per_cluster + core; 0xffffffff when outside the topology. */
u32 dl_cpu_mask_shift(const struct dl_topology *t, u32 cluster, u32 core);

struct dl_range {
    const char *name;
    u64 base, size;
};
/* 0 = no two ranges overlap, 1 = *a and *b (indices) overlap, -1 = bad input (NULL, empty range, base + size wraps). */
int dl_ranges_overlap(const struct dl_range *r, u32 n, u32 *a, u32 *b);


/* ---- the early fixed regions: the persistent log (lifeline) and the debug region ----
 *
 * Rule A (decided for phase 0): iBoot's load island is the carveout record region-id-45 of /chosen/carveout-memory-map. The block lies at fixed
 * distances below its END: lifeline log base = end - 0xb00000 (the 64 KiB ring; the 64 KiB bounce buffer sits below it), debug region base =
 * end - 0x1000000, each rounded DOWN to its alignment. On the M5 Pro (region-id-45 = 0x10004000000..0x10024000000) this is exactly the old
 * constants 0x10023500000 and 0x10023000000. A map without that record falls back to the top of DRAM (/chosen dram-base + dram-size, else the
 * top the caller gives from boot_args) at the same distances. The fallback block may lie in a carveout of another device: the caller checks
 * it with dl_carveout_hit and refuses to continue on a hit. */
#define DL_ISLAND_REGION_ID     45
#define DL_LIFELINE_FROM_ANCHOR 0xb00000ULL
#define DL_DBG_FROM_ANCHOR      0x1000000ULL
#define DL_LIFELINE_ALIGN       0x100000ULL
#define DL_DBG_ALIGN            0x1000000ULL
#define DL_LIFELINE_REGION_SIZE 0x20000ULL  /* bounce buffer + ring: lifeline.h LIFELINE_REGION_SIZE (a test checks they are equal) */
#define DL_DBG_SIZE             0x400000ULL /* dbg_region.h DBG_REGION_SIZE (a test checks they are equal) */

#define DL_PLACE_ISLAND   1
#define DL_PLACE_DRAM_TOP 2

struct dl_early {
    int source;              /* DL_PLACE_ISLAND or DL_PLACE_DRAM_TOP */
    u64 anchor;              /* the end of region-id-45, or the top of DRAM */
    u64 lifeline_log_base;   /* the ring; the region (bounce buffer + ring) starts 64 KiB below it */
    u64 dbg_base;
    u64 dram_base, dram_end; /* /chosen dram-base/dram-size (or the caller's top with base 0); 0/0 when unknown */
};

/* One record of /chosen/carveout-memory-map: region-id-<id> = {base, size}. DL_E_NOPROP when the map or the record is absent, DL_E_FORMAT when
 * the record is not 16 bytes, DL_E_RANGE for a zero size or a wrap. */
int dl_carveout_region(const void *adt, u32 id, u64 *base, u64 *size);
/* 1 when [base, base+size) overlaps any record of the map (*id = the first found), 0 when none, a DL_E_* on bad input or a malformed record. */
int dl_carveout_hit(const void *adt, u64 base, u64 size, u32 *id);
/* The block for the lifeline log and the debug region by rule A. fallback_dram_top = boot_args phys_base + mem_size (0 = none), used only when
 * the ADT has no DRAM of its own and the map has no region-id-45. */
int dl_early_regions(const void *adt, u64 fallback_dram_top, struct dl_early *out);
/* The overlap guard of the boot path: the lifeline region, the debug region, the image and the FD window [fd_base, dram_end) are four disjoint
 * ranges, the first two and the FD base inside DRAM; image_size 0 leaves the image out (it has no address in DRAM to compare). DL_OK, DL_E_RANGE (*a, *b = the two ranges that overlap, indices into
 * {lifeline, dbg, image, fd}; both 0xffffffff when the fault is not a pair) or DL_E_ARG. */
int dl_early_validate(const struct dl_early *e, u64 image_base, u64 image_size, u64 fd_base, u32 *a, u32 *b);

#endif
