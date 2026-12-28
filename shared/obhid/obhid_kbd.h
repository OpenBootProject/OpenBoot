// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Fn layer and consumer keys for the built-in keyboard (design N5, D§4.3). Pure: no I/O, no logging of report content.
 * Facts (PROVEN
 * FnKeyboardUsageMap, layout ANSI U.S.): Fn held = device report byte 9 bits 1-7 nonzero. The top row in its media meaning
 * goes to report 7 (bit order of obhid_desc.c frag_consumer); F3-F6 have no proven Windows action (UNRESOLVED U-fnwin) and
 * always pass as F-keys (R-d10). */
#ifndef OBHID_KBD_H
#define OBHID_KBD_H
#include "obhid_types.h"

enum { OBHID_FN_MODE_MEDIA = 0, OBHID_FN_MODE_FKEYS = 1 };
#define OBHID_FN_KEYS 6

struct obhid_fn {
    uint8_t mode, consumer_on;          /* consumer_on = Collections has OBHID_COL_CONSUMER */
    uint8_t held[OBHID_FN_KEYS];        /* device usages down, press order */
    uint8_t act[OBHID_FN_KEYS];         /* fixed at press: 0 pass; 0x01..0x7F emit that usage; 0x80|b consumer bit b; 0xFF suppressed */
    uint8_t nkeys, consumer;            /* consumer = report 7 byte */
};

void obhid_fn_init(struct obhid_fn *f, uint8_t mode, uint8_t consumer_on);   /* mode other than 0/1 -> FKEYS */
void obhid_fn_reset(struct obhid_fn *f);                                      /* forget held keys and consumer; keep mode, consumer_on */
/* in: device report 1 (10 B); kbd_out: report 1 Windows gets; *consumer: report 7 byte. Returns 1 when *consumer changed
 * (the caller then sends report 7; report 1 is always sent). A phantom report (in[3] == 1, ErrorRollOver) is copied to
 * kbd_out, keeps the state and returns 0. */
int  obhid_kbd_fn(struct obhid_fn *f, const uint8_t in[10], uint8_t kbd_out[10], uint8_t *consumer);
#endif
