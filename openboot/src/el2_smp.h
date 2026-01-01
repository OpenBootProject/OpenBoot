/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* PSCI CPU_ON / CPU_OFF for the EL1 guest's vCPUs: each runs on its own core, posted through the spin table. */

#ifndef EL2_SMP_H
#define EL2_SMP_H

#include "types.h"

/* psci op: start vCPU `cpu` at `entry` with x0 = ctx. -1 for a core that is not a guest cpu, not alive, or an entry outside guest DRAM.
 * Posts el2_vcpu_boot to the core and returns; never starts a core (smp_start_cpu), the guest's cores are already up. */
int el2_smp_cpu_on(u32 cpu, u64 entry, u64 ctx);

/* psci op: stop the calling vCPU. Puts the core's host state back (el2_guest_restore_host: ICH off, HCR, VBAR, ...), stops its tick,
 * and parks it in the spin-table wait loop, where a later CPU_ON posts el2_vcpu_boot again. Does not return. */
int el2_smp_cpu_off(u32 cpu);

/* Runs on the target core through the spin table: prepares the vCPU (own MIDR and MPIDR, the PSCI entry state, the vGIC side), arms the
 * tick, says ON to the PSCI core and enters the guest. Does not return. */
void __attribute__((noreturn)) el2_vcpu_boot(u64 entry, u64 ctx, u64 a2, u64 a3);

#endif
