/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* USBPT PHY kick decision of one passed port: pure, no MMIO, no globals, no print. Inputs are PORTSC values of root port 1 (USB2) and root port 2 (USB3)
 * of the port's xHCI, the previous sample and the current one. Shim: Windows has no model for the ATC USB2 PHY until obusbc; see el2_usbpt_kick.c. */

#ifndef USBPT_PHYKICK_H
#define USBPT_PHYKICK_H

#include "types.h"

#define USBPT_PORTSC_CCS 0x1u /* current connect status */
#define USBPT_PORTSC_PR 0x10u /* port reset */

/* True when the USB2 PHY of the port is due a replay:
 *   - the USB2 root port went CCS 1 -> 0 (a disconnect) and has CCS 0 now, or
 *   - the USB3 root port went CCS 1 -> 0 and the USB2 root port has CCS 0.
 * Never while the USB2 root port has CCS 1 or is in reset (PR); the USB3 case also not while the USB3 root port is in reset. Called again with the first sample's prev and a fresh cur, it says whether the
 * port is still due (still empty, not in reset). */
bool usbpt_phykick_due(u32 prev1, u32 cur1, u32 prev2, u32 cur2);

/* When a request that is due at REQUEST_DUE runs, given the port's last kick at LAST (0: none yet): not before LAST + GAP_TICKS. A request inside the gap is
 * deferred to the end of it, never dropped; the poll then decides again on a fresh read. */
u64 usbpt_phykick_run_at(u64 request_due, u64 last, u64 gap_ticks);

#endif
