/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * GUEST_RESET_HOLD=1 (make flag, default off): a PSCI SYSTEM_RESET, SYSTEM_RESET2 or SYSTEM_OFF from the
 * EL1 guest (Windows, or UEFI's ResetSystem, which is the same hvc) does not reset the machine. EL2 prints
 * one console line and parks the guest, the debug core and its monitor go on. This is the pure part: which
 * x0 of an `hvc #0` is such a request, and the text of the line. The hold itself is in el2_guest.c.
 */

#ifndef GUEST_RESET_H
#define GUEST_RESET_H

#include "types.h"

enum guest_reset_kind {
    GUEST_RESET_NONE,
    GUEST_RESET_SYSTEM_RESET,
    GUEST_RESET_SYSTEM_RESET2,
    GUEST_RESET_SYSTEM_OFF,
};

/* x0 of an `hvc #0`: the kind of reset or power-off it asks for, SMC32 or SMC64 spelling, else NONE. */
enum guest_reset_kind guest_reset_classify(u64 x0);

/* "SYSTEM_RESET", "SYSTEM_RESET2", "SYSTEM_OFF"; "none" for NONE. */
const char *guest_reset_name(enum guest_reset_kind kind);

/*
 * The one console line, args: name, fid, x1, x2, x3, pc, lr (PSCI arguments; pc is the hvc instruction in
 * guest virtual addresses, lr is x30). The leading newline keeps it off a half-written console line.
 */
#define GUEST_RESET_LINE_FMT                                                                                   \
    "\n!!! EL2 GUEST RESET HOLD: %s fid=0x%lx x1=0x%lx x2=0x%lx x3=0x%lx pc=0x%lx lr=0x%lx guest parked\n"

#endif
