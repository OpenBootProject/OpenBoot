/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The virtual keyboard: the key state, the one merge point (vkbd_apply) both sources feed, and the queue of USB HID boot reports
 * built from it. Pure: no MMIO, no globals, no print. The caller holds vx_lock. */

#ifndef VKBD_H
#define VKBD_H

#include "types.h"
#include "vinput_page.h"
#include "vusb_fn.h"

#define VKBD_REPORT 8
#define VKBD_MAX_DOWN 16
#define VKBD_QUEUE 32
#define VKBD_RAW_EVENTS_MAX 24

struct vkbd_event {
    u8 usage, down; /* 0x04..0xE7, or VINPUT_USAGE_FN */
};

struct vkbd {
    u8 mods, fn, n_down, leds, protocol, idle;
    bool configured;
    u8 down[VKBD_MAX_DOWN]; /* pressed non-modifier usages, in press order */
    u8 raw_prev[10];        /* the last physical report, all zero at start */
    u8 last[VKBD_REPORT];   /* the newest queued report */
    u8 q[VKBD_QUEUE][VKBD_REPORT];
    u32 q_head, q_n;
    u32 idle_due_ms;
    struct vinput_page *pg; /* counters and milestones */
};

void vkbd_init(struct vkbd *k, struct vinput_page *pg);
/* The events a physical id-1 keyboard report adds to the last one (it is then the last one); 0 and kbd_raw_bad for a report that is not id 1 or under 9 bytes. */
u32 vkbd_raw_events(struct vkbd *k, const u8 *raw, u32 len, struct vkbd_event *ev, u32 max);
void vkbd_apply(struct vkbd *k, const struct vkbd_event *ev, u32 n); /* THE merge point */
void vkbd_report(const struct vkbd *k, u8 out[VKBD_REPORT]);          /* the current state as a boot report */
extern const struct vusb_fn_ops vkbd_ops;                              /* fn = struct vkbd * */

#endif
