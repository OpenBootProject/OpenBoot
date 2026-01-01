// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* obhid core contract: types, constants and signatures shared by the core files and the KMDF glue.
 * Freestanding C99; the core never logs report content, diagnostics are counters only. */
#ifndef OBHID_H
#define OBHID_H

#include "obhid_types.h"
#include "obhid_kbd.h"

/* HID identity (D§6) */
#define OBHID_VID 0x4F42
#define OBHID_PID 0x0001
#define OBHID_VER 0x0001

/* report ids (D§6; bytes in obhid_desc.c) */
#define OBHID_RID_KBD         1
#define OBHID_RID_MOUSE       2
#define OBHID_RID_PTP         3
#define OBHID_RID_CAPS        4
#define OBHID_RID_PTPHQA      5
#define OBHID_RID_INPUT_MODE  6
#define OBHID_RID_CONSUMER    7
#define OBHID_RID_FUNC_SWITCH 8

/* registry Parameters\Collections bits (D§6) */
#define OBHID_COL_KBD      0x1
#define OBHID_COL_PTP      0x2
#define OBHID_COL_CONSUMER 0x4

/* polling budget per timer tick (D§5) */
#define OBHID_POLL_MS      4
#define OBHID_POLL_MBOX    4
#define OBHID_POLL_FRAMES  16
#define OBHID_RESYNC_WORDS 64

/* sizes (D§5) */
#define OBHID_QUEUE        32
#define OBHID_REPORT_MAX   40
#define OBHID_MAX_PAYLOAD  2048

/* Precision Touchpad geometry (E§5, stage B capture) */
/* MTP firmware sensor surface in record units (record = firmware float / 10): 30 columns x 520 by 20 rows x 480.
   PROVEN mtp_rtkit config 0x1046344-0x10463bc (VA 0x10500d8, 0x10515d0, 0x10515e0) and position tables 0x1047090-0x1047154;
   = ioreg Sensor Surface Width/Height. Unit 0.01 mm INFERRED (design amendment unknowns round 2, U2-d). Not used in reports. */
#define OBHID_FW_SURFACE_X 15600
#define OBHID_FW_SURFACE_Y 9600
#define OBHID_PTP_X_OFF    7456
#define OBHID_PTP_X_MAX    15380
#define OBHID_PTP_Y_TOP    9283
#define OBHID_PTP_Y_MAX    9426
/* PHYS from D9 (0.1 mm); at the firmware's INFERRED 100 counts/mm the logical range is 1538 x 943 (maintainer decision
   U-G4-6, value unchanged) */
#define OBHID_PTP_PHYS_X   1619
#define OBHID_PTP_PHYS_Y   992
#define OBHID_PTP_CONTACTS 5
/* max(u16 +12, u16 +14) above this = non-confident. Record +12/+14 = firmware contact float / 10, unsigned (PROVEN
 * mtp_rtkit 0x101930c-0x1019344); factor to X/Y counts UNRESOLVED, INFERRED 1 (hw-queue Q-R1-B, Q-C8 (c)) */
#define OBHID_PTP_PALM_AXIS 2500

/* MMIO windows, in the order of the passthrough records */
#define OBHID_WIN_MBOX 0
#define OBHID_WIN_DC   1

/* mailbox window offsets (E§1.2) */
#define OBHID_MB_A2I_CTRL  0x110   /* FULL = bit 16 */
#define OBHID_MB_I2A_CTRL  0x114   /* EMPTY = bit 17 */
#define OBHID_MB_A2I_SEND0 0x800
#define OBHID_MB_A2I_SEND1 0x808
#define OBHID_MB_I2A_RECV0 0x830
#define OBHID_MB_I2A_RECV1 0x838

/* DockChannel window offsets (E§1.2) */
#define OBHID_DC_TX_32     0x10
#define OBHID_DC_TX_FREE   0x14
#define OBHID_DC_RX_32     0x28
#define OBHID_DC_RX_COUNT  0x2c

struct obhid_io {
    void *ctx;
    uint32_t (*rd32)(void *ctx, unsigned win, uint32_t off);
    void (*wr32)(void *ctx, unsigned win, uint32_t off, uint32_t v);
    uint64_t (*rd64)(void *ctx, unsigned win, uint32_t off);
    void (*wr64)(void *ctx, unsigned win, uint32_t off, uint64_t v);
};

/* u32 words only, in this order: the debug link copies it whole */
struct obhid_diag {
    uint32_t start_status, claim_rc, rec_flags, collections;
    uint32_t rx_frames, rx_desync, rx_badcsum, rx_max, resync_words;
    uint32_t mbox_rx, mbox_echo, mbox_ignored;
    uint32_t rep_kbd, rep_touch, rep_other, if0_msgs, if0_f0;
    uint32_t submitted, dropped, out_reports, feat_get, feat_set, input_mode, last_error;
    uint32_t polls, irqs, inj_events, inj_touch;
};

enum { OBHID_START_NONE, OBHID_START_OK, OBHID_START_MAP_FAILED,
       OBHID_START_CLAIM_FAILED, OBHID_START_NO_RECORD };
enum { OBHID_RX_MORE, OBHID_RX_FRAME, OBHID_RX_RESYNC };

struct obhid_rx {
    uint8_t buf[8 + OBHID_MAX_PAYLOAD + 4];
    uint32_t have, need;
    uint8_t iface;
    uint32_t size;
};

int obhid_rx_word(struct obhid_rx *rx, uint32_t w, struct obhid_diag *d);   /* T3 */
uint32_t obhid_csum(const uint8_t *p, uint32_t len);                        /* T3 */
int obhid_mbox_reply(uint32_t ep, uint64_t msg, uint64_t *reply);           /* T4: 1 = send *reply on ep, 0 = none */
uint32_t obhid_desc_build(uint32_t collections, uint8_t *out, uint32_t cap);/* T5: length, 0 if cap too small */
extern const uint8_t obhid_ptphqa_blob[256];                                /* T5 */
int obhid_kbd_build(const uint8_t *body, uint32_t len, uint8_t out[10]);    /* T6: 10 or -1 */

struct obhid_ptp {
    uint8_t down_id[OBHID_PTP_CONTACTS], ndown, mode, sel, have_last;
    int16_t last_x, last_y;
    uint8_t wait_up;     /* after an all-up: no report until a frame with no touching record
                          * (state 3/4/5, the firmware's touching set) */
    uint8_t button;      /* Button 1 level of the last report built (report 3 byte 34, report 2 byte 1) */
    uint16_t last_scan;  /* Scan Time of the last report 3 built */
    uint8_t down_nc[OBHID_PTP_CONTACTS];  /* parallel to down_id: 1 = reported non-confident, sticky until the contact lifts */
};
void obhid_ptp_init(struct obhid_ptp *p);                                   /* T7: mode 0, sel 3 */
int obhid_ptp_build(struct obhid_ptp *p, const uint8_t *body, uint32_t len, uint8_t *out, uint32_t cap); /* T7 */
int obhid_feature_get(const struct obhid_ptp *p, uint8_t id, uint8_t *out, uint32_t cap);   /* T7: length or -1 */
int obhid_feature_set(struct obhid_ptp *p, const uint8_t *in, uint32_t len);               /* T7: 0 or -1 */
/* C2: every held contact and the button up, once, in the CURRENT p->mode format; sets wait_up. 0 = nothing held
 * (nothing changes), -1 = cap too small (nothing changes), else the report length. */
int obhid_ptp_all_up(struct obhid_ptp *p, uint8_t *out, uint32_t cap);

struct obhid_queue {
    uint8_t slot[OBHID_QUEUE][OBHID_REPORT_MAX];
    uint16_t len[OBHID_QUEUE];
    uint32_t head, tail;
};

/* Final review M3 / FR-M3-fix1: the ownership state of the single report deliverer. The glue calls both functions under
 * its device lock; the pure functions hold the protocol so host tests pin it. */
struct obhid_deliver {
    uint8_t delivering;     /* an owner is popping and completing */
    uint8_t again;          /* a caller came in during the maintainer's pass */
};
int obhid_deliver_enter(struct obhid_deliver *d);   /* 1 = caller is the owner; 0 = busy, again set, caller leaves */
int obhid_deliver_leave(struct obhid_deliver *d);   /* 1 = one more pass (again cleared, still owner); 0 = released */

struct obhid_core {
    struct obhid_io io;
    struct obhid_rx rx;
    struct obhid_queue q;
    struct obhid_ptp ptp;
    struct obhid_diag diag;
    uint8_t kbd_last[10];   /* C4: last report 1 pushed; init {OBHID_RID_KBD, 0...} */
    uint8_t consumer;       /* C4: last report 7 byte pushed */
    struct obhid_fn fn;     /* C6: Fn layer state; the glue sets FnMode with obhid_fn_init after obhid_core_init */
    uint8_t inj_touch_hold; /* C9: debug builds set it while an injected contact is down or its lift is pending; 0 otherwise.
                             * While it is set, obhid_core_route counts a device touch frame in rep_touch and does not build it
                             * (docs/obhid-debug.md section 4, D§6.4). */
};
void obhid_core_init(struct obhid_core *c, const struct obhid_io *io, uint32_t collections, uint32_t rec_flags); /* T8 */
void obhid_core_poll(struct obhid_core *c);                                  /* T8 */
void obhid_core_route(struct obhid_core *c, uint8_t iface, const uint8_t *payload, uint32_t size); /* T8 */
#ifdef OBHID_TEST_INPUT
/* C9: same as obhid_core_route but bypasses inj_touch_hold (debug builds only: the injected touch frame's entry) */
void obhid_core_route_inj(struct obhid_core *c, uint8_t iface, const uint8_t *payload, uint32_t size);
#endif
/* C2: obhid_feature_set; on an Input Mode change the held contacts and the button go up once in the OLD mode's format. */
int  obhid_core_feature_set(struct obhid_core *c, const uint8_t *in, uint32_t len);
/* C4: HID string ids of IOCTL_HID_GET_STRING (km/hidport.h:213-215, PROVEN: HID_STRING_ID_IMANUFACTURER/IPRODUCT/ISERIALNUMBER). */
#define OBHID_STR_MANUFACTURER 14
#define OBHID_STR_PRODUCT      15
#define OBHID_STR_SERIAL       16
/* C4 (D§14 A1/A3): payload of IOCTL_HID_GET_INPUT_REPORT, read-only. 1: kbd_last (10 B, needs OBHID_COL_KBD); 7: {7, consumer}
 * (needs OBHID_COL_CONSUMER); 3: 35 B, [0]=3, no contacts, Scan Time = ptp.last_scan, Contact Count 0, [34] = ptp.button
 * (needs OBHID_COL_PTP); 2: {2, ptp.button, 0,0,0,0} (needs OBHID_COL_PTP). Other id, disabled collection or cap too small: -1. */
int  obhid_core_input_report(const struct obhid_core *c, uint8_t id, uint8_t *out, uint32_t cap);
/* C4: D0Entry, every entry (D§14 A1): drop any partial frame (rx state zeroed); then, in this order, push an all-zero report 1
 * if kbd_last[1..9] has a nonzero byte (byte 9 = Eject and Fn bits, C6) (and store it), {7,0} if consumer != 0 (and clear it), and the obhid_ptp_all_up report
 * if anything is held; each only for an enabled collection. Sends nothing to the device. */
void obhid_core_resume(struct obhid_core *c);
/* C4: t3 = the Type3InputBuffer value of IOCTL_HID_GET_STRING: id = t3 & 0xffff (LANGID t3 >> 16 ignored). Writes the string
 * as UTF-16LE code units including the terminating 0; returns bytes written, 0 for an unknown id or cap too small
 * (nothing written then). Strings are ASCII rodata in obhid_desc.c. */
uint32_t obhid_string_utf16(uint32_t t3, uint16_t *out, uint32_t cap_bytes);
int  obhid_queue_push(struct obhid_queue *q, const uint8_t *r, uint32_t len, struct obhid_diag *d); /* T8 */
int  obhid_queue_pop(struct obhid_queue *q, uint8_t *out, uint32_t cap);     /* T8: length or 0 */

#endif
