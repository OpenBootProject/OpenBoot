/* SPDX-License-Identifier: GPL-2.0-or-later
 * SPDX-FileCopyrightText: 2026 Sasha Kot
 *
 * Analysis mode for an unknown device: walk an ADT, match the nodes below /arm-io to the known components (devcomp.h)
 * by `compatible`, and report green / yellow / red. Pure and zero MMIO: it reads only the ADT bytes it is given. The
 * walker validates every offset against adt_size itself (it does not use the adt_* accessors), so a truncated or hostile
 * file cannot make it read past the end; on the host and in the firmware it is the same code. No heap, no printf, no
 * globals. "Green" means a driver exists for the compatible, not that the block is powered or works: the ADT has no
 * `status` property. */
#ifndef DEVANALYZE_H
#define DEVANALYZE_H

#include "devtable.h"
#include "types.h"

#define DA_OK       0
#define DA_E_FORMAT (-1) /* bad header, truncated, or an offset past the end */
#define DA_E_ARG    (-2)

#define DA_MAX_ROWS 128

struct da_row {
    u8 colour; /* DC_GREEN, DC_YELLOW, DC_RED */
    u8 needed; /* the matched or missing component is `needed` */
    char path[64];
    char compat[40]; /* the first entry of the node's compatible; empty for a missing needed component */
    const char *component; /* the component name, NULL for an unknown node */
};

struct da_report {
    u32 chip_id, board_id;
    bool ids_valid;
    const struct devtable_entry *closest; /* NULL when no descriptor claims the chip-id */
    u32 n_green, n_yellow, n_red; /* every classified node, including dropped rows */
    u32 n_rows, n_dropped;
    struct da_row rows[DA_MAX_ROWS];
    bool needed_ok; /* every `needed` component has a node (green or yellow) */
    u64 missing;    /* bit k: devcomp_table[k] is needed and has no node */
};

int da_analyze(const void *adt, u32 adt_size, struct da_report *out);

/* The descriptor that claims chip_id (the first one in table order), else NULL. board_id is not used: an exact
 * (chip-id, board-id) match would not be an unknown device. */
const struct devtable_entry *da_closest(u32 chip_id, u32 board_id);

/* The report text for the screen and the console, fixed layout:
 *   DEVICE UNKNOWN chip-id=0x%x board-id=0x%x
 *   closest: <descriptor name> | closest: none
 *   known N, version-mismatch N, no driver N (dropped N)
 *   Y <path> <component> <compat>        one line per yellow row
 *   R <path> <compat>                    one line per red row (R <path> needed:<component> for a missing one)
 *   needed blocks: OK | needed blocks: MISSING <names>
 *   "known" means a driver exists for this compatible, not that the block is powered or works
 * Returns the bytes written; the buffer is always NUL-terminated and never overrun (n == 0 writes nothing). */
u32 da_format_report(const struct da_report *r, char *buf, u32 n);

/* A DRAFT device.toml for schema v1 (docs/device-config/schema.md): [device] with the observed ids and the closest
 * descriptor's soc, tier experimental, an empty [quirks] names list with the closest descriptor's quirks as `# try:`
 * comments, the carveout map and the yellow and red blocks as comments. No [layout] and no [cpu]: a layout derived from
 * the ADT of the machine it describes is circular. Same return and termination rules as da_format_report. */
u32 da_write_draft(const struct da_report *r, const void *adt, u32 adt_size, char *buf, u32 n);

#endif
