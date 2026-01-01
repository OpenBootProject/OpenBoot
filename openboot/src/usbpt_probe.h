/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef USBPT_PROBE_H
#define USBPT_PROBE_H

#include "types.h"

#define USBPT_PROBE_ARM_US   100000  /* the wait for the first event after the line is armed (it is already asserted) */
#define USBPT_PROBE_WAIT_US  2000000 /* the wait for the first event after the media read */
#define USBPT_PROBE_RE_US    1000    /* the level test window */
#define USBPT_PROBE_MAX_VEC  8
#define USBPT_PROBE_XECP_MAX 8

/* The USBPT_PROBE=1 image (make USBPT_PROBE=1): prints what the passthrough design needs to know about the ports in `ports` (bit N = usb-drdN)
 * and parks the boot core in wfe before the hand-over. win_base and win_size are the UEFI window the launch would use. Never returns. */
void usbpt_probe_run(u32 ports, u64 win_base, u64 win_size) __attribute__((noreturn));

#endif
