/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Portions derived from m1n1, MIT, see openboot/LICENSE.MIT */

#ifndef __WDT_H__
#define __WDT_H__

#include "wdt_recipe.h"

void wdt_disable(void);
void wdt_recheck(void);
void wdt_reboot(void);
void wdt_report_arm_request(void); /* OB_WDT_ARM=1: reports the banks' state; arms nothing (the recipe is unknown) */

/*
 * Any vCPU's EL2 tick (el2_work_tick, tick-hosted images): once per second a still-armed v3 watchdog is disarmed again (the debug core's wdt_check does this in a
 * debug boot; a dark boot had no one, wdt_recheck looks once). Reads and writes only the WDT banks wdt_disable found: no print, no wait, no allocation. Each re-disarm
 * counts in the mailbox word wdt_redisarm_tick. Does nothing before wdt_disable found a v3 watchdog.
 */
void wdt_tick_check(u64 now_ms);

/*
 * Reads /arm-io/wdt: wdt-version (0 if absent), reg[0] always, reg[2] from version 2, reg[3] and
 * interrupts[0] (the IRQ of source 0, observation) from version 3. Returns -1 after printing why when one
 * of them is missing; the banks found before that stay in *b.
 */
int wdt_get_banks(struct wdt_banks *b, u32 *version, u32 *irq);

#endif
