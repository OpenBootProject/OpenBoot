/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "dbg/dbg_mode.h"

enum dbg_mode dbg_mode = DBG_MODE_OFF;

enum dbg_mode dbg_mode_select(void)
{
    dbg_mode = DBG_MODE_ON;
    return dbg_mode;
}

bool dbg_core_wanted(enum hold_verdict v, bool keep)
{
    return keep || v != HOLD_DARK;
}

int dbg_pick_cpu(int ncpus, int boot_idx)
{
    if (ncpus < 2 || ncpus - 1 == boot_idx)
        return -1;
    return ncpus - 1;
}
