/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Debug-mode gate (spec 5.10, DC-15). Everything that depends on whether the USB debug core owns
 * a CPU and USB0 reads dbg_mode; dbg_mode_select() is the only place that decides it.
 */

#ifndef DBG_MODE_H
#define DBG_MODE_H

#include "hold_decide.h"

enum dbg_mode { DBG_MODE_OFF, DBG_MODE_ON };

/* Returns ON today. Call once, before smp_init(). */
enum dbg_mode dbg_mode_select(void);

/* Written once by dbg_mode_select, read-only afterwards. OFF until then. */
extern enum dbg_mode dbg_mode;

/* DC-3: the debug core is the last of ncpus nodes. -1 if that is the boot CPU or ncpus < 2. */
int dbg_pick_cpu(int ncpus, int boot_idx);

/* Whether this boot keeps its reserved core as the debug core, decided by the hold verdict (all-cores plan T3): DEBUG and HELD (a host is, or may be, listening)
 * keep it; DARK (nobody listens: the maintainer's unattended boot) hands it to the guest. keep (the DBG_CORE=keep build) forces it in every boot. */
bool dbg_core_wanted(enum hold_verdict v, bool keep);

#endif
