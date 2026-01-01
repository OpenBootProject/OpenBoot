/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The TX-only tick console relay (TICK_CONSOLE=1, all-cores plan T10; maintainer decision 2026-11-14: it ships, console only, no monitor). With no debug core the EL2 console has
 * nobody to carry it to the host's native KIS ch-0 after a debugusb: this copies new text of the lifeline ring (every printf and the guest's DEBUG lines land there) to the
 * dockchannel-uart TX FIFO from the guest's EL2 tick, and nothing more (the RX side, the monitor and TADFU stay with the debug core). It runs only while the mailbox says the
 * port latched native (the debug core's mailbox flag, or, with no debug core, the tick's own read-only watch of hpm0 reg 0x4d for a debugusb record) and no debug core serves the
 * monitor on the FIFO (that core writes RSP packets there), takes the FIFO lock by try-lock, copies at most CON_RELAY_BUDGET bytes per call while the FIFO has room, never waits, holds no lock but its own one-call try-lock, prints nothing. */
#ifndef EL2_CON_RELAY_H
#define EL2_CON_RELAY_H

void el2_con_relay_tick(void);
/* dbgcore=give parked the debug core: from now on no debug core serves the monitor on the FIFO */
void el2_con_relay_dbg_gone(void);
/* The give stands and the relay has not run yet (no guest): the main core's direct console sink is still the FIFO's writer in this window, a launch refused after the give
 * reaches the native console through it (g4-give-review.md F2). False once the relay started. */
bool el2_con_relay_pre_guest(void);

#endif
