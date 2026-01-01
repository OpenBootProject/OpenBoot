/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The USB2 PHY bring-up of one atc-phy block, as a pure sequence: no MMIO of its own, the caller's writer does every store. usb_phy_bringup (the pre-boot
 * bring-up, usb.c) and the EL2 PHY kick (el2_usbpt_kick.c) both run it, so they cannot drift apart. It touches the five writes below and nothing else:
 * no dwc3 core, DART, xHCI, port controller, PMGR or clock register, and no pipe handler. */

#ifndef USB_PHY2_H
#define USB_PHY2_H

#include "types.h"

/* offsets inside the atc-phy block (reg[0]) */
#define USB2PHY_OFF_USBCTL 0x00
#define USB2PHY_OFF_CTL 0x04
#define USB2PHY_OFF_SIG 0x08
#define USB2PHY_OFF_MISCTUNE 0x1c

#define USB2PHY_SEQ_SIG 0x01c1000fu /* VBUS detect and valid forced, host mode, the rest as the vendor stack */
#define USB2PHY_SEQ_CTL_RESET 3u    /* RESET | PORT_RESET */
#define USB2PHY_SEQ_CTL_PORT 2u     /* RESET released */
#define USB2PHY_SEQ_CTL_RUN 0u      /* PORT_RESET released */
#define USB2PHY_SEQ_MISCTUNE 0x008c0813u
#define USB2PHY_SEQ_USBCTL_RUN 2u
#define USB2PHY_SEQ_WRITES 6u

typedef void (*usb_phy2_wr)(void *ctx, u32 off, u32 val);

/* Six writes, in this order, no delay between them: SIG, CTL 3, CTL 2, CTL 0, MISCTUNE, USBCTL. */
void usb_phy2_sequence(usb_phy2_wr wr, void *ctx);

#endif
