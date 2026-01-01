/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Portions derived from m1n1, MIT, see openboot/LICENSE.MIT */

#ifndef USB_H
#define USB_H

#include "types.h"

#define USB_PORT_COUNT 8

// length of the format string is is used as buffer size
// limits the USB instance numbers to reasonable 2 digits
#define FMT_ATC_PATH         "/arm-io/atc-phy%u"
#define FMT_DRD_PATH         "/arm-io/usb-drd%u"
#define FMT_DART_PATH        "/arm-io/dart-usb%u"
#define FMT_DART_MAPPER_PATH "/arm-io/dart-usb%u/mapper-usb%u"

struct usb_drd_regs {
    uintptr_t drd_regs;
    uintptr_t drd_regs_unk3;
    uintptr_t atc;
};

void usb_init(void);
/* OB_HOLD=1 builds only (the hold module, dbg_hold.c): the m1n1 proxy's CDC gadget on usb-drd0 as the USB0 iodev. true when it is up. */
bool usb_iodev_init(void);
int usb_iodev_diag(char *buf, size_t cap); /* one read-only line: atc-phy USB2 regs, pipe handler regs, dwc3 run state and event counters */
bool usb_iodev_dtr(void); /* the host opened the gadget's CDC port (DTR): the OBLink handshake */
u32 usb_iodev_bus_resets(void); /* USB bus resets the gadget has seen since usb_iodev_init */
void usb_iodev_shutdown(void);
int usb_drd_get_regs(u32 idx, struct usb_drd_regs *regs);
int usb_phy_bringup(u32 idx);

#endif
