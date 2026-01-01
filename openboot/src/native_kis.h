/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The main core's side of the native KIS service (dbg/dbg_native.c): the events it posts to the debug core, the console lines it prints from the mailbox, the withdraw before a
 * launch. No-ops without NATIVE_KIS. */
#ifndef NATIVE_KIS_H
#define NATIVE_KIS_H

#include "dbg/dbg_config.h"
#include "dbg/native_kis_core.h"

#ifdef NATIVE_KIS
/* ev is one the debug core takes from the main core: NEV_BOOT_RECORD, NEV_RECORD or NEV_INHERITED. Nothing without a running debug core. */
void native_kis_post(enum native_ev ev);
/* `native: tadfu published ...`, `native: publish FAILED ...` and `native: tadfu withdrawn (handover|launch)` once each, when the debug core's mailbox fields say so. */
void native_kis_report(void);
/* Asks the debug core to withdraw the map and waits for its answer (bounded by the monitor's timeout). false: no answer, the map may still be live and the launch must be refused. */
bool native_kis_launch_withdraw(void);
#else
static inline void native_kis_post(enum native_ev ev) { (void)ev; }
static inline void native_kis_report(void) {}
static inline bool native_kis_launch_withdraw(void) { return true; }
#endif

#endif
