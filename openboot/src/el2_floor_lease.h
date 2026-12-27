/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The EL2 side of the GPU clock-floor lease (SMC_TELEM=1 images; the rules are floor_lease.h): the lock, the clock, the GPU reading of the telemetry page, the thermal
 * guard's page, and the one 32-bit store of 0. Nothing here acts until the guest's GPU driver registers. */
#ifndef EL2_FLOOR_LEASE_H
#define EL2_FLOOR_LEASE_H

#include "types.h"

/* Main core, before the guest is entered: the driver's persistent pool, the only range an address may come from. 0, 0: every registration is refused. */
void el2_floor_lease_prepare(u64 pool, u64 len);
/* struct floor_lease for the mailbox (`monitor power`). */
u64 el2_floor_lease_addr(void);
/* The hypercall EL2_HVC_FID_GPU_FLOOR (any vCPU): x1 = op, x2, x3 as enum fl_op says; returns x0. Prints nothing. */
u64 el2_floor_lease_hvc(u64 op, u64 a, u64 b);
/* Every vCPU's EL2 tick: one core every FLOOR_TICK_MS looks at a held lease, or at a registered word without one. */
void el2_floor_lease_tick(u64 now_ms);
/* A path on which the guest does not come back; may be called again and again. */
void el2_floor_lease_park(void);
/* The deferred console line after EL2 wrote a 0 (the guard host's notes drain). */
void el2_floor_lease_notes(void);

#endif
