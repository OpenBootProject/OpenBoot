/* SPDX-License-Identifier: (GPL-2.0-or-later OR BSD-2-Clause-Patent) */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef EDK2_USBPT_H_
#define EDK2_USBPT_H_

#include "edk2_handoff.h"

/*
 * The Kind 1 (MTP) passthrough record for obhid: one OPENBOOT_EXT_USBPT record per window (OpenBootHandoff.h "Kind 1"). One device is
 * exactly two records, Port 0 = the mailbox window and Port 1 = the DockChannel data window. Every byte of *r is written (Header.Type 15,
 * Size 64, Version 1, Kind 1, Cca 0, Hid OPENBOOT_USBPT_HID_OBHD0001, Reserved 0). Intid and flags belong to the Port 0 record; the
 * caller passes 0 for both with Port 1.
 */
void edk2_usbpt_mtp_fill(OPENBOOT_USBPT_EXTENSION *r, UINT32 port, UINT64 base, UINT64 size, UINT32 intid, UINT32 flags);

/*
 * The Port 0 record's Flags: KBD_READY when the keyboard was ready at the end of the EL2 settle, TP_LOADED when the settle's trackpad
 * firmware load verdict is OK (the caller passes mtfw_tp_loaded_flag(load), see el2_obhid_mtp_flags), DEBUG_LINK when the launch
 * carries the debug handoff. Any nonzero input sets its one bit.
 */
UINT32 edk2_usbpt_mtp_flags(UINT32 kbd_ready, UINT32 tp_loaded, bool debug_link);

#endif
