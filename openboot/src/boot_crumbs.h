/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The reset-reason breadcrumbs of a boot, read only (boot_crumbs_core.h says what they are). */
#ifndef BOOT_CRUMBS_H
#define BOOT_CRUMBS_H

#include "stdbool.h"
#include "types.h"

/* Main core, after pmgr_init and before the hold: reads the primary PMU's scratchpad over SPMI and iBoot's breadcrumbs from /chosen, prints three `reset:` lines
 * and keeps them for boot_crumbs_text. Nothing is written. */
void boot_crumbs_print(void);
/* The PMU bytes of the crumb as boot_crumbs_print read them (the deaf-boot trace repeats them, hpm_arm.c): false when the scratchpad was not read. */
bool boot_crumbs_pmu(u8 *boot_stage, u8 *error_count, u8 *error_stage);
/* The three lines again (the `hpm` monitor command prints them), at most max bytes. */
int boot_crumbs_text(char *buf, size_t max);

#endif
