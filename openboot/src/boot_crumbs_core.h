/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The pure half of boot_crumbs.c: the reset-reason breadcrumbs OpenBoot prints at boot, read only. The M5 Pro keeps no "reset cause" register the AP can
 * read without a side effect (the PMU's fault bitmap, info-fault_shadow, clears on read and belongs to the OS), so the line is what iBoot leaves:
 *   - the primary PMU's scratchpad (info-leg_scrpad, 0xf800 on the M5 Pro), 16 bytes. After the PMU kext :
 *     +1 boot stage, +2 the boot-error counter (iBoot raises it on an abnormal reset: m1n1's reset_panic_counter; OpenBoot clears it once the hold is up),
 *     +3 boot error stage, +0xf boot state. The names of +1, +3 and +0xf are inferred; +2 is proven. All 16 bytes are printed as they are.
 *   - iBoot's boot breadcrumbs, /chosen breadcrumbs-stage-one and breadcrumbs-stage-two: the stages iBoot went through, as text.
 * A boot that follows a crash, a watchdog reset or a recoveryOS fallback differs in these from a clean power-on.
 */
#ifndef BOOT_CRUMBS_CORE_H
#define BOOT_CRUMBS_CORE_H

#include "stdbool.h"
#include "types.h"

#define CRUMB_SCRATCH_LEN 16

struct crumb_pmu {
    bool ok; /* the bytes were read */
    u32 sid, scrpad;
    u8 b[CRUMB_SCRATCH_LEN];
    char why[96]; /* when !ok */
};

/* `reset: pmu 0xe scratch 0xf800: <16 bytes> (boot_stage=.. error_count=.. error_stage=.. boot_state=..)`, or `reset: pmu scratchpad not read: <why>`. */
int crumb_fmt_pmu(char *buf, size_t n, const struct crumb_pmu *p);

#define CRUMB_SHOW_MAX 160 /* characters of a breadcrumb string that reach the console */

/* `reset: iboot breadcrumbs <which> (<len> B): <text>`; a string longer than CRUMB_SHOW_MAX is cut with "..." at its end, or with "..." in front and its
 * last CRUMB_SHOW_MAX characters when tail is set. Bytes that are not printable ASCII print as dots. prop NULL: not in /chosen; len 0 or an empty string: empty. */
int crumb_fmt_iboot(char *buf, size_t n, const char *which, const char *prop, u32 len, bool tail);

#endif
