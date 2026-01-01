/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* WLAN_UP=1 (test images only): the monitor-driven bring-up of apcie0 port 0, the Apple N1 "Centauri" Wi-Fi/BT module
 * (106b:1901/1902/1903). Runs on the main core from the debug mailbox, at the hold, before any guest.
 *
 *   wlan up [n]   the bounded engine apcie_bringup_run, stages 0..n (default and max 3): gP13 read, PMGR, controller
 *                 and PHY rows, module power (the gP13 WRITE_KEY 0x00800001 and its 100 ms)
 *   wlan port     the macOS port order after module power: _resetPortHardware rows, port tunables, port enable, root
 *                 port PERST, READY, the root-port (bridge config) tunables and speed, the refclk buffer, the endpoint
 *                 PERST# pin, LTSSM start, the link wait
 *   wlan cfg      bus numbers on the root port, then the IDs, class, BARs and link words of 01:00.0-2
 *   wlan rom      memory window on the root port, BAR0 of 01:00.0 (106b:1900, the module's boot ROM), then the read-only ACIPC ROM-stage
 *                 registers of AirshipDK's t2026-CentauriControl.plist: exec_stage, chip_info, ecid, boot nonce, image response
 *   wlan boot <len> the ROM-stage image send: the ftab+manifest blob of <len> bytes pushed into the sideload window, an identity DART table
 *                 over that window on stream 1 of dart-apcie0, RID2SID, bus master, boot flags, host platform id, the image table,
 *                 the doorbell, then image_response and exec_stage
 *   wlan fn <n> [m] [params] a function of the booted module (2 = Bluetooth): its BAR0, DART stream, RID2SID slot and MSI.
 *                 m = 1 also starts its ACIPC main stage; m = 2 also opens every ring of the Bluetooth function (m = 3: hci-rx and
 *                 hci-tx only); m | 0x100: without the memswap hand-over.
 *                 m = 0x10000 | plen << 24 | opcode: that HCI command with plen (0..63) parameter bytes, the little-endian bytes
 *                 of params (repeated past 8), and the events up to its Command Complete. The controller needs the vendor
 *                 command 0xff0b with sixteen 0xff bytes before its radio is used (run wlan2-i7); 0xfc06 with no params sets the
 *                 ADT's Bluetooth address.
 *                 m = 0x20000 | ms: watch hci-rx, count LE advertising reports.
 *                 m = 0x30000 [from]: what the function left behind: ring tails, its config words, the DART error words, and the
 *                 debug-rx elements from index <from> on (the firmware's trace ring).
 *                 The memswap hand-over (the function's region of the secondary memory copied to a working copy, its address
 *                 and length in the function's config 0xf88/0xf8c/0xf90) is done by `wlan boot` when the os stage shows
 *                 (`wlan boot <len> 1`: not there, then before the main-stage start instead)
 *   wlan stat <off> [len] host RAM only: the sideload window at <off>: non-zero words, 0x40 bytes at the start and at the first one
 *   wlan log [k]  chunk k of the text of every command so far (the reply carries only a command's tail)
 *
 * Shim reason: none, this is a probe. The exit path is the passthrough of the trained port to the guest. */
#ifndef WLAN_UP_H
#define WLAN_UP_H

#include "types.h"

enum { WLAN_SUB_UP, WLAN_SUB_PORT, WLAN_SUB_CFG, WLAN_SUB_LOG, WLAN_SUB_ROM, WLAN_SUB_BOOT, WLAN_SUB_STAT, WLAN_SUB_REENUM, WLAN_SUB_FN };

int wlan_up_cmd(u32 sub, u64 arg, bool has_arg, u64 arg2, u64 arg3, char *text, u32 cap);

#endif
