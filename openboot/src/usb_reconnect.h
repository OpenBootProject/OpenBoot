/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Asks the debug core to start its USB link over after a Type-C re-attach (rules: usb_reconnect_core.h). Main core only; the request goes through the mailbox
 * (usb_rc_*) and the debug core does the work (dwc3_reconnect), so the main core never touches the controller.
 */
#ifndef USB_RECONNECT_H
#define USB_RECONNECT_H

#include "hpm_arm_core.h"

/* hpm_arm_poll calls this at each change of hpm0's port (prev != cur). */
void usb_reconnect_port_changed(const struct hpm_port *prev, const struct hpm_port *cur);

/* hpm_arm_poll calls this at each new reading of hpm0's reg 0x4d with what hpm_vdm_step and hpm_vdm_tag said: a new debug-USB VDM asks for one reconnect. */
void usb_reconnect_vdm_seen(enum hpm_vdm_ev ev, const char *tag);

#endif
