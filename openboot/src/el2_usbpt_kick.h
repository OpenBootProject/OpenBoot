/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* USBPT_PHY_KICK: the USB2 PHY kick of a passed port (el2_usbpt_kick.c). With the flag off every entry is an empty inline. */

#ifndef EL2_USBPT_KICK_H
#define EL2_USBPT_KICK_H

#include "dbg/dbg_config.h"
#include "types.h"

#if defined(USBPT) && defined(USBPT_PHY_KICK) && USBPT_PHY_KICK

#define USBPT_KICK_MIN_GAP_MS 500u /* at most one replay per port in this time: a device that keeps failing and flapping is not reset on every disconnect */
#define USBPT_KICK_SETTLE_MS 50u /* a kick waits this long after the disconnect was seen, and is dropped if the port has a device or is in reset by then */

/* Before the guest runs, one passed port (never drd0): reads CAPLENGTH, finds PORTSC1/PORTSC2 and the atc-phy block, seeds the previous samples.
 * Nonzero: this port gets no kick (one console line says so). */
int el2_usbpt_kick_arm(u32 drd, u64 xhci);
/* The forwarded xHCI interrupt of port `port` (el2_usbpt_irq_take, guest core, IRQ path): two PORTSC reads, the pure decision, an atomic request. Prints and waits
 * for nothing, writes nothing. */
void el2_usbpt_kick_note(u32 port);
/* The deferred half, the EL2 service core (input_poll_once, every INPUT_POLL_US; one atomic load when idle): after the settle time it reads PORTSC again,
 * decides again, replays the USB2 PHY sequence of that port's atc-phy block and prints one line. One caller at a time. */
void el2_usbpt_kick_poll(void);

#else

static inline int el2_usbpt_kick_arm(u32 drd, u64 xhci)
{
    (void)drd;
    (void)xhci;
    return 0;
}
static inline void el2_usbpt_kick_note(u32 port)
{
    (void)port;
}
static inline void el2_usbpt_kick_poll(void)
{
}

#endif

#endif
