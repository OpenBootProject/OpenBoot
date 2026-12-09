/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obatc_state: the PHY open/close rules of obatc as pure logic (no register access, no OS call); host-tested by
 * tests/tb_host/test_obatc_state.c. */
#ifndef OBATC_STATE_H
#define OBATC_STATE_H

#ifdef __cplusplus
extern "C" {
#endif

enum { OBATC_ST_OK = 0, OBATC_ST_BUSY = -1, OBATC_ST_INVAL = -2 };

struct obatc_state {
    int mode;    /* 0 off, 1 usb, 2 cio */
    int acio_on; /* ACIO is running above the PHY */
};

void obatc_state_init(struct obatc_state *s);
/* Open in mode 1 or 2. Idempotent for the same mode; a different mode while open, or while ACIO is on, is BUSY. */
int obatc_state_open(struct obatc_state *s, int mode);
/* Close. Idempotent when already off; BUSY while ACIO is on. */
int obatc_state_close(struct obatc_state *s);
/* ACIO may start only on a CIO PHY and stop at any time. */
int obatc_state_acio(struct obatc_state *s, int on);

#ifdef __cplusplus
}
#endif

#endif
