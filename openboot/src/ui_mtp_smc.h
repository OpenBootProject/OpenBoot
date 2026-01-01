/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* One-way hand-over of the trackpad path's SMC session to cpuperf (design.md section 21.3 items 1-2 and 7; plan task BS-3).
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a
 * native Windows driver.
 *
 * Both functions exist only in SMC_INIT_PROBE images (ui_mtp_probe.c defines them inside #ifdef SMC_INIT_PROBE). Only
 * ui_mtp_probe.c and smc.c include this header, both under SMC_INIT_PROBE (tests/dbg_host/check_smc_session.sh O2). ui_mtp.h is
 * not touched on purpose: ui_mtp_core.c and the ui_host tests include it and must not see build/dbg_cfg.h. */
#ifndef UI_MTP_SMC_H
#define UI_MTP_SMC_H

#include "smc_session.h"
#include "types.h"

struct smc_afe_snap;
bool ui_mtp_smc_peek(struct smc_afe_snap *out); /* copy of the AFE session state; false only for out == NULL; no side effect */
bool ui_mtp_smc_claim(void);                    /* one-way: true once, when g_af is AF_DONE or AF_OFF; closes the AFE SMC paths */

#endif
