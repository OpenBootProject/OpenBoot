/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The boot-menu entry "Restart into macOS" (docs/boot-macos.md, phase 3). ui_boot_hook() (uefi_launch.c) calls
 * this for the macOS entry kind (OBS_MACOS, ob_menu.h). It does what the monitor command `altboot` does, with the plan's own token, and then
 * reboots through the WDT so that iBoot boots macOS once. Every outcome is a ui_log line; the return value is
 * 0 (handled) in every case.
 */

#ifndef BOOTMAC_UI_H
#define BOOTMAC_UI_H

int bootmac_ui_restart(void);

#endif
