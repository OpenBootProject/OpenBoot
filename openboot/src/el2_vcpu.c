/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The pieces of the per-vCPU EL2 state that are pure or statically initialised, so the host tests link them (el2_vcpu.h). */

#include "el2_vcpu.h"

DECLARE_SPINLOCK(el2_vm_s2_lock)
DECLARE_SPINLOCK(el2_vm_proxy_lock)
DECLARE_SPINLOCK(el2_vm_vgic_lock)

struct el2_vcpu_sum el2_vcpu_sums[MAX_CPUS];
struct el2_vcpu_counts el2_vcpu_counts[MAX_CPUS];
struct el2_vcpu_regs el2_vcpu_regs_rows[MAX_CPUS];

void el2_vcpu_regs_publish(u32 idx, const struct el2_vcpu_regs *src)
{
    if (idx < MAX_CPUS)
        el2_vcpu_regs_write(&el2_vcpu_regs_rows[idx], src);
}

void el2_vcpu_sum_publish(const struct el2_vcpu *v, u64 mpidr)
{
    const struct el2_status *st = &v->status;
    u32 i = v->idx;
    struct el2_vcpu_sum s = {0};

    if (i >= MAX_CPUS)
        return;
    s.cpu = i;
    s.mpidr = mpidr;
    s.state = __atomic_load_n(&v->run, __ATOMIC_ACQUIRE);
    s.ticks = st->ticks;
    for (u32 c = 0; c < EL2_EXIT_CLASSES; c++)
        s.exits += st->exit_count[c];
    s.wfi = st->wfi_traps;
    s.sgi_tx = st->vgic_sgi_trap;
    s.sgi_rx = __atomic_load_n(&el2_vcpu_counts[i].sgi_rx, __ATOMIC_RELAXED);
    s.splits = v->vsplits;
    s.psci_on = __atomic_load_n(&el2_vcpu_counts[i].psci_on, __ATOMIC_RELAXED);
    s.last_esr = st->last_esr;
    s.split_ipa = v->split_ipa;
    s.split_esr = v->split_esr;
    s.sgi_lr = __atomic_load_n(&el2_vcpu_counts[i].sgi_lr, __ATOMIC_RELAXED);
    s.sgi_taken = __atomic_load_n(&el2_vcpu_counts[i].sgi_taken, __ATOMIC_RELAXED);
    s.ppi_cntv = st->vgic_ppi_inject_cntv;
    s.maint = st->vgic_maint_eoi + st->vgic_maint_uie + st->vgic_maint_lrenpie + st->vgic_maint_npie;
    s.mmio_w = st->vgic_mmio_write;
    s.isenabler0 = st->vgic_isenabler0;
    s.gpc = st->gexc.pc;
    s.gelr = st->gexc.elr;
    s.hint_wakes = __atomic_load_n(&el2_vcpu_counts[i].hint_wakes, __ATOMIC_RELAXED);
    s.pend_wakes = __atomic_load_n(&el2_vcpu_counts[i].pend_wakes, __ATOMIC_RELAXED);
    s.actlr = v->actlr;
    s.actlr_last_write = v->actlr_last_write;
    s.actlr_reads = v->actlr_reads;
    s.actlr_writes = v->actlr_writes;
    s.actlr_readback = v->actlr_readback;
    s.aidr = v->aidr;
    s.actlr_mask = v->actlr_mask;
    s.actlr_el2 = v->actlr_el2;
    s.actlr_el2_readback = v->actlr_el2_readback;
    s.actlr_el2_explicit_readback = v->actlr_el2_explicit_readback;
    s.actlr_refused = v->actlr_refused;
    el2_vcpu_sum_write(&el2_vcpu_sums[i], &s);
}

u32 el2_vcpus_extra(u32 cpus, u32 boot)
{
    if (cpus > MAX_CPUS)
        cpus = MAX_CPUS;
    return cpus - (boot < cpus ? 1 : 0);
}

bool el2_vcpus_fit(u64 base, u64 bytes, u64 win_base, u64 img_base, u64 img_size)
{
    return !(base & (SZ_16K - 1)) && el2_s2_pool_fits(base, bytes, win_base, img_base, img_size);
}

bool el2_fatal_latch_take(u32 *latch, u32 idx)
{
    u32 expected = 0;

    return __atomic_compare_exchange_n(latch, &expected, idx + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

bool el2_vcpus_all_halted(struct el2_vcpu *const *tbl, u32 n, u32 self)
{
    for (u32 i = 0; i < n; i++) {
        enum el2_vcpu_run run;

        if (i == self || !tbl[i])
            continue;
        run = __atomic_load_n(&tbl[i]->run, __ATOMIC_ACQUIRE);
        if ((run == EL2_VCPU_ON_PENDING || run == EL2_VCPU_ON || run == EL2_VCPU_WFI) &&
            !__atomic_load_n(&tbl[i]->halted, __ATOMIC_ACQUIRE))
            return false;
    }
    return true;
}

int el2_fatal_latch_owner(const u32 *latch)
{
    return (int)__atomic_load_n(latch, __ATOMIC_ACQUIRE) - 1;
}

void el2_vcpus_halt_others(struct el2_vcpu *const *tbl, u32 n, u32 self, void (*kick)(u32 cpu))
{
    for (u32 i = 0; i < n; i++) {
        if (i == self || !tbl[i])
            continue;
        __atomic_store_n(&tbl[i]->halt, 1, __ATOMIC_RELEASE);
        kick(i);
    }
}
