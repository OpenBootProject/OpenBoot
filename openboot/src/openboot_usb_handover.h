/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef OPENBOOT_USB_HANDOVER_H
#define OPENBOOT_USB_HANDOVER_H

#include <stdint.h>

/* Before the jump to UEFI: leaves usb-drd<drd> the way XhciDxe expects it, a halted xHCI in host role with the DART
 * stream of the host stack cleared, and the port's tick stops for good. Returns 0 or one of: */
#define OPENBOOT_USB_HANDOVER_NO_PORT (-1) /* not a host port (usb-drd0, the debug port, never is one) */
#define OPENBOOT_USB_HANDOVER_HALT (-2)    /* the xHCI did not report HCHalted within 100 ms */
#define OPENBOOT_USB_HANDOVER_DART (-3)    /* the DART TLB flush did not finish */
#define OPENBOOT_USB_HANDOVER_POWER (-4)   /* host role of a port that never ran: power_d0 failed */
#define OPENBOOT_USB_HANDOVER_NOT_UP (-5)  /* a guarded port whose bring-up is not through: left untouched */

/* Before the jump to a new OpenBoot image (`sideload image`): halts every host xHCI this stack runs and clears its DART stream (their memory is in the
 * image about to be overwritten); ports that never ran are untouched. The count halted, or the first OPENBOOT_USB_HANDOVER_* failure. */
int usb_raw_quiesce_all(void);

/* In openboot_usb_raw.c, kept out of openboot_usb_manager.h: that one pulls efi.h, which clashes with
 * OpenBootHandoff.h in uefi_launch.c. */
int usb_raw_prepare_for_uefi(uint32_t drd);

/* The mounted boot volume of the first port whose boot media is ready, NULL when none is (the RAM media loader reads \OBMEDIA\ from it). */
struct openboot_uefi_volume;
struct openboot_uefi_volume *usb_raw_boot_volume(void);
/* The same for the port usb-drd<drd> alone, NULL when that port has no ready boot media (the USBPT probe measures one port at a time). */
struct openboot_uefi_volume *usb_raw_port_volume(uint32_t drd);

/* The SCSI commands that stick has been sent since it came up (0 when no boot media is ready): the load reports how many it took. */
uint32_t usb_raw_boot_commands(void);

#endif
