/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Arms the debug mux of the M5's USB-C port controller hpm0 and watches the port (the pure half, with the sequence and the rules, is hpm_arm_core.h).
 *
 * The M1 sees the M5 either as a device that enumerates (our KIS debug device) or as a CC-only partner: the power-delivery identity is answered and no USB2
 * comes (profile B / UFP). The long stuck states are the second kind while OpenBoot keeps running. The arming is what macOS does before a debug host
 * connects (the "KDP " 4CC, with force-UFP before it); m1n1's sn201202x harness (hpm_debug.c before 9a058c1) had the pieces and no fixed sequence of its own.
 *
 *   hpm_arm_boot  once per boot, in dbg_hold_detect before the detector's gadget comes up and on the inherited (sideloaded) path too: opens hpm0, sends the
 *                 sequence, reads mode/status/data status back and prints `hpm: debug mux armed (mode=.. status=.. data_status=..)` or
 *                 `hpm: debug mux arm FAILED (<cmd> rc ..)`.
 *   hpm_arm_poll  every pass of the main loop: every HPM_POLL_MS reads status/data status/mode of hpm0 (reads only), prints `hpm: port changed (..)` on a change
 *                 and, when the port stays CC-only (a plug and no USB connection) for HPM_CC_SETTLE_MS, arms again once for that episode
 *                 (`hpm: port changed (..) -> re-armed`), with a gap and a cap per boot (hpm_arm_core.h). No fixed sleeps: the schedule is the main loop's.
 *   hpm_arm_show  the monitor's `hpm`: read only.
 */
#ifndef HPM_ARM_H
#define HPM_ARM_H

#include "types.h"

/* The run-time form of OB_HPM_ARM (the hold's ob-hold setting): true sends the arming sequence in hpm_arm_boot and on a CC-only re-arm. Call before hpm_arm_boot. */
void hpm_arm_set_enabled(bool on);
/* One read-only line (STATUS, DATA_STATUS, MODE, VDM mailbox 0x4d as hex), for the hold's diagnostics. Returns its length. */
int hpm_arm_snapshot(char *buf, size_t cap);
void hpm_arm_boot(void);
/* hpm0 was opened by hpm_arm_boot (its registers are read in the main loop): the on-demand hold's precondition (hold_ondemand.h). */
bool hpm_arm_is_open(void);
/* The EL2 tick's read-only watch of hpm0 reg 0x4d (hpm_tick_watch_step): true once a debugusb record was seen. At most one read per HPM_TICK_WATCH_MS, one reader at a time, nothing
 * written, false while the chip was not opened by hpm_arm_boot. Only for a boot with no debug core (el2_con_relay.c). */
bool hpm_arm_tick_watch(void);
/* Reads only (STATUS 0x1a, then the VDM mailbox 0x4d): true when the plug bit is set and 0x4d holds a "debugusb" record (hpm_debugusb_record). False when hpm0 did not open or a read
 * failed. For the hold detector, after hpm_arm_boot; no write, no 4CC. */
bool hpm_arm_debugusb_present(void);
void hpm_arm_poll(void);
/* An OS is about to be started: the role fix's step b (hpm_role_core.h) ends. When its SCfg left hpm0 disabled or sink-only, the original port configuration is sent now and
 * waited for (at most about 3.5 s; one `hpm: role: step b:` line). Nothing is sent otherwise. Same core as hpm_arm_poll. */
void hpm_arm_leave_hold(void);
/* `hpm`: hpm0's status, mode, data status, power state and the mailbox claim as they read now, the arm and watch counters, and the boot's reset-reason lines.
 * Main core, in its main loop. 0, or -1 when hpm0 could not be read (the text says why). */
int hpm_arm_show(char *buf, size_t max);
/* `hpm vdm`: read only, one line per register of the received-VDM path (0x4f as a 1-byte and a 9-byte read, 0x4d, 0x4e, 0x14, 0x03, 0x1a), the bytes as the SPMI
 * register read returns them plus the decode; a failed read prints its code and the next register is read. Never writes. Main core, in its main loop. */
int hpm_arm_vdm(char *buf, size_t max);

#endif
