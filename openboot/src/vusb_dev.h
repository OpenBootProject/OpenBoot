/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The virtual USB device: descriptors built from a table of HID interfaces, the standard requests (USB9 9.4) and the HID class
 * requests (HID 7.2). B2 has one boot keyboard; B3/B4 add rows to the table. Pure: no MMIO, no globals, no print. The caller holds
 * vx_lock. */

#ifndef VUSB_DEV_H
#define VUSB_DEV_H

#include "types.h"
#include "vinput_page.h"
#include "vusb_fn.h"

#define VUSB_VID 0x1209   /* pid.codes; Windows binds by class (USB\Class_03&SubClass_01&Prot_01), not by ID */
#define VUSB_PID_B2 0x0B20 /* bump with every change of the interface set (B3, B4) so an installed Windows does not reuse a stale node */
#define VUSB_MAX_IFACES 4
#define VUSB_CFG_MAX 256

struct vusb_setup {
    u8 bmRequestType, bRequest;
    u16 wValue, wIndex, wLength;
};

struct vusb_iface {
    u8 subclass, protocol; /* class is HID (3); keyboard 1/1, mouse 1/2 (B3), PTP and consumer 0/0 (B3, B4) */
    u8 ep_in, interval;    /* IN endpoint number 1..15, bInterval in ms */
    u16 mps;
    const u8 *report_desc;
    u16 report_len;
    const struct vusb_fn_ops *ops;
    void *fn;
};

struct vusb_dev {
    const struct vusb_iface *ifs;
    u32 n_ifs;
    u16 pid;
    u8 cfg[VUSB_CFG_MAX];
    u16 cfg_len;
    u8 config, remote_wakeup;
    u8 protocol[VUSB_MAX_IFACES], idle[VUSB_MAX_IFACES];
    struct vinput_page *pg;
    u64 t0_ms;
};

extern const u8 vusb_kbd_report_desc[65];

bool vusb_init(struct vusb_dev *d, const struct vusb_iface *ifs, u32 n, u16 pid, struct vinput_page *pg);
/* *len is the OUT data length on entry and the IN length on return, truncated to wLength. */
enum vusb_ctl vusb_control(struct vusb_dev *d, const struct vusb_setup *s, u8 *data, u32 *len, u32 now_ms);
bool vusb_in(struct vusb_dev *d, u32 ep, u8 *buf, u32 cap, u32 *len, u32 now_ms); /* false: NAK */
bool vusb_ep_in_valid(const struct vusb_dev *d, u32 ep);
bool vusb_configured(const struct vusb_dev *d);
void vusb_bus_reset(struct vusb_dev *d); /* config 0 (ops->configured(false)), protocol 1 (report) and idle 0 per interface */

#endif
