/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The debug hold's run-time switches, from the ob-hold NVRAM setting (ob_settings.h, `obset ob-hold <mode>,<arm>,<window ms>,<poll>`), so that the hold mode and its
 * inputs can be changed without a new install. A missing, absent or invalid setting leaves the build's defaults (OB_HOLD_PLAIN, OB_HPM_ARM, HOLD_CONNECT_MS, no poll).
 * Pure: the resolution is host-tested; dbg_hold.c applies it.
 */
#ifndef HOLD_CFG_H
#define HOLD_CFG_H

#include "ob_settings.h"
#include "types.h"

struct hold_cfg {
    u8 mode;       /* 0 VDM/KIS only, 1 plain USB only, 2 hybrid (see dbg_hold.c) */
    bool arm;      /* send UFPf 0x81 + KDP to hpm0 at the start of the hold (OB_HPM_ARM) */
    bool poll;     /* run the main loop's hpm poll (role fix, port trace) from the hold's idle hook */
    u32 win_ms;    /* gadget up -> first bus reset (HOLD_CONNECT_MS by default) */
    u8 src;        /* 0 build defaults, 1 the setting changed at least one field */
};

/* s may be NULL. A setting that is not OK (absent, bad, store error) changes nothing. Fields the setting leaves empty keep the defaults given (the build's OB_HOLD_PLAIN, OB_HPM_ARM, OB_HOLD_WIN_MS, OB_HOLD_POLL); a window default outside 500..60000 is 1500. */
struct hold_cfg hold_cfg_resolve(const struct ob_settings *s, u8 def_mode, bool def_arm, u32 def_win_ms, bool def_poll);

#endif
