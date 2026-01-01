/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The native KIS service of the debug core (NATIVE_KIS=1 builds): on the debugusb record the sideload window, less its stub page, is mapped in dart-rsm (sid 0) at
 * NATIVE_TADFU_IOVA and the native TADFU header is published, so the host's tadfu_push lands the image in the window. native_kis_core.h decides when; this file does the
 * register and table writes (dbg_rsmdart.h) and mirrors the result into the mailbox for the main core's console lines (native_kis.c). The map is withdrawn before a handover and
 * before a launch: the device must not reach the window once the next image or the guest owns it.
 */
#ifndef DBG_NATIVE_H
#define DBG_NATIVE_H

#include "dbg/dbg_mbox.h"
#include "dbg/native_kis_core.h"

/* One pass of the debug core's loop: the events the main core posted, the launch request, the mirror into the mailbox. */
void native_pass(volatile struct dbg_mbox *mb, u64 now);

/* Restores dart-rsm's TCR/TTBR as iBoot left them, then clears the header (best effort, its effect is unproven). Nothing when no map was asked for. Mirrors the result. */
void native_withdraw(enum native_why why);

/* The port is native for good (a debugusb record, or inherited): no gadget code may touch it. */
bool native_latched(void);
/* An aborted handover: the service withdrawn for it is wanted again and publishes again when the window is ready. */
void native_rearm_after_abort(void);

/* `native publish`: the map and publish by hand, whatever the policy state, once the window is verified. 0, or the dbg_rsmdart_* rc (RSMDART_E_ARG for an unverified window). */
int native_publish_now(void);

struct native_status {
    enum native_state st;
    u32 latched, publishes, fails;
    int rc;
    u64 phys, len;
    u32 hdr400, hdr800, tcr, ttbr; /* read now; 0xffffffff when the read faulted */
};
void native_status(struct native_status *s);

#endif
