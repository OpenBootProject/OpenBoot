/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See usb_phy2.h. Pure: no MMIO, no globals. */

#include "usb_phy2.h"

void usb_phy2_sequence(usb_phy2_wr wr, void *ctx)
{
    wr(ctx, USB2PHY_OFF_SIG, USB2PHY_SEQ_SIG);
    wr(ctx, USB2PHY_OFF_CTL, USB2PHY_SEQ_CTL_RESET);
    wr(ctx, USB2PHY_OFF_CTL, USB2PHY_SEQ_CTL_PORT);
    wr(ctx, USB2PHY_OFF_CTL, USB2PHY_SEQ_CTL_RUN);
    wr(ctx, USB2PHY_OFF_MISCTUNE, USB2PHY_SEQ_MISCTUNE);
    wr(ctx, USB2PHY_OFF_USBCTL, USB2PHY_SEQ_USBCTL_RUN);
}
