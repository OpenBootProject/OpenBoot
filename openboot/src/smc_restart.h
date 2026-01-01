/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The platform restart of the EL2 (smc_restart_core.h has the sequence and the reason): PMU boot_stage := 0, SMC key MBSE := 'rest' then 'phra', and the SoC
 * watchdog's forced expiry as the fallback after one second. Used by the guest's PSCI SYSTEM_RESET (psci_plat.c) and by the monitor's `reboot` (the debug core
 * posts the guard request CPUPERF_GREQ_RESTART, cpuperf_greq.h; its own watchdog write is the net under it).
 *
 * SMC_RESTART=1 is the default of a CPUPERF_FANS=1 image (the SMC session and the engine are there); SMC_RESTART=0 builds the old restart: flush the console, then the
 * watchdog, and nothing in the image writes an SMC key beyond the fan controller's and the WLAN client's. PSCI SYSTEM_OFF is not changed (it parks on its panel).
 */
#ifndef SMC_RESTART_H
#define SMC_RESTART_H

#include "dbg/dbg_config.h"
#include "utils.h"

#ifdef SMC_RESTART
/* Takes the engine from the guard's host (the tick lock, bounded), runs the sequence, never returns. For a vCPU's PSCI call and every other caller that is
 * not the guard's host. */
void platform_restart(void) __attribute__((noreturn));
/* The same, for the guard's host itself, which already has the engine (cpuperf_greq_serve, inside cpuperf_svc_poll): no lock is taken. */
void platform_restart_hosted(void) __attribute__((noreturn));
#else
static inline void platform_restart(void) __attribute__((noreturn));
static inline void platform_restart(void)
{
    flush_and_reboot();
}
#endif

#endif
