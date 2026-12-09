/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbusb.h: `tb usb <port 2|3>`, the read-only direct-USB state of a Type-C port (TB_USB_MON=1 builds, see tbusb.c). */
#ifndef TBSVC_TBUSB_H
#define TBSVC_TBUSB_H

#include <stddef.h>

/* 0 when a reply was written (port 1 is a "refused" reply), -22 for a port other than 1..3. */
int tbusb_run(unsigned port, char *out, size_t cap);

#endif
