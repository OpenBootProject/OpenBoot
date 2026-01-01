/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "devtable.h"

unsigned devtable_count(void)
{
    return devtable_entries_n;
}

const struct devtable_entry *devtable_at(unsigned i)
{
    return i < devtable_entries_n ? &devtable_entries[i] : NULL;
}

static int has_id(const u32 *v, u32 n, u32 id)
{
    for (u32 i = 0; i < n && i < DEVTABLE_MAX_IDS; i++)
        if (v[i] == id)
            return 1;
    return 0;
}

const struct devtable_entry *devtable_find(u32 chip_id, u32 board_id)
{
    for (unsigned i = 0; i < devtable_entries_n; i++) {
        const struct devtable_entry *e = &devtable_entries[i];

        if (has_id(e->chip_ids, e->n_chip_ids, chip_id) && has_id(e->board_ids, e->n_board_ids, board_id))
            return e;
    }
    return NULL;
}

const struct devtable_entry *devtable_find_chip(u32 chip_id)
{
    for (unsigned i = 0; i < devtable_entries_n; i++)
        if (has_id(devtable_entries[i].chip_ids, devtable_entries[i].n_chip_ids, chip_id))
            return &devtable_entries[i];
    return NULL;
}

u32 devtable_tier(u32 chip_id, u32 board_id)
{
    const struct devtable_entry *e = devtable_find(chip_id, board_id);

    return e ? e->tier : DEVTABLE_TIER_UNKNOWN;
}
