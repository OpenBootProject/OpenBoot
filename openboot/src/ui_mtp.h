/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Device-side MTP driver (P5): pure logic in ui_mtp_core.c (host-tested), hardware glue in ui_mtp_probe.c. */
#ifndef UI_MTP_H
#define UI_MTP_H

#include "ui.h"

struct mtp_snapshot;
struct input_status;

struct mtp_msg { u32 ep; u64 msg; };

/* AP side of the RTKit boot, in openboot's order (rtkit.c): HELLO -> EPMAP -> START_EP 3/1/2/4/8 -> buffers -> IOP power ack -> AP power on */
struct mtp_rtkit {
    u64 next;       /* next free IOVA of the DART-mapped pool */
    u32 free16;     /* free 16K pages */
    u32 eps;        /* endpoint bitmap (endpoints 0..31) */
    u32 started, iop_power, ap_sent, booted, hello, unhandled, pool_fail;
    u32 want_ep;    /* one extra endpoint to START (the SMC endpoint 0x20), 0 = none */
    u32 eps_hi;     /* endpoints 32..63 announced in EPMAP group 1 */
    u64 buf_iova[9]; /* where each endpoint (0..8) got its buffer (0 = none) */
    u32 buf_pages[9]; /* in 16K DART pages */
    /* The crash report: an ep1 message that names a buffer after the crash-log buffer was handed out is the IOP telling that it crashed (m1n1 rtkit_crashed, crash.py CrashLogMessage:
     * SIZE 51:44 in 4K pages, DVA 43:0 = where the log is). crashed = 1 and the message in crash_msg; the driver reads the log from the pool and fails. */
    u32 crashed;
    u64 crash_msg;
};
#define MTP_MAX_OUT 8
void mtp_rtkit_init(struct mtp_rtkit *r, u64 iova, u32 pages16);
void mtp_rtkit_want_ep(struct mtp_rtkit *r, u32 ep);                            /* also START this endpoint (0 = none) */
u64 mtp_pool_take(struct mtp_rtkit *r, u32 pages16);                          /* 0 when the pool is exhausted */
u32 mtp_rtkit_handle(struct mtp_rtkit *r, u32 ep, u64 msg0, struct mtp_msg *out); /* returns messages to send (<= MTP_MAX_OUT) */

/* DockChannel frames: hdr <BBHBBH>(8, type, size, seq, iface, 0) + payload (size bytes, 4-aligned) + u32 checksum */
struct mtp_frame { u32 size; u8 seq, iface, type; };
#define MTP_MAX_PAYLOAD 2048
int mtp_frame_hdr(const u8 *h, struct mtp_frame *f); /* 0 ok, -1 desync, -2 payload too large to buffer (f->size still set) */
u32 mtp_csum(const u8 *p, u32 len);                  /* len multiple of 4 */
u32 mtp_build_frame(u8 *out, u32 seq, u32 iface, u32 flags, const u8 *body, u32 blen); /* blen <= 40; returns frame length */
u32 mtp_build_enable(u8 *out, u32 seq, u32 dev);     /* complete DeviceEnableMsg frame on iface 0; returns its length (24) */

#define MTP_KEYBOARD 2
#define MTP_TOUCH 1
#define MTP_ACT_ENABLE_KBD 1
#define MTP_ACT_ENABLE_TOUCH 2
struct mtp_dc {
    u32 kbd_init, enable_sent, kbd_ready;
    u8 prev[8]; /* usages held in the previous report */
    u32 reports, gpio_reqs, acks;
    u32 touch_enable_sent, touch_ready, touch_reports, touch_new, touch_len;
    u8 touch_raw[128];
    u32 trace_n;
    u8 trace[256]; /* ring of the last 8 non-keyboard frames, 32 bytes each: iface, flags, len, 0, body[0..23], retcode u32 */
    u8 desc[8][512]; /* the whole InitMsg (0xF0) body per device id 0..7 */
    u16 desc_len[8];
    s32 t_mode, t_ax, t_ay, t_remx, t_remy, t_buttons;
    u32 now_ms;           /* set by the driver before each frame: tap timing */
    u32 t_down_ms;
    s32 t_x0, t_y0, t_moved, t_tap; /* tap-to-click (strict): where/when the finger came down, how far it moved, still a candidate */
    u32 ev_n;             /* event log: state changes of the 0x75 frames and every non-touch frame, 16 bytes each */
    u8 ev[64][16];        /* t_ms u32, kind u8 (1 = touch state, 0x10|iface = other frame), data[11] */
    u32 ifcnt[8], sig;    /* frames seen per interface, last touch-state signature */
    u32 oth_n, oth_len;   /* non-0x75 reports on iface 1 (e.g. the id-2 mouse report): count, length */
    u8 oth_raw[16];       /* the latest one */
};
/* One received frame payload (message header + body). Fills up to maxev UI events, *nev = count; returns MTP_ACT_* bits. */
u32 mtp_dc_rx(struct mtp_dc *d, u32 iface, const u8 *payload, u32 size, struct ui_event *ev, u32 maxev, u32 *nev);
u32 mtp_touch_fix(u32 iface, u8 *payload, u32 size, u32 cap); /* 0x5a touch message (M5 Max) -> 0x75 in place; returns the size */

/* Console output of the main core after RTKit is up. The console is synchronous (~87 us per byte on KIS ch-0) and the text
 * fills the 64 KiB lifeline ring that a late host and the post-hang record read, so the running driver must stay quiet. */
struct mtp_budget { u32 n, last_ms; };
bool mtp_budget_take(struct mtp_budget *b, u32 now_ms, u32 burst, u32 period_ms); /* first `burst` lines, then one per `period_ms` */
bool mtp_asc_notable(u32 prev_ctl, u32 prev_st, u32 ctl, u32 st); /* worth a line against the last reported CPU_CONTROL/CPU_STATUS */

/* The built-in input service (design: built-in input, stage A). The input core runs ui_mtp_service on a second core once the main core
 * called ui_mtp_set_quiet (one-way: no printf, ui_log or ui_event_push from then on) and ui_mtp_launch_cut. */
void ui_mtp_snapshot(struct mtp_snapshot *s);
void ui_mtp_set_quiet(void);
void ui_mtp_service(u32 now_ms); /* returns at once unless quiet and D_RUN; then drv_mailbox, drv_frames once RTKit is booted */
void ui_mtp_launch_cut(void);    /* the trackpad load did not finish before the launch: INPUT_LOAD_NOT_AT_LAUNCH */
struct input_status *ui_mtp_input(void);

/* The MTP windows (ASC mailbox, DockChannel data) the driver maps and the guest's obhid gets as the two Kind 1 records. Window sizes:
 * the DockChannel data window is the ADT's 0x1000 (PROVEN, design-input-native.md row 33); the mailbox window 0x4000 is the design's
 * allocation (row 32), INFERRED from the 16 KiB mapping ui_mtp_probe.c map_page uses. */
#define MTP_MBOX_PA    0x294608000ULL
#define MTP_MBOX_SZ    0x4000ULL
#define MTP_DC_DATA_PA 0x294b34000ULL
#define MTP_DC_DATA_SZ 0x1000ULL
/* 0 and base[0], size[0] the mailbox, base[1], size[1] the DockChannel data window while the driver state is D_RUN; -1 otherwise. */
int ui_mtp_windows(u64 base[2], u64 size[2]);

/* SMC endpoint 0x20 messages (openboot smc.c): type 7:0, id 15:12, size 23:16, key 63:32 (FourCC as big-endian u32) */
u64 smc_msg_initialize(u32 id);
u64 smc_msg_write_key(u32 id, u32 key, u32 size);
u64 smc_msg_read_key(u32 id, u32 key, u32 size); /* WLAN_UP=1 images only (wlan_up.c) */
u64 smc_msg_rw_key(u32 id, u32 key, u32 wsize, u32 size); /* WLAN_UP=1 images only (wlan_up.c) */
u64 smc_msg_key_info(u32 id, u32 key);
u32 smc_result(u64 msg, u32 *id, u32 *size, u32 *value); /* returns the result code (0 = ok) */

/* get_ticks() at "built-in keyboard ready", 0 while the keyboard is not ready (the autoboot's menu-key window counts from it) */
u64 ui_mtp_kbd_ready_ticks(void);

#endif
