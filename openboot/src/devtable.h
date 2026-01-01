/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The device table: plain data per board, generated at build time from devices/<soc>/<board>.toml by tools/devgen/devgen.py
 * (schema: docs/device-config/schema.md) and compiled into the image. Pure: no globals besides the const table, no heap, no printf.
 * Hardware blocks keep binding to the ADT by `compatible`; this table holds only what the ADT does not say. A miss means tier unknown. */
#ifndef DEVTABLE_H
#define DEVTABLE_H

#include "types.h"

#define DEVTABLE_TIER_UNKNOWN      0 /* no descriptor: what a lookup miss means */
#define DEVTABLE_TIER_SUPPORTED    1 /* hardware-verified */
#define DEVTABLE_TIER_EXPERIMENTAL 2 /* descriptor accepted, unverified */

#define DEVTABLE_MAX_IDS    8
#define DEVTABLE_MAX_QUIRKS 8

#define DEVTABLE_HAVE_LAYOUT      1u /* the five layout fields are set */
#define DEVTABLE_HAVE_MASK_STRIDE 2u /* mask_stride is set */
#define DEVTABLE_HAVE_PSC         4u /* psc_base, psc_cluster_stride, psc_clusters are set */

struct devtable_entry {
    const char *name, *soc, *board;
    u32 tier;
    u32 n_chip_ids;
    u32 chip_ids[DEVTABLE_MAX_IDS];
    u32 n_board_ids;
    u32 board_ids[DEVTABLE_MAX_IDS];
    u32 have;
    /* [layout]: the known-good early layout (ob_layout fallback) */
    u64 dram_base, dram_end, island_anchor, lifeline_log_base, dbg_base;
    /* [cpu] */
    u32 mask_stride;
    u64 psc_base, psc_cluster_stride;
    u32 psc_clusters;
    /* [quirks]: the names (log line) and the bit mask generated from devices/quirks.toml (build/quirk_ids.h) */
    u32 n_quirks;
    const char *quirks[DEVTABLE_MAX_QUIRKS];
    u32 quirk_mask;
};

/* Generated (build/devtable_data.c). */
extern const struct devtable_entry devtable_entries[];
extern const unsigned devtable_entries_n;

unsigned devtable_count(void);
const struct devtable_entry *devtable_at(unsigned i);
/* Exact (chip-id, board-id) match; NULL = unknown device. */
const struct devtable_entry *devtable_find(u32 chip_id, u32 board_id);
/* The first descriptor claiming chip_id, for SoC-level data read when only the chip is known (the generator guarantees descriptors that share a
 * chip-id carry identical [layout] and [cpu]); NULL = unknown SoC. */
const struct devtable_entry *devtable_find_chip(u32 chip_id);
/* Tier of (chip, board): DEVTABLE_TIER_UNKNOWN on a miss. */
u32 devtable_tier(u32 chip_id, u32 board_id);

#endif
