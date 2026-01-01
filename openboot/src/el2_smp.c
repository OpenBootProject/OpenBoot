// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * PSCI CPU_ON / CPU_OFF for the EL1 guest's vCPUs (design section 4). A vCPU is a core of the guest's list (the alive prefix below the
 * held cores): CPU_ON posts el2_vcpu_boot to the target through the spin table, the target prepares its vCPU and enters the guest;
 * CPU_OFF puts the core's host state back and parks it, where a later CPU_ON finds it. Nothing here prints: the guest is running.
 * The fatal latch is el2_guest.c's (el2_fatal): the first fatal on any vCPU halts the others.
 */

#include "el2_smp.h"
#include "cpu_regs.h"
#include "el2_guest.h"
#include "el2_stage2.h"
#include "el2_vcpu.h"
#include "el2_vgic.h"
#include "psci.h"
#include "smp.h"
#include "uefi_launch.h"
#include "utils.h"

int el2_smp_cpu_on(u32 cpu, u64 entry, u64 ctx)
{
    if (cpu >= el2_guest_cpus() || cpu >= MAX_CPUS || !el2_vcpu_ptr[cpu] || !smp_is_alive((int)cpu) || !el2_s2_in_dram(entry))
        return -1;
    /* The bank is cleared here, before the vCPU is claimed for the start and not by the target when it starts: an SGI or a GICR write that
     * another vCPU makes after this call is kept; the target's CPU_OFF tail does the same reset for itself. */
    el2_vgic_vcpu_reset_for(cpu);
    /* ordered before the post: from here the fatal latch's owner waits for this vCPU's halt acknowledgement, and no doorbell IPI goes to it */
    __atomic_store_n(&el2_vcpu_ptr[cpu]->run, EL2_VCPU_ON_PENDING, __ATOMIC_RELEASE);
    __atomic_fetch_add(&el2_vcpu_counts[cpu].psci_on, 1, __ATOMIC_RELAXED);
    /* no publish of the target's row here: it may still be finishing its own CPU_OFF tail (run goes OFF first), and a row has one writer */
    smp_post((int)cpu, (void *)el2_vcpu_boot, entry, ctx);
    return 0;
}

void __attribute__((noreturn)) el2_vcpu_boot(u64 entry, u64 ctx, u64 a2, u64 a3)
{
    u32 cpu = (u32)mrs(TPIDR_EL2);
    struct el1_entry_regs e;

    (void)a2;
    (void)a3;
    msr(DAIF, 0xf << 6);
    /* The spin-table wait loops clear their slot only when the posted function returns, and this one does not: a stale target
     * would run again from the park loop after a CPU_OFF. The IPI that woke the core is acknowledged here for the same reason. */
    smp_target_done();
    smp_ipi_ack();
    el1_cpu_on_regs_for(entry, ctx, (u64)_el1_vectors_start, &e);
    /* the registers of the guest for this core: its own MIDR, the MPIDR of its vCPU number, the PSCI entry state; the vGIC side and the
     * host state it will put back on CPU_OFF are saved in the same call */
    el2_vcpu_prepare(&e);
    if (el2_vm.vector_catch)
        el2_guest_catch_vectors();
    el2_guest_arm_tick();
    el2_vcpu_ptr[cpu]->run = EL2_VCPU_ON;
    el2_vcpu_sum_publish(el2_vcpu_ptr[cpu], el2_vm.mpidr[cpu]);
    psci_cpu_started(cpu);
    el2_halt_park_if_halted(); /* a fatal elsewhere since the post: its kick was consumed by smp_ipi_ack above */
    el2_guest_enter();
}

int el2_smp_cpu_off(u32 cpu)
{
    (void)cpu;
    /* the tick would stay pending on a parked core; the vGIC's ICH En goes off inside restore_host */
    struct el2_vcpu *v = el2_this_vcpu();

    msr_sync(SYS_CNTHP_CTL_EL2, 0);
    __atomic_store_n(&v->run, EL2_VCPU_OFF, __ATOMIC_RELEASE); /* no more doorbell IPIs to this core */
    sysop("dsb ish");
    /* The guest's own timers on this core go quiet and the vCPU forgets its redistributor bank (a pended SGI, enables), its timer state and
     * its wake hint: the next CPU_ON starts it as a fresh vCPU (the CPU_ON caller resets again, el2_vgic_vcpu_reset_for, for an SGI pended while it was off). */
    msr(CNTV_CTL_EL02, 0);
    msr(CNTP_CTL_EL02, 0);
    v->vtimer = (struct el2_vtimer){0};
    v->timer_gic = false;
    el2_vgic_vcpu_reset();
    el2_guest_restore_host();
    el2_vcpu_sum_publish(v, el2_vm.mpidr[v->idx]);
    smp_psci_park_this_cpu();
}
