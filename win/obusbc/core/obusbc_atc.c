/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* ATC half of obusbc: the USB2 PHY session and the pipe handler mux. Registers write the same values as usb_phy_bringup minus its
 * PMGR power-up. Pure: no library calls. */
#include "obusbc.h"

#define PHY os, OBUSBC_W_PHY
#define PIPE os, OBUSBC_W_PIPE

#define USB2PHY_USBCTL 0x00
#define USB2PHY_CTL 0x04
#define USB2PHY_SIG 0x08
#define USB2PHY_MISCTUNE 0x1c
#define USB2PHY_USBCTL_RUN 2u
#define USB2PHY_CTL_RESET 1u
#define USB2PHY_CTL_PORT_RESET 2u

#define PIPEHANDLER_MUX_CTRL 0x0c
#define PIPEHANDLER_MUX_CTRL_DUMMY 0x22u
#define PIPEHANDLER_AON_GEN 0x1c
#define PIPEHANDLER_AON_GEN_DWC3_FORCE_CLAMP_EN (1u << 4)
#define PIPEHANDLER_AON_GEN_DWC3_RESET_N (1u << 0)
#define PIPEHANDLER_NONSELECTED_OVERRIDE 0x20

#define SUSPHY2 0x40u    /* GUSB2PHYCFG.SUSPHY, openboot_usb_raw.c:188-189 */
#define SUSPHY3 0x20000u /* GUSB3PIPECTL.SUSPHY */

void obusbc_atc_phy_run(const struct obusbc_os *os)
{
    os->wr32(os->ctx, OBUSBC_W_PHY, USB2PHY_SIG, 0x01c1000f);                                           /* src: usb.c:130 */
    os->wr32(os->ctx, OBUSBC_W_PHY, USB2PHY_CTL, USB2PHY_CTL_RESET | USB2PHY_CTL_PORT_RESET);           /* src: usb.c:131 */
    obusbc_rmw(PHY, USB2PHY_CTL, USB2PHY_CTL_RESET, 0);                                                 /* src: usb.c:132 */
    obusbc_rmw(PHY, USB2PHY_CTL, USB2PHY_CTL_PORT_RESET, 0);                                            /* src: usb.c:133 */
    os->wr32(os->ctx, OBUSBC_W_PHY, USB2PHY_MISCTUNE, 0x008c0813);                                      /* src: usb.c:134 */
    os->wr32(os->ctx, OBUSBC_W_PHY, USB2PHY_USBCTL, USB2PHY_USBCTL_RUN);                                /* src: usb.c:135 */
    os->wr32(os->ctx, OBUSBC_W_PIPE, PIPEHANDLER_MUX_CTRL, PIPEHANDLER_MUX_CTRL_DUMMY);                 /* src: usb.c:137 */
    os->wr32(os->ctx, OBUSBC_W_PIPE, PIPEHANDLER_AON_GEN, PIPEHANDLER_AON_GEN_DWC3_RESET_N);            /* src: usb.c:138 */
    os->wr32(os->ctx, OBUSBC_W_PIPE, PIPEHANDLER_NONSELECTED_OVERRIDE, 0x9332);                         /* src: usb.c:139 */
}

/* AR Q1 "SUSPHY on to power the PHY down and return PIPE to dummy" (LX-DWC3:335-340) */
void obusbc_atc_susphy_on_and_dummy(const struct obusbc_os *os)
{
    obusbc_rmw(os, OBUSBC_W_DWC3, 0xc200, 0, SUSPHY2);                                       /* src: openboot_usb_raw.c:189 */
    obusbc_rmw(os, OBUSBC_W_DWC3, 0xc2c0, 0, SUSPHY3);                                       /* src: openboot_usb_raw.c:188 */
    os->wr32(os->ctx, OBUSBC_W_PIPE, PIPEHANDLER_MUX_CTRL, PIPEHANDLER_MUX_CTRL_DUMMY);      /* src: usb.c:137 */
}

/* AR Q1 "Assert clamps AON and clears RESET_N" ; the bits are the ones usb.c:80-82 names */
void obusbc_atc_reset_assert(const struct obusbc_os *os)
{
    obusbc_rmw(PIPE, PIPEHANDLER_AON_GEN, PIPEHANDLER_AON_GEN_DWC3_RESET_N, PIPEHANDLER_AON_GEN_DWC3_FORCE_CLAMP_EN);
}
