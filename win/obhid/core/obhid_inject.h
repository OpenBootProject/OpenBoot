// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Debug-build test input: key events and touch ops from the shared page enter obhid at the device report path
 * (docs/obhid-debug.md section 4). */
#ifndef OBHID_INJECT_H
#define OBHID_INJECT_H

#include "obhid.h"
#include "obhid_dbg_page.h"

#ifdef OBHID_TEST_INPUT

#define OBHID_INJ_KEYS 6
#define OBHID_INJ_TOUCH_ID0 0x20   /* injected contact id = 0x20 + slot, outside the device's observed 0x01..0x0b (D§6.3) */

/* one injected contact (slot 0..4): down; shown = listed in a frame since it went down; lift = up, its lift frame pending */
struct obhid_inj_slot { uint8_t down, shown, lift; uint16_t x, y; };

struct obhid_inject {
    struct obhid_core *core;
    uint8_t mods, keys[OBHID_INJ_KEYS], nkeys;   /* the pressed set, nothing else is kept */
    uint32_t last_ms;
    uint8_t drained;
    uint8_t fn;             /* Fn held: body byte 9 = 0x02 (device semantics, Dsection 3.1) */
    uint32_t inj_bad;       /* key events refused (usage < 0x04 or > 0xE7 and not 0xFF) and touch ops refused */
    struct obhid_inj_slot ts[OBHID_PTP_CONTACTS];
    uint8_t tbutton, tframe, tframed;  /* button level, frame counter, 1 after the first frame */
    uint32_t tstamp, tlast_ms;         /* synthesized timestamp (+8 per frame), driver ms of the last frame */
};

/* C12: HID IOCTL codes whose first calls the debug probe block records. PROVEN by the macros HID_CTL_CODE (METHOD_NEITHER) and
 * HID_OUT_CTL_CODE (METHOD_OUT_DIRECT) on FILE_DEVICE_KEYBOARD: shared/hidclass.h:133,136,161,168; km/hidport.h:187,191. The glue
 * C_ASSERTs each against the WDK name (obhid_hid.c). */
#define OBHID_IOCTL_GET_STRING         0x000b0013u   /* HID_CTL_CODE(4), km/hidport.h:187 */
#define OBHID_IOCTL_GET_INDEXED_STRING 0x000b01e2u   /* HID_OUT_CTL_CODE(120), shared/hidclass.h:168 */
#define OBHID_IOCTL_GET_INPUT_REPORT   0x000b01a2u   /* HID_OUT_CTL_CODE(104), shared/hidclass.h:161 */
#define OBHID_IOCTL_SEND_IDLE          0x000b002bu   /* HID_CTL_CODE(10), km/hidport.h:191 */

void obhid_inject_init(struct obhid_inject *in, struct obhid_core *core);
uint32_t obhid_inject_drain(struct obhid_inject *in, struct obhid_dbg_page *pg, uint32_t now_ms);
void obhid_inject_body(const struct obhid_inject *in, uint8_t body[10]);

/* C12: the probe block of the debug page (docs/obhid-debug.md section 3). Counters and lengths only, never report content. */
void obhid_probe_init(struct obhid_dbg_probe *p);                    /* zero; d0_first_prev = 0xFFFFFFFF */
void obhid_probe_d0_entry(struct obhid_dbg_probe *p, uint32_t prev); /* d0_entries++, first_prev once, last_prev */
void obhid_probe_d0_exit(struct obhid_dbg_probe *p, uint32_t target);/* d0_exits++, last_target */
/* 1 = recorded; 0 = other code, per-code cap (GET_STRING 4, GET_INDEXED_STRING 3, GET_INPUT_REPORT 4, SEND_IDLE 3) or io[] full.
 * rec->zero is never copied. */
int obhid_probe_io(struct obhid_dbg_probe *p, const struct obhid_dbg_io *rec);

#endif
#endif
