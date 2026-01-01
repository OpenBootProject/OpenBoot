/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef VXHCI_REGS_H
#define VXHCI_REGS_H

// The EL2-emulated xHCI: window and register constants. Includes only types.h so the host tests and the guest-facing
// producer can use it. The window sits above DRAM next to the vGIC window (0x1F000000000) and faults to EL2.

#include "types.h"

#define VXHCI_BASE  0x1F001000000ULL
#define VXHCI_SIZE  0x10000ULL
#define VXHCI_INTID 96 // level SPI
#define VX_GICD_ISENABLER 0x100 // the vGIC distributor's set-enable bank, watched for the INTID above

// The register map the model serves (xHCI 1.1 sections 5.3-5.6, 7.1, 7.2): two ports, two slots, one interrupter.
#define VX_CAPLENGTH    0x20
#define VX_CAP_HDR      0x00 // CAPLENGTH 0x20, HCIVERSION 0x0110
#define VX_HCSPARAMS1   0x04
#define VX_HCSPARAMS2   0x08
#define VX_HCSPARAMS3   0x0C
#define VX_HCCPARAMS1   0x10
#define VX_DBOFF        0x14
#define VX_RTSOFF       0x18
#define VX_HCCPARAMS2   0x1C

#define VX_USBCMD       0x20
#define VX_USBSTS       0x24
#define VX_PAGESIZE     0x28
#define VX_DNCTRL       0x34
#define VX_CRCR         0x38 // 0x3C is its high half
#define VX_DCBAAP       0x50 // 0x54
#define VX_CONFIG       0x58
#define VX_PORTSC       0x420 // port n (1..VX_PORTS) at + 0x10 * (n - 1): PORTSC, PORTPMSC, PORTLI, PORTHLPMC
#define VX_PORT_STRIDE  0x10
#define VX_PORTS        2 // port 1: the B2 keyboard (full speed); port 2: vMSC, high speed, only when OBMEDIA loaded media
#define VX_SLOTS        2
#define VX_PORTPMSC     0x424
#define VX_PORTLI       0x428
#define VX_PORTHLPMC    0x42C

#define VX_MFINDEX      0x2000
#define VX_IMAN         0x2020
#define VX_IMOD         0x2024
#define VX_ERSTSZ       0x2028
#define VX_ERSTBA       0x2030 // 0x2034
#define VX_ERDP         0x2038 // 0x203C

#define VX_DB0          0x3000
#define VX_DB1          0x3004
#define VX_DB2          0x3008

#define VX_USBLEGSUP    0x8000
#define VX_USBLEGCTLSTS 0x8004
#define VX_XPROTO0      0x8010 // Supported Protocol: USB 2.00, ports 1..2
#define VX_XPROTO1      0x8014
#define VX_XPROTO2      0x8018
#define VX_XPROTO3      0x801C

#define VX_CAP_VAL      0x01100020u
#define VX_HCSPARAMS1_VAL 0x02000102u // MaxPorts 2, MaxIntrs 1, MaxSlots 2
#define VX_HCCPARAMS1_VAL 0x20000081u
#define VX_DBOFF_VAL    0x3000u
#define VX_RTSOFF_VAL   0x2000u
#define VX_USBLEGSUP_VAL 0x00000401u
#define VX_USBLEGSUP_OS (1u << 24)
#define VX_XPROTO0_VAL  0x02000002u
#define VX_XPROTO1_VAL  0x20425355u // "USB "
#define VX_XPROTO2_VAL  0x00000201u // port offset 1, count 2
#define VX_IMOD_RESET   0xFA0u

#define VX_PORTSC_EMPTY    0x000002A0u // PP, PLS RxDetect
#define VX_PORTSC_ATTACHED 0x000206E1u // CCS, PLS Polling, PP, full-speed, CSC
#define VX_PORTSC_ATTACHED_HS 0x00020EE1u // the same at high speed (3): vMSC's port

#define VX_PORTSC_CCS    (1u << 0)
#define VX_PORTSC_PED    (1u << 1)
#define VX_PORTSC_PR     (1u << 4)
#define VX_PORTSC_PLS    (0xFu << 5)
#define VX_PORTSC_PLS_DISABLED (4u << 5)
#define VX_PORTSC_PRC    (1u << 21)
#define VX_PORTSC_CHANGE 0x00FE0000u // CSC PEC WRC OCC PRC PLC CEC, all RW1C
#define VX_PORTSC_WAKE   0x0E000000u // WCE WDE WOE, stored

#define VX_CMD_RS     (1u << 0)
#define VX_CMD_HCRST  (1u << 1)
#define VX_CMD_INTE   (1u << 2)
#define VX_CMD_HSEE   (1u << 3)
#define VX_CMD_EWE    (1u << 10)
#define VX_STS_HCH    (1u << 0)
#define VX_STS_HSE    (1u << 2)
#define VX_STS_EINT   (1u << 3)
#define VX_STS_PCD    (1u << 4)
#define VX_STS_SRE    (1u << 10)
#define VX_STS_CNR    (1u << 11)
#define VX_STS_HCE    (1u << 12)
#define VX_IMAN_IP    (1u << 0)
#define VX_IMAN_IE    (1u << 1)
#define VX_ERDP_EHB   (1u << 3)
#define VX_CRCR_RCS   (1u << 0)
#define VX_CRCR_STOP  (3u << 1) // CS and CA

// TRBs (xHCI 6.4). The control dword: cycle bit 0, Link toggle (TC) bit 1, type 15:10, slot id 31:24.
#define VX_TRB_C         (1u << 0)
#define VX_TRB_TC        (1u << 1)
#define VX_TRB_TYPE(c)   (((c) >> 10) & 0x3F)
#define VX_TRB_SLOT(c)   ((c) >> 24)
#define VX_TRB_EP(c)     (((c) >> 16) & 0x1F)
#define VX_TRB_BSR_DC    (1u << 9) // Address Device BSR, Configure Endpoint DC
// Transfer TRB flags (xHCI 6.4.1): ISP bit 2 (also ED in a Transfer Event), CH 4, IOC 5, IDT 6, Data/Status direction bit 16 (1 = IN)
#define VX_TRB_ISP       (1u << 2)
#define VX_TRB_ED        (1u << 2)
#define VX_TRB_CH        (1u << 4)
#define VX_TRB_IOC       (1u << 5)
#define VX_TRB_IDT       (1u << 6)
#define VX_TRB_DIR_IN    (1u << 16)

#define VX_TRB_NORMAL 1
#define VX_TRB_SETUP  2
#define VX_TRB_DATA   3
#define VX_TRB_STATUS 4
#define VX_TRB_LINK   6
#define VX_TRB_EVDATA 7
#define VX_TRB_NOOP   8
#define VX_TRB_ENABLE_SLOT   9
#define VX_TRB_DISABLE_SLOT  10
#define VX_TRB_ADDRESS_DEV   11
#define VX_TRB_CONFIGURE_EP  12
#define VX_TRB_EVALUATE_CTX  13
#define VX_TRB_RESET_EP      14
#define VX_TRB_STOP_EP       15
#define VX_TRB_SET_TR_DEQ    16
#define VX_TRB_RESET_DEV     17
#define VX_TRB_GET_PORT_BW   21
#define VX_TRB_NOOP_CMD      23
#define VX_TRB_EV_TRANSFER   32
#define VX_TRB_EV_CMD_DONE   33
#define VX_TRB_EV_PORT       34

// Completion codes (xHCI 6.4.5)
#define VX_CC_SUCCESS       1
#define VX_CC_TRB_ERROR     5
#define VX_CC_USB_TXN_ERROR 4
#define VX_CC_STALL         6
#define VX_CC_NO_SLOTS      9
#define VX_CC_SLOT_NOT_ENABLED 11
#define VX_CC_EP_NOT_ENABLED   12
#define VX_CC_SHORT_PACKET  13
#define VX_CC_PARAMETER     17
#define VX_CC_CONTEXT_STATE 19
#define VX_CC_CMD_RING_STOPPED 24
#define VX_CC_STOPPED       26

// Contexts are 32 bytes (CSZ 0). Input: control at +0 (drop dword 0, add dword 1), slot at +32, DCI n at +32 + 32n.
// Output: slot at +0, DCI n at +32n.
#define VX_CTX_SIZE 32
#define VX_SLOT_ENABLED    0
#define VX_SLOT_DEFAULT    1
#define VX_SLOT_ADDRESSED  2
#define VX_SLOT_CONFIGURED 3
#define VX_EP_DISABLED 0
#define VX_EP_RUNNING  1
#define VX_EP_HALTED   2
#define VX_EP_STOPPED  3
#define VX_EP_TYPE_BULK_OUT 2
#define VX_EP_TYPE_CONTROL 4
#define VX_EP_TYPE_BULK_IN  6
#define VX_EP_TYPE_INT_IN  7

#endif
