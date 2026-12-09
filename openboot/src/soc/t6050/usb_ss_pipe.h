/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* usb_ss_pipe.h: the usb-drd pipehandler switch between the dummy PIPE and the direct USB3 PIPE of a Type-C port (USB_SS_DIRECT=1 builds).
 *
 * Source of every value and of the order: observed behaviour of the reference system (macOS setUSB3Mode, hot form with the controller
 * running, target "USB3 direct"; the PIPE BIST override of the ATC PHY driver around it). Names and values are facts, no code is copied.
 * Field layout of PHY_MUX_SELECT on this SoC: PIPE_MODE [1:0], PIPE_CLK_EN [6:4]. The Asahi values of the older SoCs
 * (USB3 0x08, USB4 0x11, DUMMY 0x22) are a different layout and are not used here.
 *
 * One-shot bring-up step: every wait is a bounded poll through ops->poll32. A poll timeout is recorded in the result and the
 * sequence goes on, as the reference does (it only logs them). Nothing is left running.
 */
#ifndef USB_SS_PIPE_H
#define USB_SS_PIPE_H

#include "../../tbcore/tbcore_ops.h"

#ifdef __cplusplus
extern "C" {
#endif

/* PHY_MUX_SELECT encodings: PIPE_MODE | PIPE_CLK_EN */
#define USB_SS_PIPE_MUX_USB3 0x10u  /* mode 0, clock 1: the ATC PHY in USB3 mode */
#define USB_SS_PIPE_MUX_USB4 0x21u  /* mode 1, clock 2: the USB4 tunnel PIPE */
#define USB_SS_PIPE_MUX_DUMMY 0x42u /* mode 2, clock 4: the dummy PIPE (no PHY behind the USB3 port) */

/* pipehandler (usb-drdN reg[3]) offsets */
#define USB_SS_PH_OVERRIDE 0x00u     /* bit0 RXVALID override enable, bit2 RXDETECT override enable */
#define USB_SS_PH_OVERRIDE_VAL 0x04u /* bits 3:1 RXDETECT values */
#define USB_SS_PH_MUX 0x0cu
#define USB_SS_PH_LOCK_REQ 0x10u
#define USB_SS_PH_LOCK_ACK 0x14u
#define USB_SS_PH_AON 0x1cu          /* bit0 controller out of reset */
#define USB_SS_PH_NONSEL 0x20u       /* NON_SELECTED_OVERRIDE: NPD [3:0], NATIVE_RESET bit 12 */
/* usb-drdN reg[1] */
#define USB_SS_CFG_PIPE_READY 0x28u  /* bit 30 USB31DRD_PIPE_PHY_READY */

struct usb_ss_pipe {
	const struct tb_ops *ops;
	uint64_t ph;   /* pipehandler base (usb-drdN reg[3]) */
	uint64_t cfg;  /* usb-drdN reg[1]: PIPE_PHY_READY */
	uint64_t bist; /* atc-phyN row 35 (ACIOPHY_BIST_BLK); 0 = the BIST override is left out */
};

struct usb_ss_pipe_res {
	uint32_t ack_pre;  /* LOCK_ACK at entry */
	uint32_t ack_lock; /* LOCK_ACK after the lock request */
	uint32_t ns;       /* NON_SELECTED after its poll (USB3) or write (dummy) */
	uint32_t mux;      /* PHY_MUX_SELECT at the end */
	uint32_t cfg28;    /* cfg +0x28 at the end */
	uint8_t lock_to, ns_to, unlock_to; /* 1 = that poll ran into its ceiling */
	uint8_t bist_to;   /* number of BIST polls that ran into their ceiling (0..3) */
	uint8_t ready;     /* PIPE_PHY_READY seen (USB3 only) */
};

/* Dummy -> USB3 (hot form; the controller must run: AON bit0 set, else TB_ERR_INVAL and nothing is written).
 * TB_OK when PIPE_PHY_READY rose, TB_ERR_TIMEOUT when it did not (the switch itself was done). */
int usb_ss_pipe_to_usb3(const struct usb_ss_pipe *p, struct usb_ss_pipe_res *r);

/* Back to the dummy PIPE (the exit path): lock, mux 0x42, unlock, NON_SELECTED = NPD 2 | NATIVE_RESET. Same AON precondition. */
int usb_ss_pipe_to_dummy(const struct usb_ss_pipe *p, struct usb_ss_pipe_res *r);

#ifdef __cplusplus
}
#endif

#endif /* USB_SS_PIPE_H */
