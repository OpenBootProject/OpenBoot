/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The class function behind one USB interface of the virtual device: what vusb_dev calls for the HID class requests and
 * the interrupt-IN endpoint. B3/B4 add more functions behind the same table. Pure: no MMIO, no globals. */

#ifndef VUSB_FN_H
#define VUSB_FN_H

#include "types.h"

enum vusb_ctl { VUSB_CTL_OK, VUSB_CTL_STALL };

struct vusb_fn_ops {
    enum vusb_ctl (*get_report)(void *fn, u8 type, u8 id, u8 *buf, u32 cap, u32 *len);
    enum vusb_ctl (*set_report)(void *fn, u8 type, u8 id, const u8 *data, u32 len, u32 now_ms);
    bool (*in_report)(void *fn, u8 *buf, u32 cap, u32 *len, u32 now_ms); /* false: nothing to send (NAK) */
    void (*configured)(void *fn, bool on);
    void (*set_idle)(void *fn, u8 duration_4ms, u32 now_ms);
    void (*set_protocol)(void *fn, u8 protocol);
};

#endif
