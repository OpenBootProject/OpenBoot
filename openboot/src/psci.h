/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef PSCI_H
#define PSCI_H

#include "types.h"

// PSCI conduit available to the OS (advertised in the UEFI handoff).
#define PSCI_CONDUIT_NONE 0
#define PSCI_CONDUIT_HVC  1

#define PSCI_VERSION_NUMBER 0x00010001U // PSCI 1.1

// Return codes (int32 in x0).
#define PSCI_RET_SUCCESS            0
#define PSCI_RET_NOT_SUPPORTED      (-1)
#define PSCI_RET_INVALID_PARAMETERS (-2)
#define PSCI_RET_DENIED             (-3)
#define PSCI_RET_ALREADY_ON         (-4)
#define PSCI_RET_ON_PENDING         (-5)
#define PSCI_RET_INTERNAL_FAILURE (-6)

// AFFINITY_INFO states (non-negative returns).
#define PSCI_AFFINITY_OFF        0
#define PSCI_AFFINITY_ON         1
#define PSCI_AFFINITY_ON_PENDING 2

// MIGRATE_INFO_TYPE values.
#define PSCI_TOS_NOT_PRESENT    0
#define PSCI_TOS_UP_CPU         1
#define PSCI_TOS_NOT_SUPPORTED  2

#define PSCI_MAX_CPUS 32

// Function ID base: SMC32 calls are 0x840000xx, SMC64 calls 0xC40000xx
// (bit 30 set). Anything else is not a PSCI function ID.
#define PSCI_FID_BASE          0x84000000U
#define PSCI_FID_NUMBER_MASK   0xFFFFU

#define PSCI_FID_NUMBER_VERSION          0x00
#define PSCI_FID_NUMBER_CPU_SUSPEND      0x01
#define PSCI_FID_NUMBER_CPU_OFF          0x02
#define PSCI_FID_NUMBER_CPU_ON           0x03
#define PSCI_FID_NUMBER_AFFINITY_INFO    0x04
#define PSCI_FID_NUMBER_MIGRATE          0x05
#define PSCI_FID_NUMBER_MIGRATE_INFO_TYPE 0x06
#define PSCI_FID_NUMBER_SYSTEM_OFF       0x08
#define PSCI_FID_NUMBER_SYSTEM_RESET     0x09
#define PSCI_FID_NUMBER_PSCI_FEATURES    0x0A
#define PSCI_FID_NUMBER_MEM_PROTECT      0x13
#define PSCI_FID_NUMBER_MEM_PROTECT_CHECK_RANGE 0x14

// Platform glue. All callbacks run in the EL2 HVC dispatcher context.
// cpu_on/cpu_off return 0 on success; cpu_off, system_reset and system_off
// must not return in firmware (returning is treated as an internal failure).
struct psci_ops {
    // Start (or redirect, if the CPU is parked) the given CPU so that it
    // enters `entry` with x0 = context_id. Success leaves the CPU ON_PENDING: a
    // platform that starts it at once calls psci_cpu_started(cpu) itself.
    int (*cpu_on)(u32 cpu, u64 entry, u64 context_id);
    // Park the calling CPU until a later cpu_on. `cpu` is the index of the
    // CPU executing the call.
    int (*cpu_off)(u32 cpu);
    int (*system_reset)(void);
    int (*system_off)(void);
};

void psci_init(u32 conduit, const struct psci_ops *ops);

u32 psci_conduit(void);
u32 psci_version(void);

// Register a CPU. mpidr carries AFF2:AFF1:AFF0 in bits [23:0]; anything
// outside that range is rejected (fail-closed). New CPUs start OFF.
int psci_register_cpu(u32 cpu, u64 mpidr);
// Forget one registered CPU (a released debug core that is reserved again, smp_reclaim_dbg).
void psci_unregister_cpu(u32 cpu);
// Mark the boot CPU (may not be turned off via PSCI).
int psci_set_boot_cpu(u32 cpu);
// Forget every registered CPU and the boot CPU (a guest re-registers its own set under its real MPIDRs).
void psci_clear_cpus(void);
// PSCI_FEATURES(CPU_ON): SUCCESS only when on. Default on; a one-CPU guest turns it off so it never tries to start another.
void psci_set_cpu_on_supported(bool on);

// ON_PENDING -> ON, called by the target core once it runs its guest (el2_vcpu_boot). CPU_ON leaves the state ON_PENDING on success;
// any other state is left alone.
void psci_cpu_started(u32 cpu);

bool psci_is_function_id(u64 function_id);

// Handle one PSCI call. `caller` is the CPU index of the calling PE
// (from TPIDR_EL2). Returns the value to place in x0. CPU_OFF,
// SYSTEM_RESET and SYSTEM_OFF do not return to the caller in firmware.
s64 psci_dispatch(u32 caller, u64 function_id, u64 a1, u64 a2, u64 a3);

#endif
