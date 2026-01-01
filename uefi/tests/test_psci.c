// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests for the PSCI 1.1 subset core (openboot/src/psci.c).
 *
 * The platform glue (smp/spin-table side) is replaced by stubs, so only the
 * state machine, MPIDR mapping and dispatch rules are exercised here.
 */

#include <assert.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../openboot/src/psci.h"

#define SMC32(x) (0x84000000U | (x))
#define SMC64(x) (0xC4000000U | (x))

// T6050-like topology: 3 clusters x 6 cores, boot CPU 0.
#define TEST_CPUS  18
#define TEST_BOOT  0

static int stub_cpu_on_count;
static int stub_cpu_on_last_cpu;
static uint64_t stub_cpu_on_last_entry;
static uint64_t stub_cpu_on_last_context;
static int stub_cpu_on_fail;

static int stub_cpu_off_count;
static int stub_cpu_off_last_cpu;
static int stub_cpu_off_park; // when true, simulates a park via longjmp
static jmp_buf stub_cpu_off_jmp;

static int stub_reset_count;
static jmp_buf stub_reset_jmp;
static int stub_off_count;
static jmp_buf stub_off_jmp;

static int stub_cpu_on(u32 cpu, u64 entry, u64 context_id)
{
    stub_cpu_on_count++;
    stub_cpu_on_last_cpu = (int)cpu;
    stub_cpu_on_last_entry = entry;
    stub_cpu_on_last_context = context_id;
    return stub_cpu_on_fail ? -1 : 0;
}

static int stub_cpu_off(u32 cpu)
{
    stub_cpu_off_count++;
    stub_cpu_off_last_cpu = (int)cpu;
    if (stub_cpu_off_park)
        longjmp(stub_cpu_off_jmp, 1);
    return 0;
}

static int stub_system_reset(void)
{
    stub_reset_count++;
    longjmp(stub_reset_jmp, 1);
    return 0;
}

static int stub_system_off(void)
{
    stub_off_count++;
    longjmp(stub_off_jmp, 1);
    return 0;
}

static const struct psci_ops test_ops = {
    .cpu_on = stub_cpu_on,
    .cpu_off = stub_cpu_off,
    .system_reset = stub_system_reset,
    .system_off = stub_system_off,
};

static void test_setup(void)
{
    stub_cpu_on_count = 0;
    stub_cpu_on_last_cpu = -1;
    stub_cpu_on_last_entry = 0;
    stub_cpu_on_last_context = 0;
    stub_cpu_on_fail = 0;
    stub_cpu_off_count = 0;
    stub_cpu_off_last_cpu = -1;
    stub_cpu_off_park = 0;
    stub_reset_count = 0;
    stub_off_count = 0;

    psci_init(PSCI_CONDUIT_HVC, &test_ops);
    for (int cpu = 0; cpu < TEST_CPUS; cpu++) {
        int cluster = cpu / 6;
        int core = cpu % 6;
        uint64_t mpidr = (uint64_t)core | ((uint64_t)cluster << 8);
        assert(psci_register_cpu((u32)cpu, mpidr) == 0);
    }
    assert(psci_set_boot_cpu(TEST_BOOT) == 0);
}

int main(void)
{
    // Registration rejects out-of-range MPIDRs (fail-closed).
    assert(psci_register_cpu(20, 0x1000000ULL) != 0);

    test_setup();

    // VERSION (both SMC32 and SMC64 spellings) and conduit advertisement.
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_VERSION), 0, 0, 0) == 0x00010001);
    assert(psci_dispatch(0, SMC64(PSCI_FID_NUMBER_VERSION), 0, 0, 0) == 0x00010001);
    assert(psci_conduit() == PSCI_CONDUIT_HVC);
    assert(psci_version() == 0x00010001U);

    // PSCI_FEATURES.
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_PSCI_FEATURES),
                         SMC32(PSCI_FID_NUMBER_CPU_ON), 0, 0) == PSCI_RET_SUCCESS);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_PSCI_FEATURES),
                         SMC32(PSCI_FID_NUMBER_VERSION), 0, 0) == PSCI_RET_SUCCESS);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_PSCI_FEATURES),
                         SMC32(PSCI_FID_NUMBER_CPU_SUSPEND), 0, 0) == PSCI_RET_NOT_SUPPORTED);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_PSCI_FEATURES),
                         SMC32(PSCI_FID_NUMBER_MEM_PROTECT), 0, 0) == PSCI_RET_NOT_SUPPORTED);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_PSCI_FEATURES),
                         0x840000FF, 0, 0) == PSCI_RET_NOT_SUPPORTED);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_PSCI_FEATURES),
                         0x12345678, 0, 0) == PSCI_RET_NOT_SUPPORTED);

    // CPU_SUSPEND / MEM_PROTECT / MIGRATE are not supported.
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_CPU_SUSPEND), 0, 0, 0) ==
           PSCI_RET_NOT_SUPPORTED);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_MEM_PROTECT), 0, 0, 0) ==
           PSCI_RET_NOT_SUPPORTED);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_MEM_PROTECT_CHECK_RANGE), 0, 0, 0) ==
           PSCI_RET_NOT_SUPPORTED);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_MIGRATE_INFO_TYPE), 0, 0, 0) ==
           PSCI_TOS_NOT_SUPPORTED);
    assert(psci_dispatch(0, SMC32(0x05), 0, 0, 0) == PSCI_RET_NOT_SUPPORTED); // MIGRATE
    assert(psci_dispatch(0, SMC32(0x07), 0, 0, 0) == PSCI_RET_NOT_SUPPORTED); // MIGRATE_INFO_CPU

    // AFFINITY_INFO: everything OFF except the boot CPU.
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_AFFINITY_INFO), 0, 0, 0) == PSCI_AFFINITY_ON);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_AFFINITY_INFO), 1, 0, 0) == PSCI_AFFINITY_OFF);
    assert(psci_dispatch(0, SMC64(PSCI_FID_NUMBER_AFFINITY_INFO), 0x105, 0, 0) ==
           PSCI_AFFINITY_OFF); // cluster 1 core 5
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_AFFINITY_INFO), 0x205, 0, 0) ==
           PSCI_AFFINITY_OFF); // cluster 2 core 5
    // Unknown MPIDR is rejected (fail-closed).
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_AFFINITY_INFO), 0x999, 0, 0) ==
           PSCI_RET_INVALID_PARAMETERS);
    // MPIDRs outside AFF2:AFF1:AFF0 are rejected.
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_AFFINITY_INFO), 0x1000000, 0, 0) ==
           PSCI_RET_INVALID_PARAMETERS);
    // Only affinity level 0 is tracked.
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_AFFINITY_INFO), 0, 1, 0) ==
           PSCI_RET_NOT_SUPPORTED);

    // CPU_ON with a valid MPIDR starts the CPU through the ops callback.
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_CPU_ON), 1, 0x1000, 0xDEAD) == PSCI_RET_SUCCESS);
    assert(stub_cpu_on_count == 1 && stub_cpu_on_last_cpu == 1);
    assert(stub_cpu_on_last_entry == 0x1000 && stub_cpu_on_last_context == 0xDEAD);
    // The target core has not entered its guest yet: ON_PENDING until it calls psci_cpu_started.
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_AFFINITY_INFO), 1, 0, 0) == PSCI_AFFINITY_ON_PENDING);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_CPU_ON), 1, 0x1000, 0xDEAD) == PSCI_RET_ON_PENDING);
    assert(stub_cpu_on_count == 1);
    psci_cpu_started(1);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_AFFINITY_INFO), 1, 0, 0) == PSCI_AFFINITY_ON);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_CPU_ON), 1, 0x1000, 0xDEAD) == PSCI_RET_ALREADY_ON);
    psci_cpu_started(1); // a second report changes nothing
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_AFFINITY_INFO), 1, 0, 0) == PSCI_AFFINITY_ON);
    psci_cpu_started(5); // an OFF core is not turned ON by a stray report
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_AFFINITY_INFO), 5, 0, 0) == PSCI_AFFINITY_OFF);
    // SMC64 spelling works too (cluster 1 core 2 = CPU index 8).
    assert(psci_dispatch(0, SMC64(PSCI_FID_NUMBER_CPU_ON), 0x102, 0x2000, 0xBEEF) ==
           PSCI_RET_SUCCESS);
    assert(stub_cpu_on_last_cpu == 8 && stub_cpu_on_last_entry == 0x2000 &&
           stub_cpu_on_last_context == 0xBEEF);

    psci_cpu_started(8);
    // Repeating CPU_ON on a running CPU is rejected; the callback is not called.
    int calls = stub_cpu_on_count;
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_CPU_ON), 1, 0x1000, 0) == PSCI_RET_ALREADY_ON);
    assert(stub_cpu_on_count == calls);

    // CPU_ON on the boot CPU reports ALREADY_ON without touching the hardware.
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_CPU_ON), 0, 0x1000, 0) == PSCI_RET_ALREADY_ON);

    // CPU_ON failure from the glue maps to INTERNAL_FAILURE and stays OFF.
    stub_cpu_on_fail = 1;
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_CPU_ON), 2, 0x1000, 0) ==
           PSCI_RET_INTERNAL_FAILURE);
    stub_cpu_on_fail = 0;
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_AFFINITY_INFO), 2, 0, 0) == PSCI_AFFINITY_OFF);

    // Unknown and malformed targets are rejected before any callback.
    calls = stub_cpu_on_count;
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_CPU_ON), 0x999, 0x1000, 0) ==
           PSCI_RET_INVALID_PARAMETERS);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_CPU_ON), 0x1000000, 0x1000, 0) ==
           PSCI_RET_INVALID_PARAMETERS);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_CPU_ON), 3, 0, 0) ==
           PSCI_RET_INVALID_PARAMETERS); // null entry point
    assert(stub_cpu_on_count == calls);

    // CPU_OFF parks the calling CPU; the state is OFF when the park lands.
    if (setjmp(stub_cpu_off_jmp) == 0) {
        stub_cpu_off_park = 1;
        psci_dispatch(1, SMC32(PSCI_FID_NUMBER_CPU_OFF), 0, 0, 0);
        assert(0 && "cpu_off should not return when parked");
    }
    stub_cpu_off_park = 0;
    assert(stub_cpu_off_count == 1 && stub_cpu_off_last_cpu == 1); // the stub park ran with cpu 1
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_AFFINITY_INFO), 1, 0, 0) == PSCI_AFFINITY_OFF);
    // CPU_ON on the parked CPU re-starts it through the same callback.
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_CPU_ON), 1, 0x3000, 0x1234) == PSCI_RET_SUCCESS);
    assert(stub_cpu_on_last_cpu == 1 && stub_cpu_on_last_entry == 0x3000);

    psci_cpu_started(1);
    // A glue cpu_off that returns is an internal failure; the CPU stays ON.
    assert(psci_dispatch(1, SMC32(PSCI_FID_NUMBER_CPU_OFF), 0, 0, 0) ==
           PSCI_RET_INTERNAL_FAILURE);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_AFFINITY_INFO), 1, 0, 0) == PSCI_AFFINITY_ON);

    // CPU_OFF from the boot CPU is denied.
    assert(psci_dispatch(TEST_BOOT, SMC32(PSCI_FID_NUMBER_CPU_OFF), 0, 0, 0) == PSCI_RET_DENIED);

    // SYSTEM_RESET/SYSTEM_OFF go through the reset stubs (noreturn on hw).
    if (setjmp(stub_reset_jmp) == 0) {
        psci_dispatch(0, SMC32(PSCI_FID_NUMBER_SYSTEM_RESET), 0, 0, 0);
        assert(0 && "system_reset should not return");
    }
    assert(stub_reset_count == 1);
    if (setjmp(stub_off_jmp) == 0) {
        psci_dispatch(0, SMC32(PSCI_FID_NUMBER_SYSTEM_OFF), 0, 0, 0);
        assert(0 && "system_off should not return");
    }
    assert(stub_off_count == 1);

    // The guest registers its vCPUs under their real MPIDRs (Aff2 carried): CPU_ON takes those and only those.
    test_setup();
    psci_clear_cpus();
    assert(psci_register_cpu(0, 0x040000) == 0);
    assert(psci_register_cpu(1, 0x040001) == 0);
    assert(psci_set_boot_cpu(0) == 0);
    assert(psci_dispatch(0, SMC64(PSCI_FID_NUMBER_CPU_ON), 0x040001, 0x10110000000ULL, 7) == PSCI_RET_SUCCESS);
    assert(stub_cpu_on_count == 1 && stub_cpu_on_last_cpu == 1);
    assert(stub_cpu_on_last_entry == 0x10110000000ULL && stub_cpu_on_last_context == 7);
    assert(psci_dispatch(0, SMC64(PSCI_FID_NUMBER_CPU_ON), 0x000001, 0x10110000000ULL, 7) ==
           PSCI_RET_INVALID_PARAMETERS); // the ADT formula's value is no CPU
    assert(psci_dispatch(0, SMC64(PSCI_FID_NUMBER_CPU_ON), 0x040002, 0x10110000000ULL, 7) ==
           PSCI_RET_INVALID_PARAMETERS); // a core the guest does not have
    assert(psci_dispatch(0, SMC64(PSCI_FID_NUMBER_AFFINITY_INFO), 0x040000, 0, 0) == PSCI_AFFINITY_ON);
    assert(stub_cpu_on_count == 1);

    // PSCI_FEATURES(CPU_ON) follows psci_set_cpu_on_supported; the other functions do not.
    psci_set_cpu_on_supported(false);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_PSCI_FEATURES), SMC32(PSCI_FID_NUMBER_CPU_ON), 0, 0) ==
           PSCI_RET_NOT_SUPPORTED);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_PSCI_FEATURES), SMC64(PSCI_FID_NUMBER_CPU_ON), 0, 0) ==
           PSCI_RET_NOT_SUPPORTED);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_PSCI_FEATURES), SMC32(PSCI_FID_NUMBER_VERSION), 0, 0) ==
           PSCI_RET_SUCCESS);
    psci_set_cpu_on_supported(true);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_PSCI_FEATURES), SMC32(PSCI_FID_NUMBER_CPU_ON), 0, 0) ==
           PSCI_RET_SUCCESS);

    // psci_clear_cpus forgets the boot CPU too: CPU_OFF of cpu 0 is no longer DENIED as the boot CPU.
    psci_clear_cpus();
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_CPU_ON), 0x040001, 0x1000, 0) == PSCI_RET_INVALID_PARAMETERS);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_CPU_OFF), 0, 0, 0) == PSCI_RET_INVALID_PARAMETERS);

    test_setup();

    // A null ops table fails closed.
    psci_init(PSCI_CONDUIT_HVC, NULL);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_CPU_ON), 5, 0x1000, 0) ==
           PSCI_RET_INTERNAL_FAILURE);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_SYSTEM_RESET), 0, 0, 0) ==
           PSCI_RET_INTERNAL_FAILURE);

    // With no conduit, everything is NOT_SUPPORTED and no version is advertised.
    test_setup();
    psci_init(PSCI_CONDUIT_NONE, &test_ops);
    assert(psci_version() == 0);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_VERSION), 0, 0, 0) ==
           PSCI_RET_NOT_SUPPORTED);
    assert(psci_dispatch(0, SMC32(PSCI_FID_NUMBER_CPU_ON), 1, 0x1000, 0) ==
           PSCI_RET_NOT_SUPPORTED);

    // Garbage function IDs are not PSCI calls.
    assert(!psci_is_function_id(0));
    assert(!psci_is_function_id(0x84000000ULL << 32));
    assert(!psci_is_function_id(0x94000000));
    assert(!psci_is_function_id(0x40000000));
    assert(psci_is_function_id(SMC32(PSCI_FID_NUMBER_CPU_ON)));
    assert(psci_is_function_id(SMC64(PSCI_FID_NUMBER_CPU_ON)));
    assert(psci_dispatch(0, 0x12345678, 0, 0, 0) == PSCI_RET_NOT_SUPPORTED);

    puts("OpenBoot PSCI core tests OK");
    return 0;
}
