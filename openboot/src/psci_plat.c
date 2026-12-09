/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "dbg/dbg_config.h" /* AGX_GUEST: defined only via build/dbg_cfg.h */
#ifdef TB_SVC_PWR
#include "tbsvc/tbsvc_pwr_el2.h"
#endif
#include "psci_plat.h"
#include "boot_fail.h"
#include "el2_guest.h"
#include "cpu_regs.h"
#include "el2_smp.h"
#include "psci.h"
#include "smc_restart.h"
#include "smp.h"
#include "utils.h"
#ifdef AGX_GUEST
#include "el2_agx_guest.h"
#endif

static int psci_plat_cpu_on(u32 cpu, u64 entry, u64 context_id)
{
    int rc = smp_psci_cpu_on((int)cpu, entry, context_id);

    // The core is redirected to run `entry` itself, nobody reports it later: ON at once, as before CPU_ON became ON_PENDING.
    if (!rc)
        psci_cpu_started(cpu);
    return rc;
}

static int psci_plat_cpu_off(u32 cpu)
{
    // Never returns to the EL1 caller: redirect the exception return to the
    // park loop, which spins at EL2 until a later CPU_ON re-targets this PE.
    UNUSED(cpu);
    msr(SPSR_EL2, 0x3c9); // EL2h, DAIF masked
    msr(ELR_EL2, (u64)smp_psci_park_this_cpu);
    sysop("isb");
    return 0; // unreachable; the dispatcher's return lands in the park loop
}

static bool g_el2_guest;
static u64 g_up_ticks; // get_ticks() when the guest was first seen up (kernel vector base, all but one CPU on); 0 until then

// "Windows was up for 60 s" (design Am1.4): the clean end of a boot that earlier failed. The first sample that finds the guest up is the start; it is
// taken after each CPU_ON of the guest and on every vCPU's 10 ms tick (el2_guest.c), because the last CPU_ONs can still be pending when their call ends
// and a one-vCPU guest makes none. A guest that never showed it is never counted as up.
static bool guest_up_60s(void)
{
    u64 up = __atomic_load_n(&g_up_ticks, __ATOMIC_RELAXED);

    return up && ticks_to_msecs(get_ticks() - up) >= 60000;
}

void psci_plat_guest_sample(void)
{
    u64 none = 0;

    if (!__atomic_load_n(&g_up_ticks, __ATOMIC_RELAXED) && el2_guest_kernel_up())
        __atomic_compare_exchange_n(&g_up_ticks, &none, get_ticks(), false, __ATOMIC_RELAXED, __ATOMIC_RELAXED); /* the first core's sample stands */
}

static int psci_plat_el2_cpu_on(u32 cpu, u64 entry, u64 context_id)
{
    int rc = el2_smp_cpu_on(cpu, entry, context_id);

    psci_plat_guest_sample();
    return rc;
}

static int psci_plat_system_reset(void)
{
    // No warm/cold distinction at this level (SYSTEM_RESET2 is not implemented: NOT_SUPPORTED). The clear is an NVRAM write of seconds: the guest fatal latch is
    // taken first (as SYSTEM_OFF does), so a fatal on another vCPU parks there instead of writing the same bank, and the other vCPUs are halted while this one writes.
    // The guest's restart is the platform's own: PMU boot_stage, SMC MBSE rest + phra, and the watchdog only as the fallback (smc_restart.h; SMC_RESTART=0: the watchdog alone).
#ifdef AGX_GUEST
    el2_agx_guest_reset_note(AGX_GRESET_REQ_RESET); /* task H: a guest that owns the GPU gets a whole-machine reset, which is what this path already is: one line */
#endif
    if (g_el2_guest) {
        el2_guest_stop_others();
        boot_fail_clear_lastfail(guest_up_60s());
        platform_restart();
    }
    flush_and_reboot();
}

static int psci_plat_system_off(void)
{
    // There is no true poweroff path yet (uefi/notes/psci.md): "Shut down" must not restart the machine into Windows (O11), so it parks on a
    // panel that says to hold the power button, with no restart. The guest's other vCPUs are halted first.
#ifdef AGX_GUEST
    el2_agx_guest_reset_note(AGX_GRESET_REQ_OFF); /* task H: one line; the panel and park below are unchanged */
#endif
    if (g_el2_guest) {
        el2_guest_stop_others();
        boot_fail_clear_lastfail(guest_up_60s());
    }
#ifdef AGX_GUEST
    /* task guest-reset: a guest that owns the GPU must not leave it running behind a parked panel (power-off was only the power button): the same whole-machine reset
     * as SYSTEM_RESET, via the watchdog (flush_and_reboot), not platform_restart(): the WDT path is proven to return to the OpenBoot hold with the GPU firmware live or quiesced (hardware runs gr-1..gr-4). */
    if (g_el2_guest && el2_agx_guest_owns_gpu())
        flush_and_reboot();
#endif
#ifdef TB_SVC_PWR
    if (g_el2_guest)
        tbsvc_pwr_el2_park("system-off"); /* the guest is gone: no ACIO M3 left DMAing into its RAM behind the parked panel */
#endif
    el2_shutdown_panel_park();
}

static const struct psci_ops psci_plat_ops = {
    .cpu_on = psci_plat_cpu_on,
    .cpu_off = psci_plat_cpu_off,
    .system_reset = psci_plat_system_reset,
    .system_off = psci_plat_system_off,
};

// The EL1 guest under OpenBoot's EL2: CPU_ON posts the vCPU boot to the target core, CPU_OFF stops the calling vCPU (el2_smp.c).
static const struct psci_ops psci_plat_el2_guest_ops = {
    .cpu_on = psci_plat_el2_cpu_on,
    .cpu_off = el2_smp_cpu_off,
    .system_reset = psci_plat_system_reset,
    .system_off = psci_plat_system_off,
};

void psci_plat_el2_guest(void)
{
    g_el2_guest = true;
    psci_init(PSCI_CONDUIT_HVC, &psci_plat_el2_guest_ops);
}

void psci_plat_init(void)
{
    if (in_el2())
        psci_init(PSCI_CONDUIT_HVC, &psci_plat_ops);
    else
        psci_init(PSCI_CONDUIT_NONE, NULL);
    smp_psci_register_all();
}
