/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The EL2 state of the guest, split the way design section 3 says: what belongs to one virtual CPU (struct el2_vcpu, one per
 * guest core, reached through TPIDR_EL2) and what belongs to the VM (struct el2_vm, one, with its locks). TPIDR_EL2 holds the
 * ADT cpu index of the core (smp.c), el2_vcpu_ptr[] is indexed by it. The boot core's vCPU is the static `el2_state`, so the
 * debug mailbox, the selftests and `ichprobe` keep finding it where they always did; the other vCPUs (i < guest_cpus) are
 * carved from one heap block that uefi_prepare reserves and checks against the guest's window (el2_guest_vcpus_reserve), so the
 * launch allocates nothing (el2_vm_alloc_vcpus only fills the table).
 *
 * Layout: the members el2_guest_asm.S reaches by offset come first (EL2_STATE_*, checked in el2_guest.c), then the scalars,
 * the status page and the PC sampler, and the EL2 stack last, so no offset the assembly needs grows with the status page.
 */

#ifndef EL2_VCPU_H
#define EL2_VCPU_H

#include "el2_guest.h"
#include "el2_stage2.h"
#include "el2_vcpu_regs.h"
#include "el2_vcpu_sum.h"
#include "el2_vgic.h"
#include "smp_asm.h" /* MAX_CPUS */
#include "types.h"
#include "utils.h" /* spinlock_t */
#include "vgic.h"

/* The run state of a vCPU. Zero is off, so a zeroed vCPU is a vCPU that was never started. */
enum el2_vcpu_run {
    EL2_VCPU_OFF,        /* never started, or stopped by CPU_OFF */
    EL2_VCPU_ON_PENDING, /* CPU_ON accepted, the core has not entered the guest yet */
    EL2_VCPU_ON,         /* running in the guest, or handling one of its exits */
    EL2_VCPU_WFI,        /* held at EL2 for a trapped WFI */
    EL2_VCPU_PARKED,     /* dead: the fatal latch (or a park loop) has it */
};

struct el2_vcpu {
    /* by offset from the assembly: the frame of the latest guest exception, then the selftest's return state */
    struct el2_frame frame;
    u64 host_sp, host_regs[12]; /* el2_guest_run only: its caller's SP and x19..x30, else 0 */

    u32 idx;                /* the vCPU number: the vGIC model's cpu, 0 for the boot vCPU and every selftest */
    enum el2_vcpu_run run;
    /* From el2_guest_prepare to el2_guest_restore_host or el2_fatal. UEFI maps the log ring uncached while EL2 maps it
     * write-back, and an EL2 FIQ can land in the middle of an OpenBootLogLib write: EL2 stays silent until the guest is
     * dead (spec 5.5). */
    bool guest_live;
    /* (the two bytes after guest_live fill the padding before the pointer: the layout of the members behind them is unchanged) */
    /* The halt's acknowledgement: set by halt_park when this vCPU has stopped (release), so the latch's owner can wait for every running vCPU to
     * stop before it prints. Zero after el2_vm_alloc_vcpus. */
    u8 halted;
    /* "The model may have something for this vCPU": set (release) by whoever pends an interrupt for it from another core (an SGI, a
     * write into its GICR frame, a GICD write that wakes it) before the doorbell, taken (exchanged to 0) by the WFI wait, which then
     * asks the model once. It keeps an idle vCPU from taking the vGIC lock and scanning the model on every pass. */
    u8 wake_hint;
    const char *fatal_text; /* the one extra line of the fatal dump (a reason without a status field), or NULL */
    /* Set by the vCPU that won the fatal latch (el2_vcpus_halt_others) and then kicked with an IPI: this vCPU's next EL2 entry parks
     * with DAIF masked and prints nothing. Read and written atomically; zero (a vCPU never halted) after el2_vm_alloc_vcpus. */
    u32 halt;

    /* What el2_guest_restore_host puts back. */
    struct {
        u64 hcr, cnthctl, hacr, vbar, sprr_config, hfgitr, hfgwtr, actlr;
        bool sprr_saved;
    } host; /* host.actlr is the EL2-bank ACTLR saved at prepare (read through ACTLR_EL1 at EL2/E2H=1), put back at the restore */

    /* TSO_GUEST: the guest EL1-bank shadow (intended value the trapped MRS/MSR see), its read-back through ACTLR_EL12,
     * the last raw MSR value, and trapped MRS/MSR counts. Zero when off. */
    u64 actlr, actlr_last_write, actlr_reads, actlr_writes, actlr_readback;
    /* TSO_GUEST H2: the core's AIDR_EL1 (read per vCPU), the selected cumulative mask, the EL2-bank intended value
     * and its actual read-back (through ACTLR_EL1, the same name the write used), and actlr_refused (enum
     * el2_tso_refusal: 0 the write ran; else no write happens and the code says why). Zero when off. */
    u64 aidr, actlr_mask, actlr_el2, actlr_el2_readback, actlr_refused;
    /* The third actual read-back REPORT H2-3 requires, at the initial apply and every full re-entry: the explicit
     * SYS_ACTLR_EL2 encoding, distinct from the ACTLR_EL1-name read-back. Zero when off. */
    u64 actlr_el2_explicit_readback;
    /* An H2 EL2-bank write was actually attempted for this vCPU (struct el2_tso_apply_state): only then does
     * el2_guest_restore_host write the bank back — a vCPU refused before any attempt never touched it. */
    bool h2_actlr_attempted;

    /* The guest timer: its state machine and the VM_TMR_FIQ_ENA_EL2 value that lets it through. */
    struct el2_vtimer vtimer;
    u64 vm_tmr_on;
    /* From the first Windows GIC access on: both timers are vGIC PPI lines, VI and FIQ_DONE retired, and the world switch
     * owns VM_TMR_FIQ_ENA_EL2 (spec 6.5). */
    bool timer_gic;

    /* Stage-2 splits: the translation-fault retries of this vCPU, and what it split itself (the VM totals are in el2_vm). */
    struct el2_s2_retry s2_retry;
    u64 vsplits, split_ipa, split_esr;

    /* Physical IRQs in a row that were not expected maintenance, since the latest sync exit. */
    u32 irq_streak;
    /* CNTPCT from which the sync vector's fast paths decline and the exit takes the full path (el2_fast_bound_ticks): set at every slow exit's entry
     * to the guest, so duties that ride on slow exits (the NVMe completion poll, the vGIC refill) are never more than the bound late. 0 until the first. */
    u64 fast_deadline;
    /* The instrumentation of the status page (spec 9): the open exit between the world switch's exit and entry hooks, the
     * time a WFI wait took inside it, and the cumulative snapshot of the previous one-second sample. */
    bool exit_open;
    enum el2_exit_class exit_cls;
    u64 exit_t0, wfi_idle;
    struct el2_sec_rec sec_prev;

    struct el2_vgic_vcpu vg;

    /* the big members, last */
    struct el2_status status;
    volatile OPENBOOT_PC_SAMPLER pcs;
    u8 stack[0x10000] ALIGNED(16);
} ALIGNED(SZ_16K);

/* Records one stage-2 split this vCPU took: the count, and the IPA and ESR of the fault, so a split seen in a
 * VM-global counter can be told to a core. */
static inline void el2_vcpu_note_split(struct el2_vcpu *v, u64 ipa, u64 esr)
{
    v->vsplits++;
    v->split_ipa = ipa;
    v->split_esr = esr;
    /* the page the monitor reads */
    v->status.vsplits = v->vsplits;
    v->status.split_ipa = ipa;
    v->status.split_esr = esr;
}

struct el2_vm {
    /* stage 2 (one for every core, VMID 0), guarded by el2_vm_s2_lock (a split or a read for a fault takes it) */
    struct el2_s2 s2;
    /* The split pool beyond the static tables, from el2_guest_s2_pool_reserve. It lies in OpenBoot's heap below the guest's
     * window, so it takes no guest RAM; it stays reserved for the life of the guest and gives no table back.
     * status.s2_pool_used is the high-water mark a smaller pool would be sized from. */
    u64 (*s2_pool)[EL2_S2_TABLE_ENTRIES];
    u32 s2_pool_count;
    /* The VM-wide totals of splits and retries, under el2_vm_s2_lock, and published in the status page of el2_state. */
    u64 s2_splits, s2_split_retry;

    /* The HCR/VTCR/VTTBR/... every vCPU copies (el2_vcpu_regs_for), taken once by el2_vm_prepare. */
    struct el2_guest_regs regs;
    /* The fatal latch: 0 until a vCPU's el2_fatal (or the reset hold) takes it, then that vCPU's idx + 1. Only the owner prints. */
    u32 fatal_latch;
    u32 cpus; /* the VM's vCPU count, from el2_vm_prepare: the vGIC model's num_cpus */
    /* The block of the vCPUs other than the boot core's, from el2_guest_vcpus_reserve: vcpu_mem_count structs, 16 KiB aligned, in
     * OpenBoot's heap below the guest's window and range-checked by el2_vcpus_fit. Reserved by uefi_prepare, never at launch. */
    struct el2_vcpu *vcpu_mem;
    u32 vcpu_mem_count;

    /* The vGIC model, GICD and the per-CPU banks. The ICH side of a vCPU is in struct el2_vcpu. */
    struct vgic vgic;
    u32 stub_vector[MAX_CPUS];
    u64 mpidr[MAX_CPUS]; /* what each vCPU reads as MPIDR: the GICR affinity matches by construction */

    /*
     * The PMU proxy: the real VBAR's table behind the HVC vectors, whether the proxy is in it now, where it lies in guest
     * memory (0 until its stage-1 translation succeeds), the tracked vector table and its execute-never state (s2.vbar,
     * s2.xn). All of it is under el2_vm_proxy_lock, which is taken before el2_vm_s2_lock where both are needed. vector_catch is
     * set by el2_guest_catch_vectors before any vCPU runs and only read afterwards.
     */
    bool vector_catch;
    bool proxy_armed;
    u64 vbar_ipa;
    u32 original_vectors[EL1_VECTORS_SIZE / 4];
};

extern struct el2_vm el2_vm;
_Static_assert(MAX_CPUS <= EL2_STATUS_VCPUS, "the status page lists a vCPU page per cpu index");
_Static_assert(MAX_CPUS <= VGIC_MAX_CPUS, "el2_vm.mpidr and stub_vector are handed to a model sized by VGIC_MAX_CPUS");

/*
 * Lock order, outermost first: el2_vm_proxy_lock, el2_vm_s2_lock, el2_vm_vgic_lock. The vGIC lock is the leaf (el2_vgic.c): a model call, a fold
 * or an SGI doorbell runs under it and nothing else is taken or printed while it is held, so no path can take the other two inside it.
 *
 * The three VM locks are their own statically initialised globals, not members of el2_vm: el2_vm stays in .bss (a non-zero
 * initializer would put its 4.5 MiB of stage-2 tables in .data), and a zeroed spinlock_t is not an unlocked one (the lock word
 * is the maintainer's cpu index, -1 for free, so zero reads as "held by cpu 0"). Free from the first instruction, before
 * el2_vm_prepare.
 */
extern spinlock_t el2_vm_s2_lock, el2_vm_proxy_lock, el2_vm_vgic_lock;

/* The fatal latch (el2_vm.fatal_latch): true for the first caller, which owns the dump; false for every later one. The maintainer's idx is
 * readable until the latch is cleared (el2_vm_prepare), -1 while it is free. */
bool el2_fatal_latch_take(u32 *latch, u32 idx);
int el2_fatal_latch_owner(const u32 *latch);

/* Marks every vCPU of tbl[0..n) except `self` (a NULL entry has none) halted, then calls kick(cpu) for each so it leaves the guest and
 * sees the mark at its next EL2 entry. Halt is stored with release semantics before the kick. */
void el2_vcpus_halt_others(struct el2_vcpu *const *tbl, u32 n, u32 self, void (*kick)(u32 cpu));

/* Whether every vCPU of tbl[0..n) other than `self` that is, or is about to be, in the guest (run ON_PENDING, ON or WFI) has acknowledged its halt.
 * An off or never started vCPU sits in the park loop and does not count. */
bool el2_vcpus_all_halted(struct el2_vcpu *const *tbl, u32 n, u32 self);

/* Whether a physical doorbell IPI is wanted for a vCPU in this run state: it is in the guest or in the WFI wait. An off, starting or dead
 * vCPU has a core that is parked (or not started yet): the pended bit waits for it (CPU_ON resets the bank before it posts the start) and no IPI is sent. */
static inline bool el2_run_takes_doorbell(enum el2_vcpu_run run)
{
    return run == EL2_VCPU_ON || run == EL2_VCPU_WFI;
}

/* How many vCPUs of `cpus` (cpu indexes 0..cpus-1) need a struct of the heap block: all but the boot core's. */
u32 el2_vcpus_extra(u32 cpus, u32 boot);

/* Whether a block of `bytes` at `base` may hold vCPU structs: 16 KiB aligned, and clear of the guest's window and of the image
 * (el2_s2_pool_fits). EL2 keeps a frame, the host registers and its stack there, so a block inside the window would be the guest's
 * to write. */
bool el2_vcpus_fit(u64 base, u64 bytes, u64 win_base, u64 img_base, u64 img_size);
/* The boot core's vCPU (and the only one of every selftest): el2_vcpu_ptr[boot] points here. */
extern struct el2_vcpu el2_state;

/* The state values the monitor's summary rows carry are the run states. */
_Static_assert(EL2_SUM_OFF == EL2_VCPU_OFF && EL2_SUM_ON_PENDING == EL2_VCPU_ON_PENDING && EL2_SUM_ON == EL2_VCPU_ON &&
                   EL2_SUM_WFI == EL2_VCPU_WFI && EL2_SUM_PARKED == EL2_VCPU_PARKED,
               "el2_vcpu_sum.h");

/*
 * The summary rows `monitor el2cpus` reads (el2_vcpu_sum.h): one per cpu index, static .bss of the main image, so they are where the debug
 * core can always read them (the vCPU pages of the secondaries are heap). A row is written by its own vCPU's core only (the tick, the start,
 * the stop), never by a CPU_ON caller; el2_vcpu_counts holds the two numbers another core bumps, as atomics: SGIs
 * raised at the vCPU (sgi_rx) and CPU_ON calls accepted for it (psci_on). Nothing is held: the arrays stay for the life of the image.
 */
struct el2_vcpu_counts {
    u64 sgi_rx, psci_on;
    /* written by the vCPU's own core only (relaxed atomics, one writer): the model's SGI counters mirrored after each fill/fold, and the
     * WFI wake causes (el2_vgic_wfi_due: the doorbell hint was set; guest_wfi: the model held an interrupt) */
    u64 sgi_lr, sgi_taken, hint_wakes, pend_wakes;
};
extern struct el2_vcpu_sum el2_vcpu_sums[MAX_CPUS];
extern struct el2_vcpu_counts el2_vcpu_counts[MAX_CPUS];
/* The register blocks of `monitor el2regs` (el2_vcpu_regs.h), one per cpu index, written by the vCPU's own core at its tick through
 * el2_vcpu_regs_publish (no lock, no print). */
extern struct el2_vcpu_regs el2_vcpu_regs_rows[MAX_CPUS];
void el2_vcpu_regs_publish(u32 idx, const struct el2_vcpu_regs *src);
/* Rewrites v's row from its status page and counters (mpidr: what the vCPU reads as MPIDR). No lock, no print. */
void el2_vcpu_sum_publish(const struct el2_vcpu *v, u64 mpidr);

/* One pointer per cpu index (the value of TPIDR_EL2); NULL for a core that has no vCPU. */
extern struct el2_vcpu *el2_vcpu_ptr[MAX_CPUS];

#ifndef DBG_HOST
#include "cpu_regs.h"

/* The vCPU of the core that asks: the vectors reach the same one with `mrs tpidr_el2` and a table load. */
static inline struct el2_vcpu *el2_this_vcpu(void)
{
    return el2_vcpu_ptr[mrs(TPIDR_EL2)];
}
#endif

#endif
