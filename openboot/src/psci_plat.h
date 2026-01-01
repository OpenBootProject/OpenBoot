/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef PSCI_PLAT_H
#define PSCI_PLAT_H

#include "types.h"

// Initialize the PSCI core on top of the spin-table SMP implementation.
// Conduit is HVC when running at EL2 (the only level that can intercept
// HVC), NONE otherwise. Idempotent.
void psci_plat_init(void);

// Switch the PSCI core to the ops of the EL1 guest under OpenBoot's EL2 (el2_smp.c): CPU_ON/CPU_OFF run EL1 vCPUs on their own cores.
// Called by uefi_prepare in EL1 mode after the guest's CPUs are registered.
void psci_plat_el2_guest(void);

// The guest's "up" sample for the failure counter (Am1.4): once the guest is seen up, the 60 s count starts. Called after each guest CPU_ON and from
// every vCPU's tick; cheap until the first hit.
void psci_plat_guest_sample(void);

#endif
