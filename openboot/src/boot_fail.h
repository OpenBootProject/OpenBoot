/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* What a failed boot does next (design C, policy P0): the failure codes and the pure rule. The device side (print, panel, restart) is
 * boot_fail_report in el2_fail_panel.c. */

#ifndef BOOT_FAIL_H
#define BOOT_FAIL_H

#include "hold_decide.h"
#include "types.h"

enum { BOOT_E1_NO_TARGET = 1, BOOT_E2_NVME_DOWN, BOOT_E3_NOTHING_STARTED, BOOT_E4_FATAL_EARLY, BOOT_E5_FATAL_LATE, BOOT_E6_FD_BAD };
/* Code 7 is retired: OpenBoot cannot observe whether macOS came up, so it never counts macOS starts (the macOS default boots macOS on every power-on; Space at
 * power-on is the way out, docs-src/boot/menu-and-settings.md). ob-lastfail counts E2, E3 and E4 only. */

/* A developer boot (the firmware had no boot record) ended: the menu returned or a loader exited. Never restarted and never counted (a reset would only repeat the same
 * boot): the report reaches the log or the panel and the vCPU parks. */
#define BOOT_E8_NO_RECORD 8

/* The reasons the firmware sends with HVC OPENBOOT_HVC_FID_BOOT_FAIL in x1 (OPENBOOT_BOOT_FAIL_* in OpenBootHandoff.h; test_boot_fail checks the two sides agree). */
#define BOOT_FW_NOTHING_STARTED 3
#define BOOT_FW_LOADER_RETURNED 4
#define BOOT_FW_NO_RECORD 5

/* pure. The failure and its text for a firmware report; false for a reason that is not one of the above (the caller counts it as an unknown HVC). */
bool boot_fail_from_firmware(u64 hvc_code, u8 *code, const char **text);

enum fail_next { FAIL_MENU, FAIL_RESTART, FAIL_STAY };

#define FAIL_PANEL_MS 10000u

/* pure. launched = the firmware was entered in this boot. Not DARK: a developer is attached, so a launched boot stays parked and an unlaunched one
 * goes to the menu. `hold` is the verdict taken once at power-on (hold_verdict): a cable pulled or plugged later does not change the outcome, so
 * a boot that must restart has to start with no cable. DARK: E1, E6 menu; E2 restart; E3 restart (before the launch: menu from the second failure in a row; after it there is no menu, so it restarts, is counted, and
 * boot_policy ends the unattended boots in the menu at BOOT_FAILS_TO_MENU); E4, E5 restart. */
enum fail_next boot_fail_next(u8 code, enum hold_verdict hold, bool launched, u8 fails);

/* pure. "Windows is up": the guest's vector base is a kernel address and all but one of its `total` CPUs are on. */
bool boot_fail_kernel_up(u64 vbar, u32 cpus_on, u32 total);

/* device (el2_fail_panel.c). Prints `boot: FAIL E<n> <text>`, then by boot_fail_next: MENU shows the code in the menu log and returns (the only
 * return); RESTART draws the panel, counts FAIL_PANEL_MS down and resets through the WDT; STAY draws the panel and parks this core for good. */
void boot_fail_report(u8 code, const char *text);

/* pure. The ob-lastfail value after a failed boot of `code` with `fails` consecutive failures before it ("E4:2"; saturates at 15), or false when this
 * failure is not counted (E1 and E6 stop in the menu at once, E5 never leads to the menu) or the value does not fit cap. */
bool boot_fail_next_count(u8 code, u8 fails, char *val, u32 cap);

/* pure. true: delete ob-lastfail on this SYSTEM_RESET / SYSTEM_OFF: Windows was up for 60 s and a failure is counted. A boot with no failure behind it
 * writes nothing. */
bool boot_fail_clear_on_reset(bool kernel_up_60s, u8 fails);

/* device (el2_fail_panel.c): Windows called SYSTEM_RESET / SYSTEM_OFF; kernel_up_60s: it was up for 60 s. Deletes ob-lastfail when a failure is counted
 * (boot_fail_clear_on_reset); nothing for a boot that reads no settings or has no count. */
void boot_fail_clear_lastfail(bool kernel_up_60s);

/* device (el2_guest.c): the guest's vector base is in kernel space and all but one of its CPUs are on. */
bool el2_guest_kernel_up(void);

/* Where the display scans now: the zero-copy buffer after the DCP swap, the converted shadow once the firmware runs, else iBoot's framebuffer.
 * white/black are the pixel words of the surface's format. stride is in pixels. false: no surface is known. (uefi_launch.c) */
struct fail_surface {
    u64 base;
    u32 stride, width, height;
    u32 white, black;
};
bool uefi_fail_surface(struct fail_surface *s);

/* device (el2_fail_panel.c): Windows called SYSTEM_OFF. Draws the shut-down panel, parks this core, never restarts (O11); noreturn. */
void el2_shutdown_panel_park(void) __attribute__((noreturn));

/* uefi_launch.c: the firmware was entered in this boot */
bool uefi_firmware_entered(void);

#endif
