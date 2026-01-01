/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "psci.h"

#define PSCI_CPU_STATE_OFF        0
#define PSCI_CPU_STATE_ON         1
#define PSCI_CPU_STATE_ON_PENDING 2

#define PSCI_AFFINITY_MASK 0xFFFFFFULL

static u32 psci_conduit_state = PSCI_CONDUIT_HVC;
static const struct psci_ops *psci_ops;
static u8 psci_cpu_state[PSCI_MAX_CPUS];
static u64 psci_cpu_mpidr[PSCI_MAX_CPUS];
static bool psci_cpu_valid[PSCI_MAX_CPUS];
static u32 psci_boot_cpu = ~0U;
static bool psci_cpu_on_supported = true;

static int psci_find_cpu(u64 mpidr)
{
    mpidr &= PSCI_AFFINITY_MASK;
    for (u32 cpu = 0; cpu < PSCI_MAX_CPUS; cpu++) {
        if (psci_cpu_valid[cpu] && psci_cpu_mpidr[cpu] == mpidr)
            return (int)cpu;
    }
    return -1;
}

void psci_init(u32 conduit, const struct psci_ops *ops)
{
    psci_conduit_state = conduit;
    psci_ops = ops;
}

u32 psci_conduit(void)
{
    return psci_conduit_state;
}

u32 psci_version(void)
{
    if (psci_conduit_state == PSCI_CONDUIT_NONE)
        return 0;
    return PSCI_VERSION_NUMBER;
}

int psci_register_cpu(u32 cpu, u64 mpidr)
{
    if (cpu >= PSCI_MAX_CPUS || (mpidr & ~PSCI_AFFINITY_MASK))
        return -1;
    psci_cpu_valid[cpu] = true;
    psci_cpu_mpidr[cpu] = mpidr & PSCI_AFFINITY_MASK;
    psci_cpu_state[cpu] = PSCI_CPU_STATE_OFF;
    return 0;
}

void psci_unregister_cpu(u32 cpu)
{
    if (cpu >= PSCI_MAX_CPUS)
        return;
    psci_cpu_valid[cpu] = false;
    psci_cpu_mpidr[cpu] = 0;
    psci_cpu_state[cpu] = PSCI_CPU_STATE_OFF;
}

void psci_clear_cpus(void)
{
    for (u32 cpu = 0; cpu < PSCI_MAX_CPUS; cpu++) {
        psci_cpu_valid[cpu] = false;
        psci_cpu_mpidr[cpu] = 0;
        psci_cpu_state[cpu] = PSCI_CPU_STATE_OFF;
    }
    psci_boot_cpu = ~0U;
}

void psci_set_cpu_on_supported(bool on)
{
    psci_cpu_on_supported = on;
}

int psci_set_boot_cpu(u32 cpu)
{
    if (cpu >= PSCI_MAX_CPUS || !psci_cpu_valid[cpu])
        return -1;
    psci_boot_cpu = cpu;
    psci_cpu_state[cpu] = PSCI_CPU_STATE_ON;
    return 0;
}

bool psci_is_function_id(u64 function_id)
{
    if (function_id >> 32)
        return false;
    u32 fid = (u32)function_id;
    fid &= ~0x40000000U; // SMC64 spelling
    // Top byte 0x84 (fast call, OEN 0) and the middle byte must be zero;
    // the function number is bits [15:0].
    return (fid & 0xFFFF0000U) == PSCI_FID_BASE;
}

static s64 psci_cpu_on(u64 target_mpidr, u64 entry, u64 context_id)
{
    if (target_mpidr & ~PSCI_AFFINITY_MASK)
        return PSCI_RET_INVALID_PARAMETERS;
    if (!entry)
        return PSCI_RET_INVALID_PARAMETERS;

    int cpu = psci_find_cpu(target_mpidr);
    if (cpu < 0)
        return PSCI_RET_INVALID_PARAMETERS; // fail-closed on unknown MPIDR

    /* Claim the core: OFF -> ON_PENDING in one step, so two vCPUs asking for the same core start it once. */
    u8 expected = PSCI_CPU_STATE_OFF;
    if (!__atomic_compare_exchange_n(&psci_cpu_state[cpu], &expected, PSCI_CPU_STATE_ON_PENDING, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return expected == PSCI_CPU_STATE_ON ? PSCI_RET_ALREADY_ON : PSCI_RET_ON_PENDING;

    if (!psci_ops || !psci_ops->cpu_on || psci_ops->cpu_on((u32)cpu, entry, context_id)) {
        __atomic_store_n(&psci_cpu_state[cpu], PSCI_CPU_STATE_OFF, __ATOMIC_RELEASE);
        return PSCI_RET_INTERNAL_FAILURE;
    }
    /* Left ON_PENDING: the target core says ON itself (psci_cpu_started) once it is in its guest. It may already have. */
    return PSCI_RET_SUCCESS;
}

void psci_cpu_started(u32 cpu)
{
    u8 expected = PSCI_CPU_STATE_ON_PENDING;

    if (cpu < PSCI_MAX_CPUS)
        __atomic_compare_exchange_n(&psci_cpu_state[cpu], &expected, PSCI_CPU_STATE_ON, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE);
}

static s64 psci_cpu_off(u32 caller)
{
    if (caller == psci_boot_cpu)
        return PSCI_RET_DENIED;
    if (caller >= PSCI_MAX_CPUS || !psci_cpu_valid[caller])
        return PSCI_RET_INVALID_PARAMETERS;

    __atomic_store_n(&psci_cpu_state[caller], PSCI_CPU_STATE_OFF, __ATOMIC_RELEASE);
    // In firmware cpu_off parks the calling CPU and never returns. If the
    // callback returns at all (stub or platform bug), treat it as an
    // internal failure and restore the previous state.
    if (!psci_ops || !psci_ops->cpu_off) {
        psci_cpu_state[caller] = PSCI_CPU_STATE_ON;
        return PSCI_RET_INTERNAL_FAILURE;
    }
    psci_ops->cpu_off(caller);
    psci_cpu_state[caller] = PSCI_CPU_STATE_ON;
    return PSCI_RET_INTERNAL_FAILURE;
}

static s64 psci_affinity_info(u64 target_mpidr, u64 lowest_affinity_level)
{
    if (target_mpidr & ~PSCI_AFFINITY_MASK)
        return PSCI_RET_INVALID_PARAMETERS;
    // Only affinity level 0 (individual PEs) is tracked.
    if (lowest_affinity_level != 0)
        return PSCI_RET_NOT_SUPPORTED;

    int cpu = psci_find_cpu(target_mpidr);
    if (cpu < 0)
        return PSCI_RET_INVALID_PARAMETERS; // fail-closed on unknown MPIDR

    switch (__atomic_load_n(&psci_cpu_state[cpu], __ATOMIC_ACQUIRE)) {
        case PSCI_CPU_STATE_ON:
            return PSCI_AFFINITY_ON;
        case PSCI_CPU_STATE_ON_PENDING:
            return PSCI_AFFINITY_ON_PENDING;
        default:
            return PSCI_AFFINITY_OFF;
    }
}

static s64 psci_features(u64 function_id)
{
    if (!psci_is_function_id(function_id))
        return PSCI_RET_NOT_SUPPORTED;
    switch ((u32)function_id & PSCI_FID_NUMBER_MASK) {
        case PSCI_FID_NUMBER_CPU_ON:
            return psci_cpu_on_supported ? PSCI_RET_SUCCESS : PSCI_RET_NOT_SUPPORTED;
        case PSCI_FID_NUMBER_VERSION:
        case PSCI_FID_NUMBER_CPU_OFF:
        case PSCI_FID_NUMBER_AFFINITY_INFO:
        case PSCI_FID_NUMBER_MIGRATE_INFO_TYPE:
        case PSCI_FID_NUMBER_SYSTEM_OFF:
        case PSCI_FID_NUMBER_SYSTEM_RESET:
        case PSCI_FID_NUMBER_PSCI_FEATURES:
            return PSCI_RET_SUCCESS;
        default:
            return PSCI_RET_NOT_SUPPORTED;
    }
}

static s64 psci_system_reset(void)
{
    if (!psci_ops || !psci_ops->system_reset || psci_ops->system_reset())
        return PSCI_RET_INTERNAL_FAILURE;
    return PSCI_RET_SUCCESS; // unreachable in firmware
}

static s64 psci_system_off(void)
{
    if (!psci_ops || !psci_ops->system_off || psci_ops->system_off())
        return PSCI_RET_INTERNAL_FAILURE;
    return PSCI_RET_SUCCESS; // unreachable in firmware
}

s64 psci_dispatch(u32 caller, u64 function_id, u64 a1, u64 a2, u64 a3)
{
    if (!psci_is_function_id(function_id))
        return PSCI_RET_NOT_SUPPORTED;
    if (psci_conduit_state == PSCI_CONDUIT_NONE)
        return PSCI_RET_NOT_SUPPORTED;

    switch ((u32)function_id & PSCI_FID_NUMBER_MASK) {
        case PSCI_FID_NUMBER_VERSION:
            return PSCI_VERSION_NUMBER;
        case PSCI_FID_NUMBER_CPU_SUSPEND:
            return PSCI_RET_NOT_SUPPORTED;
        case PSCI_FID_NUMBER_CPU_OFF:
            return psci_cpu_off(caller);
        case PSCI_FID_NUMBER_CPU_ON:
            return psci_cpu_on(a1, a2, a3);
        case PSCI_FID_NUMBER_AFFINITY_INFO:
            return psci_affinity_info(a1, a2);
        case PSCI_FID_NUMBER_MIGRATE_INFO_TYPE:
            return PSCI_TOS_NOT_SUPPORTED;
        case PSCI_FID_NUMBER_SYSTEM_OFF:
            return psci_system_off();
        case PSCI_FID_NUMBER_SYSTEM_RESET:
            return psci_system_reset();
        case PSCI_FID_NUMBER_PSCI_FEATURES:
            return psci_features(a1);
        case PSCI_FID_NUMBER_MEM_PROTECT:
        case PSCI_FID_NUMBER_MEM_PROTECT_CHECK_RANGE:
            return PSCI_RET_NOT_SUPPORTED;
        default:
            return PSCI_RET_NOT_SUPPORTED;
    }
}
