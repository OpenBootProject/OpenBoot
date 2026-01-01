/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * When the main core lets the debug core show the TADFU download interface (the mailbox's sl_ready, dbg_mbox.h). Pure logic, no hardware: the
 * main loop (dbg_main.c) fills in what it sees and writes the answer to the mailbox.
 *
 * A push that overlapped the main core's own bring-up work died on hardware (runs sl-b, sl-c30, sl-c33): the interface is shown only once the
 * main loop has nothing left to bring up for the debug loop, and withdrawn while a later bring-up runs (usb2 start, the re-plug init of drd2).
 *
 *  boot time (all four, once; then latched): drd2's automatic bring-up and any plugged stick's enumerate/discover are through (done, failed or
 *    no device), the MTP coprocessor / trackpad firmware / keyboard backlight bring-up is through (running, failed or held), the boot policy's
 *    one evaluation has happened (the menu decision), and the UI has flushed what that put on the screen.
 *  afterwards: only a bring-up that is running now closes it. Ordinary UI work (a key, the pointer, the clock) does not.
 */

#ifndef SIDELOAD_GATE_H
#define SIDELOAD_GATE_H

#include "types.h"

struct sl_gate_in {
    bool usb_settled;     /* no USB port is in a bring-up or between a plug and its boot-media verdict */
    bool mtp_settled;     /* the MTP driver, the trackpad firmware load and the keyboard backlight have reached an end state */
    bool policy_decided;  /* the boot policy ran once: the autoboot or the menu */
    bool ui_idle;         /* the UI's dirty list is empty: the first paint after the decision is out */
    bool bringup_running; /* a bring-up runs now: `usb2 start`/`usb2 tick`, a re-plug init */
};

struct sl_gate {
    bool booted; /* the boot-time inputs were all settled once */
    bool open;   /* the flag as last written */
};

enum { SL_GATE_SHUT, SL_GATE_OPEN, SL_GATE_OPENED /* open, and it was shut at the step before: the console says so */ };

static inline int sl_gate_step(struct sl_gate *g, const struct sl_gate_in *in)
{
    bool was = g->open;

    if (!g->booted && !in->bringup_running)
        g->booted = in->usb_settled && in->mtp_settled && in->policy_decided && in->ui_idle;
    g->open = g->booted && !in->bringup_running;
    if (!g->open)
        return SL_GATE_SHUT;
    return was ? SL_GATE_OPEN : SL_GATE_OPENED;
}

/* A main-core command that runs a bring-up is about to start: the flag is written to 0 first, and the next step opens the gate again. */
static inline void sl_gate_close(struct sl_gate *g)
{
    g->open = false;
}

#endif
