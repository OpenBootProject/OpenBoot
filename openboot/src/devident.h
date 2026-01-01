/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The device identity of this boot: the descriptor matched by (chip-id, board-id), its tier and its quirk mask. Initialised once, right after
 * get_device_info reads the ids (startup.c); shared by the quirk queries (sub-project 3-2) and the analysis mode (3-3). Quirks are queried, not
 * applied from one place: the workarounds sit at different boot stages. Scope of a quirk is the exact (chip, board) pair. The quirk bits are
 * generated into build/quirk_ids.h from devices/quirks.toml. */
#ifndef DEVIDENT_H
#define DEVIDENT_H

#include "types.h"
#include "devtable.h"

struct dev_identity {
    const struct devtable_entry *entry; /* NULL = unknown device (no descriptor) */
    u32 tier;                           /* DEVTABLE_TIER_* */
    u32 quirk_mask;                     /* 0 for an unknown device */
    u32 chip_id, board_id;
};

/* Looks up (chip_id, board_id), fills the static identity and prints one console line "quirks: <names or none>". ~0 ids give entry NULL.
 * The mask is written before init_cpu (startup.c), so readers with the MMU off see it; if the call ever moves later it needs the publish()
 * treatment of ob_layout.c. */
void devident_init(u32 chip_id, u32 board_id);

/* The identity. A call before devident_init is a firmware panic (a workaround silently skipped is the dangerous direction on the M5). */
const struct dev_identity *devident(void);

static inline bool quirk_on(u32 quirk_bit)
{
    return (devident()->quirk_mask & quirk_bit) != 0;
}

/* The text of the console line (without newline); pure, for the tests. */
void devident_quirks_line(const struct dev_identity *id, char *buf, u32 size);

#ifdef DEVIDENT_HOST
u32 devident_trap_count(void);
void devident_test_reset(void);
#endif

#endif
