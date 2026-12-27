/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "release_gate.h" /* `#ifndef RELEASE` below */
#include "el2_guest.h"
#include "boot_fail.h"
#include "el2_pmu_fast.h"
#include "el2_vcpu.h"
#include "el2_lat.h"
#include "el2_prof.h"
#include "arm_cpu_regs.h"
#include "cpu_regs.h"
#include "cpuperf_hooks.h"
#include "dbg/dbg_main.h"
#include "dbg/dbg_sysregs.h"
#include "dbg/dbg_config.h"
#include "errno.h"
#include "el1_probe.h"
#include "adt.h"
#include "el2_obhid.h"
#include "el2_sea.h"
#include "el2_stage2.h"
#include "el2_vxhci.h"
#ifdef KD_VUART
#include "el2_kdvuart.h"
#endif
#ifdef WLAN_BOOT
#include "wlan_boot.h"
#endif
#ifdef OB_DCPX
#include "dcpx/dcpx_el2.h"
#include "dcpx/dcpx_hide.h"
#endif
#ifdef OB_DCP_FLIP
#include "dcp_flip.h"
#include "dcp_zc.h"
#endif
#include "el2_work.h"
#ifdef TB_SVC
#include "tbsvc/tbsvc_el2.h"
#endif
#ifdef TB_SVC_PWR
#include "tbsvc/tbsvc_pwr_el2.h"
#include "tbsvc/tbsvc_rc_el2.h"
#include "tbsvc/tbsvc_irq_el2.h"
#endif
#ifdef CRUMB_FOLLOW
#include "el2_crumb_follow.h"
#endif
#ifdef CPUPERF_CPPC
#include "el2_cppc.h"
#endif
#ifdef SMC_TELEM
#include "el2_smctelem.h"
#include "el2_floor_lease.h"
#ifdef AGX_GUEST
#include "guest_reset.h"
#endif
#endif
#ifdef ANS_NATIVE
#include "el2_ans_native.h"
#endif
#include "ans_native.h"
#include "el2_mmio.h"
#ifdef NVME_MED
#include "el2_nvme_med.h"
#endif
#include "el2_vgic.h"
#ifdef AGX_GUEST
#include "el2_agx_guest.h"
#endif
#ifdef AGX_EXT
#include "el2_agx_fwd.h"
#endif
#include "heap_holes.h"
#include "ich_probe_hw.h"
#include "lifeline.h"
#include "malloc.h"
#include "mcc.h"
#include "memory.h"
#if defined(GUEST_RESET_HOLD) || defined(NVME_MED)
#include "guest_reset.h"
#endif
#ifdef OBMEDIA
#include "el2_obmedia.h"
#endif
#include "el2_nvme_reh.h"
#if defined(USBPT) || defined(ANS_NATIVE)
#include "el2_usbpt.h" /* the AIC-to-vGIC forwarder: a USBPT build's ports, an ANS_NATIVE build's completion line */
#endif
#include "psci.h"
#include "psci_plat.h"
#include "pmu_errcount.h"
#include "smp.h"
#include "uefi_launch.h"
#include "ui_mtp.h"
#include "string.h"
#include "utils.h"

#define HVC_SELFTEST_RETURN 0xE1
#define HVC_SELFTEST_VBAR   0xE2 /* after a VBAR write, EL2 records the real table and installs the proxy */
#define HVC_SELFTEST_READY  0xE4 /* the two-core fast-IPI rows: EL2 publishes *ready, the guest runs */
#define HVC_EL1_VECTOR_0    EL2_PMU_FAST_HVC_BASE /* _el1_vectors_start: hvc #0x10 + the vector slot */
#define HVC_EL1_VECTOR_15   0x1f

_Static_assert(offsetof(struct el2_vcpu, frame) == 0, "el2_guest_asm.S: the frame is the first member of the vCPU");
_Static_assert(offsetof(struct el2_frame, elr) == EL2_FRAME_ELR, "el2_guest_asm.S");
_Static_assert(offsetof(struct el2_frame, esr) == EL2_FRAME_ELR + 16, "el2_guest_asm.S");
_Static_assert(offsetof(struct el2_vcpu, host_sp) == EL2_STATE_HOST_SP, "el2_guest_asm.S");
_Static_assert(offsetof(struct el2_vcpu, stack) + sizeof(el2_state.stack) == EL2_STATE_STACK_TOP, "el2_guest_asm.S");
/* The immediates of the assembly: `add x9, x9, #EL2_STATE_HOST_SP` (imm12) and [x9, #8..#96] after it, [x9, #EL2_STATE_HOST_SP]
 * (a multiple of 8 below 32768), and the stack top built by mov/movk from 32 bits. */
_Static_assert(EL2_STATE_HOST_SP < 4096 && EL2_STATE_HOST_SP % 8 == 0, "el2_guest_asm.S: add/str immediate");
_Static_assert(EL2_STATE_STACK_TOP <= 0xffffffffUL && EL2_STATE_STACK_TOP % 16 == 0, "el2_guest_asm.S: mov/movk, 16-aligned SP");
_Static_assert(sizeof(((struct el2_vcpu *)0)->host_regs) == 12 * 8, "el2_guest_asm.S: x19..x30");
_Static_assert(offsetof(struct el2_vcpu, host_regs) == EL2_STATE_HOST_SP + 8, "el2_guest_asm.S: stp x19, x20, [x9, #8]");
_Static_assert(offsetof(struct el2_vcpu, irq_streak) == EL2_VCPU_IRQ_STREAK && sizeof(el2_state.irq_streak) == 4, "el2_guest_asm.S: str wzr");
_Static_assert(offsetof(struct el2_vcpu, status.pmu_fast) == EL2_VCPU_PMU_FAST && EL2_VCPU_PMU_FAST % 8 == 0 && EL2_VCPU_PMU_FAST < 32760,
               "el2_guest_asm.S: ldr/str x, scaled immediate");

/* The fast path compares the guest's physical address against the DRAM window of the boot: the base is a movz immediate of the assembly, the end is
 * el2_pmu_fast_dram_end. With another base (ob_layout) it stays off and every PMU trap takes the slow path, which uses the run-time window: that is
 * correct but slow enough, with every core trapping on the shared locks, for Windows to stop with CLOCK_WATCHDOG_TIMEOUT. */
static bool el2_pmu_fast_window_ok(void)
{
    return EL2_S2_DRAM_BASE == EL2_PMU_FAST_DRAM_BASE_HI * (1ULL << 32) && EL2_S2_DRAM_END > EL2_S2_DRAM_BASE;
}
_Static_assert(HVC_EL1_VECTOR_15 == HVC_EL1_VECTOR_0 + 15, "el2_guest_asm.S: the four sync vectors are HVC_EL1_VECTOR_0 + 0, 4, 8, 12");

_Static_assert(offsetof(struct el2_vcpu, fast_deadline) == EL2_VCPU_FAST_DEADLINE && EL2_VCPU_FAST_DEADLINE % 8 == 0 && EL2_VCPU_FAST_DEADLINE < 32760,
               "el2_guest_asm.S: ldr x, scaled immediate");
_Static_assert(offsetof(struct el2_vcpu, status.sync_fast) == EL2_VCPU_SYNC_FAST && offsetof(struct el2_vcpu, status.fast_forced) == EL2_VCPU_FAST_FORCED &&
                   EL2_VCPU_SYNC_FAST % 8 == 0 && EL2_VCPU_FAST_FORCED % 8 == 0 && EL2_VCPU_FAST_FORCED < 32760,
               "el2_guest_asm.S: ldr/str x, scaled immediate");
_Static_assert(offsetof(struct el2_fast_vectors, on) == 0 && offsetof(struct el2_fast_vectors, vbar) == EL2_FV_VBAR &&
                   offsetof(struct el2_fast_vectors, slot) == EL2_FV_SLOT && sizeof(struct el2_fast_slot) == 16 &&
                   offsetof(struct el2_fast_slot, pc) == EL2_FV_SLOT_PC && offsetof(struct el2_fast_slot, kind) == EL2_FV_SLOT_KIND &&
                   offsetof(struct el2_fast_slot, arg) == EL2_FV_SLOT_ARG,
               "el2_guest_asm.S: the proxy table the bounce reads (the record of a slot is 4 x its vector number)");
_Static_assert(EL2_FAST_EC_BRK == ESR_EC_BRK && EL2_FAST_EC_ERET == ESR_EC_ERET, "el2_guest_asm.S: cmp #EC");
_Static_assert(offsetof(struct el2_vcpu, status.eret_fast) == EL2_VCPU_ERET_FAST && EL2_VCPU_ERET_FAST % 8 == 0 && EL2_VCPU_ERET_FAST < 32760,
               "el2_guest_asm.S: ldr/str x, scaled immediate");

/* The proxy table of the sync vector (el2_guest_sync_fast). Written under el2_vm_proxy_lock: on is cleared before the guest's table is restored
 * and set (release) after the proxy is in it. */
struct el2_fast_vectors el2_fast_vectors;

/* Read by el2_guest_sync_fast (el2_guest_asm.S): set from the launch of the real guest until its host state is restored. The selftests
 * and the probe harness count their PMU UNDEFs in pmu_emulated and never see the fast path. */
volatile u8 el2_pmu_fast_on;
/* The end of the DRAM window of this boot (EL2_S2_DRAM_END), read by the same code: set before el2_pmu_fast_on. */
u64 el2_pmu_fast_dram_end;

/* The boot core's vCPU. el2_vcpu_ptr[boot] points here, as does the slot of whichever core runs a selftest. */
struct el2_vcpu el2_state;
struct el2_vcpu *el2_vcpu_ptr[MAX_CPUS];
struct el2_vm el2_vm; /* .bss: a non-zero initializer would put 4 MiB of tables in .data (the locks are statically initialised globals, el2_vcpu.c) */

struct s2_open_rec {
    u64 vbar, vector_elr, guest_elr, guest_esr, xn;
};
static struct s2_open_rec open_trace[4];
static u32 open_trace_pos;
struct proxy_rec {
    u64 esr, elr, far, vec, vbar, sp;
};
static volatile struct proxy_rec proxy_trace[16];
static u32 proxy_trace_pos;
static volatile u64 s2_guest_elr, s2_guest_far, s2_guest_sp, s2_guest_esr;

/* Whether EL2 may print: not while the vCPU's guest lives (the fields of struct el2_vcpu say why). */
static bool el2_may_print(void)
{
    return !el2_this_vcpu()->guest_live;
}

/* Under E2H=1 an EL2 access to SCTLR_EL1 and friends is an access to the EL2 register, which would
 * kill OpenBoot's own MMU: every EL1 register of the guest goes through its _EL12/_EL02 alias. */
#ifdef TSO_GUEST
/*
 * XNU's M5 sequence (REPORT.md H2-3): DSB SY before the current-core ACTLR write, ISB after it. The write is
 * MSR ACTLR_EL1 at EL2 with HCR_EL2.E2H=1 — the EL2 bank, XNU's own instruction at its Rosetta return path —
 * not H1's EL12 alias, which wrote the EL1 bank and did not stick (H1: intended 0xc02, read-back 0xc00).
 *
 * E2H/UNDEF audit (hw-tso-h2a follow-up): every call site runs with E2H=1, so ACTLR_EL1/ACTLR_EL12 cannot
 * UNDEF and no guard is needed. vCPU0's prepare and the selftest guests (el1_probe, ichprobe) run on the main
 * core under its host HCR; PSCI CPU_ON secondaries run prepare on a core started through _cpu_reset_c's
 * exception_initialize; in both cases exception_initialize wrote HCR_EL2 with E2H=1. The world re-entry and
 * the restore run under the guest HCR (EL2_GUEST_HCR bit 34) or the host HCR restored just before, both E2H=1.
 * The debug core never executes this code (the EL2 layer is entered only from launch/selftest paths).
 * AIDR_EL1 is read separately at prepare, guarded, with a fault becoming a capability refusal.
 */
static void el2_guest_actlr_apply(u64 value)
{
    sysop("dsb sy");
    msr(SYS_ACTLR_EL1, value);
    sysop("isb");
}

/* The EL1 bank, the one the guest runs on: it is at EL1/EL0 with HCR_EL2.TGE=0, so the EL2 bank's TSO bits never reach it (XNU's EL0 runs with TGE=1 under its
 * EL2 kernel, so XNU writes only the EL2 bank). Litmus in Windows on prod-cpu17fix3: EL2 bank 0xc12 on all 17 vCPUs, ACTLR_EL12 0xc00, MP forbidden 33/1e6. The
 * guest's own ACTLR_EL1 accesses trap (TACR) to the shadow v->actlr, which carries the selected mask; this puts the shadow into the real bank, with XNU's
 * DSB SY / MSR / ISB sequence, at the first entry, every re-entry and after a trapped guest write. */
/* The EL1 bank each vCPU found at prepare, put back at the restore (kept here, not in struct el2_vcpu, whose layout el2_guest_asm.S pins) */
static u64 host_actlr_el12[MAX_CPUS];

static void el2_guest_actlr_el12_apply(u64 value)
{
    sysop("dsb sy");
    msr(SYS_ACTLR_EL12, value);
    sysop("isb");
}

/* The read-backs after an apply (or a refused write), for the el2cpus H2 fields — all three actual read-backs
 * REPORT H2-3 requires: the EL2 bank through the same ACTLR_EL1 name the write used, the explicit SYS_ACTLR_EL2
 * encoding, and the EL1 bank through ACTLR_EL12 — the cross-bank evidence. Read-only: a refused vCPU still
 * shows all three banks' actual values. */
static void el2_guest_actlr_sample(struct el2_vcpu *v)
{
    v->actlr_el2_readback = mrs(SYS_ACTLR_EL1);
    v->actlr_el2_explicit_readback = mrs(SYS_ACTLR_EL2);
    v->actlr_readback = mrs(SYS_ACTLR_EL12);
}

/* One guarded MRS of AIDR_EL1 (S3_1_C0_C0_7) for dbg_sysreg_read_guarded; the prepare-time read below. */
static u64 el2_rd_aidr(void)
{
    return mrs(SYS_AIDR_EL1);
}
#endif

static void el2_guest_load_el1(const struct el1_entry_regs *e)
{
    msr(SCTLR_EL12, e->sctlr);
    msr(TCR_EL12, e->tcr);
    msr(TTBR0_EL12, e->ttbr0);
    msr(TTBR1_EL12, e->ttbr1);
    msr(MAIR_EL12, e->mair);
    msr(AMAIR_EL12, e->amair);
    msr(CONTEXTIDR_EL12, e->contextidr);
    msr(CPACR_EL12, e->cpacr);
    msr(VBAR_EL12, e->vbar);
    msr(CNTKCTL_EL12, e->cntkctl);
    msr(CNTP_CTL_EL02, e->cntp_ctl);
    msr(CNTV_CTL_EL02, e->cntv_ctl);
    msr(SP_EL1, e->sp_el1);
}

/* Stage 2 comes last, in the order of design-s10 Q4: the stage-2 tables are visible, then VTCR, VTTBR, and HCR_EL2.VM. */
static void el2_guest_load_el2(const struct el2_guest_regs *r)
{
    msr(CNTHCTL_EL2, r->cnthctl);
    msr(CNTVOFF_EL2, r->cntvoff);
    msr(SYS_IMP_APL_VM_TMR_FIQ_ENA_EL2, r->vm_tmr_fiq_ena);
    msr(MDCR_EL2, r->mdcr);
    msr(CPTR_EL2, r->cptr);
    msr(HSTR_EL2, r->hstr);
    msr(VPIDR_EL2, r->vpidr);
    msr(VMPIDR_EL2, r->vmpidr);
    msr(HACR_EL2, r->hacr);
    sysop("dsb ish");
    msr(VTCR_EL2, r->vtcr);
    msr(VTTBR_EL2, r->vttbr);
    msr(HCR_EL2, r->hcr);
    sysop("isb");
}

/* Writes of the stage-2 map reach the point of coherency, for a walker that reads memory and not this core's cache. */
static void s2_clean(const void *p, u32 size)
{
    size_t line = 4UL << ((mrs(CTR_EL0) >> 16) & 0xf); /* CTR_EL0.DminLine */
    u64 a = (u64)(uintptr_t)p & ~(u64)(line - 1);

    for (; a < (u64)(uintptr_t)p + size; a += line)
        asm volatile("dc cvac, %0" : : "r"(a) : "memory");
    sysop("dsb ish");
}

/* The stage-2 tables changed: no stale translation or instruction fetched with the old permissions remains on any
 * core of the inner-shareable domain, the guest's other vCPUs included. */
static void s2_flush(void)
{
    sysop("dsb ishst");
    sysop("tlbi vmalls12e1is");
    sysop("dsb ish");
    sysop("ic ialluis");
    sysop("dsb ish");
    sysop("isb");
}

/* SPRR would reinterpret the AP/XN bits of the guest's stage-1 tables (design-s10 Q3): off. Returns
 * what was there, for the host. */
static u64 sprr_config_off(void)
{
    u64 old = mrs(SYS_IMP_APL_SPRR_CONFIG_EL1);

    /* only when on: at UEFI launch the write of 0 over a 0 UNDEFs (G2), the read does not */
    if (old)
        msr_sync(SYS_IMP_APL_SPRR_CONFIG_EL1, 0);
    return old;
}

/*
 * Reads the register and writes 0 to it under the skip guard (the guard's helper is named for the
 * read, but the whole of sprr_config_off runs in it). False where the access UNDEFs: the write is
 * then skipped and not recorded, el2_status has no field for it.
 */
static bool sprr_config_off_guarded(u64 *old)
{
    return dbg_sysreg_read_guarded(sprr_config_off, old);
}

/* Stage 2, the vGIC model and the proxy state, once, and the registers every vCPU copies. */
void el2_vm_prepare(const struct el2_guest_regs *r, u32 cpus, const u64 *hw_mpidr)
{
    spin_init(&el2_vm_s2_lock);
    spin_init(&el2_vm_proxy_lock);
    spin_init(&el2_vm_vgic_lock);
    el2_vm.regs = *r;
    el2_vm.regs.vttbr = el2_s2_init(&el2_vm.s2, s2_flush);
    el2_s2_set_clean(&el2_vm.s2, s2_clean);
    el2_vm.s2_splits = 0;
    el2_vm.s2_split_retry = 0;
    el2_vm.vector_catch = false;
    el2_pmu_fast_on = 0;
    el2_fast_vectors.on = 0;
    el2_vm.proxy_armed = false;
    el2_vm.vbar_ipa = 0;
    proxy_trace_pos = 0;
    el2_vm.cpus = cpus;
    __atomic_store_n(&el2_vm.fatal_latch, 0, __ATOMIC_RELEASE);
    /* What each vCPU reads as MPIDR (VMPIDR_EL2), which the GICR affinity, the SGI targets and the MADT/PSCI value all match: the VM's
     * upper bits with the affinity of the vCPU's own core (hw_mpidr[i], the spin table's MPIDR_EL1 & 0xFFFFFF, the value the handoff
     * publishes). NULL, as the selftests pass, is the one vCPU with the snapshot's own value. */
    {
        u64 mpidr[MAX_CPUS];

        for (u32 i = 0; i < cpus && i < MAX_CPUS; i++)
            mpidr[i] = hw_mpidr ? el2_vcpu_mpidr(el2_vm.regs.vmpidr, hw_mpidr[i]) : el2_vm.regs.vmpidr;
        el2_vgic_vm_prepare(cpus, mpidr);
    }
}

/* The calling core's registers: EL2 from the snapshot with this core's identity, EL1 from e. */
void el2_vcpu_prepare(const struct el1_entry_regs *e)
{
    struct el2_vcpu *v = el2_this_vcpu();
    struct el2_status *status = &v->status;
    struct el2_guest_regs regs;

    /* This vCPU's identity: its core's MIDR and the MPIDR el2_vm_prepare gave vCPU idx (a secondary reads its own, not vCPU 0's). */
    el2_vcpu_regs_for(&el2_vm.regs, mrs(MIDR_EL1), el2_vm.mpidr[v->idx], &regs);
    v->host.hcr = mrs(HCR_EL2);
    v->host.cnthctl = mrs(CNTHCTL_EL2);
    v->host.hacr = mrs(HACR_EL2);
    v->host.vbar = mrs(VBAR_EL2);
    v->host.hfgitr = mrs(SYS_HFGITR_EL2);
    v->host.hfgwtr = mrs(SYS_HFGWTR_EL2);
#ifdef TSO_GUEST
    /*
     * H2: per-vCPU state from this core's own registers. AIDR_EL1 is read per vCPU (Apple cores may differ),
     * guarded: prepare runs on the main/secondary exception vectors (VBAR_EL2 becomes el2_guest_vectors only
     * at the end of prepare), so dbg_sysreg_read_guarded's exc_guard works here, like el1_probe's. A faulted
     * read is a capability refusal (el2_tso_refusal_of_aidr): no ACTLR write can ever run on this vCPU and the
     * vCPU is never faulted by the read (hw-tso-h2 section 2). host.actlr is the EL2 bank through ACTLR_EL1 at
     * EL2/E2H=1, saved for the restore. The guest EL1-bank shadow (what the TACR trap shows the guest) keeps
     * H1's semantics with the cumulative mask. A refused vCPU's intended value stays the unmodified bank and
     * actlr_refused carries the code the queue gates on.
     */
    {
        u64 aidr = 0;
        bool aidr_ok = dbg_sysreg_read_guarded(el2_rd_aidr, &aidr);
        struct el2_tso_apply_state s = el2_tso_prepare_step((struct el2_tso_apply_state){0},
                                      el2_tso_refusal_of_aidr(aidr, aidr_ok, EL2_TSO_MASK_OVERRIDE));

        v->aidr = el2_tso_aidr_or_none(aidr, aidr_ok);
        v->actlr_refused = s.refused;
        v->h2_actlr_attempted = s.attempted;
    }
    v->actlr_mask = el2_tso_mask_selected(v->aidr, EL2_TSO_MASK_OVERRIDE);
    v->host.actlr = mrs(SYS_ACTLR_EL1);
    host_actlr_el12[v->idx % MAX_CPUS] = mrs(SYS_ACTLR_EL12);
    v->actlr = el2_actlr_guest_shadow(host_actlr_el12[v->idx % MAX_CPUS], v->actlr_mask);
    v->actlr_el2 = v->host.actlr | v->actlr_mask;
    v->actlr_last_write = 0;
    v->actlr_reads = 0;
    v->actlr_writes = 0;
#endif

    memset(&v->frame, 0, sizeof(v->frame));
    v->frame.x[0] = e->x0;
    v->frame.elr = e->elr_el2;
    v->frame.spsr = e->spsr_el2;
    memset(status, 0, sizeof(*status));
    status->magic = EL2_STATUS_MAGIC;
    status->version = 1;
    status->pcs_addr = (u64)&v->pcs;
    status->vcpu_idx = v->idx;
    status->cntfrq = mrs(CNTFRQ_EL0);
    status->s2_pool_tables = EL2_S2_POOL_TABLES;
    v->s2_retry = (struct el2_s2_retry){0};
    v->vsplits = 0;
    v->split_ipa = 0;
    v->split_esr = 0;
    v->fatal_text = NULL;
    v->exit_open = false;
    v->wfi_idle = 0;
    v->sec_prev = (struct el2_sec_rec){0};
    memset((void *)&v->pcs, 0, sizeof(v->pcs));
    v->pcs.Magic = OPENBOOT_PC_SAMPLER_MAGIC;
    v->vtimer = (struct el2_vtimer){0};
    v->vm_tmr_on = el2_vm.regs.vm_tmr_fiq_ena;
    v->timer_gic = false;
    v->irq_streak = 0;
    v->run = EL2_VCPU_ON;
    v->guest_live = true;

    el2_guest_load_el1(e);
#ifdef TSO_GUEST
    /* The first EL2-bank write with the full selected value — exactly what XNU executes — and the sticky gate:
     * if no selected bit reads back changed from the baseline, refuse before the guest ever runs (REPORT H2-3).
     * attempted was set by el2_tso_prepare_step, so a sticky refusal here still counts as an attempt and the
     * restore will write the bank back (H2-CODE-REVIEW). */
    if (v->h2_actlr_attempted) {
        el2_guest_actlr_apply(v->actlr_el2);
        v->actlr_refused = el2_tso_sticky_step((struct el2_tso_apply_state){EL2_TSO_OK, true}, v->host.actlr,
                                               v->actlr_el2, mrs(SYS_ACTLR_EL1))
                               .refused;
        if (v->actlr_refused == EL2_TSO_OK)
            el2_guest_actlr_el12_apply(v->actlr); /* the bank the guest runs on (actlr_readback shows what stuck) */
    }
    el2_guest_actlr_sample(v);
#endif
    el2_guest_load_el2(&regs);
    el2_vgic_vcpu_prepare(v->idx);
    /* a core without the register has no SPRR to turn off: the guarded access skips the UNDEF */
    v->host.sprr_saved = sprr_config_off_guarded(&v->host.sprr_config);
    msr(VBAR_EL2, el2_guest_vectors);

    /* vmalls12e1 is a superset of the vmalle1 the observation names: at EL2 that one targets the EL2&0
     * regime only when HCR_EL2.E2H and TGE are both 1, and the guest's HCR has TGE=0 */
    sysop("tlbi vmalls12e1");
    sysop("dsb sy");
    sysop("ic iallu");
    sysop("dsb sy");
    sysop("isb");

    status->s2_entry = e->elr_el2;
    status->s2_hcr = mrs(HCR_EL2);
    status->s2_vtcr = mrs(VTCR_EL2);
    status->s2_vttbr = mrs(VTTBR_EL2);
    if ((e->elr_el2 >> 30) < EL2_S2_L1_ENTRIES)
        status->s2_l1_desc = el2_vm.s2.l1[e->elr_el2 >> 30];
    {
        u64 saved_par = mrs(PAR_EL1);

        asm volatile("at s12e1r, %0" : : "r"(e->elr_el2));
        sysop("isb");
        status->s2_at_par = mrs(PAR_EL1);
        msr_sync(PAR_EL1, saved_par);
    }
}

/* The selftests and the ichprobe harness: the one vCPU `el2_state` on the calling core, whichever core that is. */
void el2_guest_prepare(const struct el2_guest_regs *r, const struct el1_entry_regs *e)
{
    el2_vcpu_ptr[mrs(TPIDR_EL2)] = &el2_state;
    el2_vm_prepare(r, 1, NULL);
    el2_vcpu_prepare(e);
}

void el2_guest_catch_vectors(void)
{
    el2_vm.vector_catch = true;
    reg_set(SYS_HFGWTR_EL2, HFGWTR_VBAR_EL1);
    reg_set(SYS_HFGITR_EL2, HFGITR_ERET);
    sysop("isb");
}

void el2_guest_restore_host(void)
{
    struct el2_vcpu *v = el2_this_vcpu();

    v->guest_live = false;
    el2_pmu_fast_on = 0;
    el2_vgic_restore_host();
    msr(VBAR_EL2, v->host.vbar);
    msr(HCR_EL2, v->host.hcr);
    msr(CNTHCTL_EL2, v->host.cnthctl);
    msr(SYS_IMP_APL_VM_TMR_FIQ_ENA_EL2, 0);
    msr(HACR_EL2, v->host.hacr);
    msr(SYS_HFGITR_EL2, v->host.hfgitr);
    msr(SYS_HFGWTR_EL2, v->host.hfgwtr);
    if (v->host.sprr_saved && v->host.sprr_config) /* a write of 0 over 0 UNDEFs at EL2 (G2, hacr probe) */
        msr_sync(SYS_IMP_APL_SPRR_CONFIG_EL1, v->host.sprr_config);
#ifdef TSO_GUEST
    /* The EL2 bank saved at prepare, put back with XNU's sequence — only when this vCPU actually attempted an
     * H2 write: a vCPU refused before any attempt (capability/override) never touched the bank and gets no MSR
     * here; a sticky-gate refusal after an attempted write still restores (H2-CODE-REVIEW). */
    if (el2_tso_restore_writes((struct el2_tso_apply_state){(u32)v->actlr_refused, v->h2_actlr_attempted})) {
        el2_guest_actlr_apply(v->host.actlr);
        el2_guest_actlr_el12_apply(host_actlr_el12[v->idx % MAX_CPUS]);
    }
#endif
    sysop("isb");
}

static bool in_selftest(void)
{
    return el2_this_vcpu()->host_sp != 0;
}

/* The SP the guest was running on: SP_EL1 on EL1h, SP_EL0 on EL1t and EL0t. */
static u64 guest_sp(u64 spsr)
{
    return (spsr & SPSR_M_EL) == SPSR_M_EL1H ? mrs(SP_EL1) : mrs(SP_EL0);
}

/* The fatal stage-2 reactions of s2_fault, as the line names them. */
static const char *s2_fatal_text(u64 kind)
{
    switch (kind) {
    case EL2_S2R_RETRY_LOOP:
        return "retry loop";
    case EL2_S2R_ON_PAGE:
        return "address size on a page";
    case EL2_S2R_ABOVE_BLOCK:
        return "address size above a block";
    case EL2_S2R_POOL_EMPTY:
        return "split pool empty";
    }
    return "fault";
}

/* The region of mcc_carveouts that holds ipa, or -1. */
static int tz_region_of(u64 ipa)
{
    for (size_t i = 0; i < mcc_carveout_count; i++)
        if (ipa >= mcc_carveouts[i].base && ipa - mcc_carveouts[i].base < mcc_carveouts[i].size)
            return (int)i;
    return -1;
}

static u64 rd_lsu_err_sts(void)
{
    return mrs(SYS_IMP_APL_LSU_ERR_STS);
}

static u64 rd_fed_err_sts(void)
{
    return mrs(SYS_IMP_APL_FED_ERR_STS);
}

static u64 rd_e_lsu_err_sts(void)
{
    return mrs(SYS_IMP_APL_E_LSU_ERR_STS);
}

static u64 rd_e_fed_err_sts(void)
{
    return mrs(SYS_IMP_APL_E_FED_ERR_STS);
}

/* Apple's syndrome of an SError, on the core that took it (this one prints), read and not cleared: L2C_ERR_ADR is the physical address of
 * the access that failed. exception.c prints the same registers for EL2's own exceptions. el2_fatal calls it after the main dump is out of
 * the cache (lifeline flush): every read here is optional, and a fault in one must not take the FATAL record with it. The L2C reads have
 * run on M5 hardware. The LSU/FED pair (E-core names on a cluster-0 core) has not run on every core type, so it is read under the skip
 * guard and prints "not read" where the access UNDEFs. */
static void dump_serror_syndrome(const struct el2_frame *f)
{
    u64 lsu = 0, fed = 0;
    const char *pre = is_ecore() ? "E_" : "";
    bool ok;

    if (FIELD_GET(ESR_EC, f->esr) != ESR_EC_SERROR || !el2_may_print())
        return;
    printf("SError: L2C_ERR_STS=0x%lx L2C_ERR_ADR=0x%lx L2C_ERR_INF=0x%lx\n", mrs(SYS_IMP_APL_L2C_ERR_STS), mrs(SYS_IMP_APL_L2C_ERR_ADR),
           mrs(SYS_IMP_APL_L2C_ERR_INF));
    if (is_ecore())
        ok = dbg_sysreg_read_guarded(rd_e_lsu_err_sts, &lsu) && dbg_sysreg_read_guarded(rd_e_fed_err_sts, &fed);
    else
        ok = dbg_sysreg_read_guarded(rd_lsu_err_sts, &lsu) && dbg_sysreg_read_guarded(rd_fed_err_sts, &fed);
    if (ok)
        printf("SError: %sLSU_ERR_STS=0x%lx %sFED_ERR_STS=0x%lx\n", pre, lsu, pre, fed);
    else
        printf("SError: %sLSU_ERR_STS %sFED_ERR_STS not read (UNDEF on this core)\n", pre, pre);
}

static void dump_fatal(const struct el2_frame *f)
{
    struct el2_vcpu *v = el2_this_vcpu();
    struct el2_status *status = &v->status;

    if (!el2_may_print())
        return;
#ifdef CRUMB_FOLLOW
    el2_crumb_follow_flush(); /* the driver's last breadcrumbs first: the guest is dead */
#endif
    printf("\n!!! EL2 GUEST FATAL elr=%lx esr=%lx far=%lx spsr=%lx\n", f->elr, f->esr, f->far, f->spsr);
    printf("EL2 GUEST FATAL on vcpu%u\n", v->idx);
    if (status->s2_fatal_kind)
        printf("EL2 GUEST FATAL: stage-2 %s ipa=0x%lx\n", s2_fatal_text(status->s2_fatal_kind), status->s2_fatal_ipa);
    if (FIELD_GET(ESR_EC, f->esr) == ESR_EC_DABORT_LOWER || FIELD_GET(ESR_EC, f->esr) == ESR_EC_IABORT_LOWER) {
        u64 ipa = el2_s2_hpfar_ipa(mrs(HPFAR_EL2));

        if (tz_region_of(ipa) >= 0)
            printf("EL2 GUEST FATAL: the guest itself reached for ipa=0x%lx, a page the memory controller keeps from the application processor\n", ipa);
    }
    if (v->fatal_text)
        printf("EL2 GUEST FATAL: %s\n", v->fatal_text);
    for (int i = 0; i < 28; i += 4)
        printf("x%d-x%d: %016lx %016lx %016lx %016lx\n", i, i + 3, f->x[i], f->x[i + 1], f->x[i + 2],
               f->x[i + 3]);
    printf("x28-x30: %016lx %016lx %016lx\n", f->x[28], f->x[29], f->x[30]);
    printf("PC:       0x%lx\nSP:       0x%lx\nSPSR:     0x%lx\nFAR:      0x%lx\nESR:      0x%lx (EC 0x%lx)\n",
           f->elr, guest_sp(f->spsr), f->spsr, f->far, f->esr, FIELD_GET(ESR_EC, f->esr));
    if (FIELD_GET(ESR_EC, f->esr) == ESR_EC_SERROR)
        printf("SError: asynchronous; PC is the next guest instruction, FAR is the last abort's and says nothing about this fault\n");
#ifdef NVME_MED
    el2_nvme_med_dump();
#endif
    /* the dump is in the ring: clean it before the panel, which may wait 10 s and reset */
    dc_civac_range((void *)LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE);
    sysop("dsb sy");
    boot_fail_report(el2_guest_kernel_up() ? BOOT_E5_FATAL_LATE : BOOT_E4_FATAL_EARLY,
                     v->fatal_text ? v->fatal_text : status->s2_fatal_kind ? s2_fatal_text(status->s2_fatal_kind) : "guest fatal");
}

/* The guest is up as install-run.sh counts it: the vector base is in kernel space and all but one of its CPUs have been started. A vCPU that
 * died counts: it was running. */
bool el2_guest_kernel_up(void)
{
    u32 on = 0;

    for (u32 i = 0; i < MAX_CPUS; i++) {
        const struct el2_vcpu *c = el2_vcpu_ptr[i];

        if (c && (c->run == EL2_VCPU_ON || c->run == EL2_VCPU_WFI || c->run == EL2_VCPU_PARKED))
            on++;
    }
    return boot_fail_kernel_up(el2_vm.s2.vbar, on, el2_guest_cpus());
}

/* A halted vCPU, or one that lost the fatal latch: DAIF masked, no print, no way back. The core is held at EL2 like the vCPU that died;
 * the owner of the latch has the dump. Exit path: none for a dead guest (the fatal paths never give the core back either). */
static void __attribute__((noreturn)) halt_park(void)
{
    msr(DAIF, 0xf << 6);
    __atomic_store_n(&el2_this_vcpu()->halted, 1, __ATOMIC_RELEASE); /* the latch's owner waits for this before it prints */
    for (;;) {
        cpuperf_park_hook(); /* no vCPU ticks again: drop the raised clusters (idempotent; empty without CPUPERF_GUARD) */
        sysop("wfe");
    }
}

/* The IPI that makes a halted vCPU's core leave the guest. The mark is stored before this (release), the dsb orders it before the send. */
static void halt_kick(u32 cpu)
{
    sysop("dsb sy");
    if (smp_is_alive((int)cpu))
        smp_send_ipi((int)cpu);
}

/* The calling vCPU parks if the fatal latch's owner has halted it. For a core that has been posted and is about to enter the guest: the kick's
 * IPI is consumed by the start (smp_ipi_ack), so without this test it would run until its next exit. */
void el2_halt_park_if_halted(void)
{
    if (__atomic_load_n(&el2_this_vcpu()->halt, __ATOMIC_ACQUIRE))
        halt_park();
}

/* Only the first vCPU to die gets past this: the others park without printing. The winner halts every other vCPU and kicks it, then waits
 * (50 ms at most) until every vCPU that was in the guest has acknowledged, so the dump does not overlap the guest's own log writes. */
static void fatal_latch_or_park(const struct el2_vcpu *v)
{
    u64 end = mrs(CNTPCT_EL0) + mrs(CNTFRQ_EL0) / 20;

    cpuperf_park_hook(); /* before anything waits or prints: no vCPU will tick again after a fatal */
    if (!el2_fatal_latch_take(&el2_vm.fatal_latch, v->idx))
        halt_park();
    el2_vcpus_halt_others(el2_vcpu_ptr, MAX_CPUS, v->idx, halt_kick);
    while (!el2_vcpus_all_halted(el2_vcpu_ptr, MAX_CPUS, v->idx) && mrs(CNTPCT_EL0) < end)
        sysop("yield");
}

/* The guest is dead. Mirrors exc_dbg_park: the debug core gets the frame first, then the dump goes
 * into the log ring and is cleaned to PoC, where UEFI's uncached view and the debug core read it. */
static void __attribute__((noreturn)) el2_fatal(const struct el2_frame *f)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();

    fatal_latch_or_park(el2_this_vcpu());
    el2_this_vcpu()->guest_live = false;
    el2_this_vcpu()->run = EL2_VCPU_PARKED;
    if (mb) {
        volatile struct dbg_ctx *c = &mb->main_ctx;

        for (int i = 0; i < 31; i++)
            c->x[i] = f->x[i];
        c->sp = guest_sp(f->spsr);
        c->pc = f->elr;
        c->elr = f->elr;
        c->cpsr = (u32)f->spsr;
        c->spsr = f->spsr;
        c->esr = f->esr;
        c->far = f->far;
        c->t = mrs(CNTPCT_EL0);
        c->kind = DBG_CTX_FAULT;
        __atomic_store_n(&mb->main_ctx_seq, mb->main_ctx_seq + 1, __ATOMIC_RELEASE);
        mb->main_stage = DBG_STAGE_PARKED;
    }
    dump_fatal(f);
    dc_civac_range((void *)LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE);
    sysop("dsb sy");
#ifdef TB_SVC_PWR
    tbsvc_pwr_el2_park("fatal"); /* after the record is out: stop the ACIO M3 before it writes more into the RAM el2crash reads */
    dc_civac_range((void *)LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE);
    sysop("dsb sy");
#endif
    /* Only now the optional register reads: the record above is already out of the cache. */
    dump_serror_syndrome(f);
    dc_civac_range((void *)LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE);
    sysop("dsb sy");
    for (;;) {
        cpuperf_park_hook(); /* no vCPU ticks again on this path: keep the drop retried (empty without CPUPERF_GUARD) */
        sysop("wfe");
    }
}

/* The calling vCPU ends the guest for a reason that is no stage-2 or exception fatal: the firmware's report (HVC BOOT_FAIL) or the OB_FAIL_TEST
 * trigger. The same hand-over as el2_fatal: the first one owns the screen and the console, the other vCPUs are halted, the ring is cleaned. Never
 * returns: boot_fail_report returns only for a menu, and a launched guest has none (policy P0 has no failure counter). */
static void __attribute__((noreturn)) guest_stop_with(u8 code, const char *text)
{
    struct el2_vcpu *v = el2_this_vcpu();

    fatal_latch_or_park(v);
    v->guest_live = false;
    v->run = EL2_VCPU_PARKED;
    dc_civac_range((void *)LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE);
    sysop("dsb sy");
    boot_fail_report(code, text);
    for (;;) {
        cpuperf_park_hook(); /* no vCPU ticks again on this path: drop a cluster raised at launch (empty without CPUPERF_GUARD) */
        sysop("wfe");
    }
}

/* SYSTEM_OFF: the other vCPUs are halted and this one is dead like the fatal's, so that the panel is the only thing drawing. */
void el2_guest_stop_others(void)
{
    struct el2_vcpu *v = el2_this_vcpu();

    fatal_latch_or_park(v);
    v->guest_live = false;
    v->run = EL2_VCPU_PARKED;
}

/* Anything the runtime has no answer for. The selftest gets it back as an error code, a launched
 * guest has no one to return to. */
static void __attribute__((noreturn)) unexpected(struct el2_frame *f)
{
    struct el2_status *status = &el2_this_vcpu()->status;

    status->last_esr = f->esr;
    status->last_elr = f->elr;
    status->last_far = f->far;
    status->last_hpfar = FIELD_GET(ESR_EC, f->esr) == ESR_EC_IABORT_LOWER ? mrs(HPFAR_EL2) : 0;
    if (in_selftest())
        el2_guest_return(EL2_RUN_ERR_UNEXPECTED);
    el2_fatal(f);
}

static bool vector_pmu_undef(struct el2_frame *f);
static void proxy_restore(void);

/* The tracked vector table and where it lies in guest memory, read together under the proxy lock. */
static void proxy_tracked(u64 *vbar, u64 *ipa)
{
    spin_lock(&el2_vm_proxy_lock);
    *vbar = el2_vm.s2.vbar;
    *ipa = el2_vm.vbar_ipa;
    spin_unlock(&el2_vm_proxy_lock);
}

/*
 * Enter the guest's real vector at target, slot vec of its table, with the PSTATE in f->spsr: the
 * EL1h entry state, so the vector runs on SP_EL1. An armed proxy stays armed: EL2 performs the
 * first word its HVC displaced (el2_vec_step) on the registers the vector runs with and the guest
 * resumes after that word. Windows reads PMCCNTR_EL0 in its own exception entry, and a restored
 * table would let that read UNDEF until the next tick re-armed it. A first word el2_vec_step does
 * not know falls back to restoring the table, which another vCPU running through the same table would not survive:
 * with more than one vCPU that is fatal.
 */
static void proxy_enter_vector(struct el2_frame *f, u32 vec, u64 target)
{
    struct el2_vcpu *v = el2_this_vcpu();
    struct el2_vec_regs r = {.x = f->x, .sp_el0 = mrs(SP_EL0), .sp = mrs(SP_EL1), .pc = target};
    bool armed;
    u32 first;

    f->elr = target;
    spin_lock(&el2_vm_proxy_lock);
    armed = el2_vm.proxy_armed;
    first = el2_vm.original_vectors[vec * 0x80 / 4];
    spin_unlock(&el2_vm_proxy_lock);
    if (!armed)
        return; /* the table holds the real first word */
    if (!el2_vec_step(first, &r)) {
        v->status.proxy_restore_fallback++;
        if (el2_vm.cpus > 1) {
            v->fatal_text = "proxy fallback under SMP";
            el2_fatal(f);
        }
        proxy_restore();
        return;
    }
    msr(SP_EL1, r.sp);
    f->elr = r.pc;
    v->status.proxy_displaced++;
}

/* A proxy HVC vector: complete a PMU UNDEF, or enter the real guest vector with the HVC-time PSTATE. */
static void el1_exception(struct el2_frame *f, u32 vec)
{
    struct el2_status *status = &el2_this_vcpu()->status;
    u64 target, vbar, vbar_ipa;

    /* The PMU reads of Windows come first and touch nothing shared: no proxy lock, no trace slot. The last_* words stay as before. */
    if (el2_vm.vector_catch && !(vec & 3) && vector_pmu_undef(f)) {
        status->last_esr = mrs(ESR_EL12);
        status->last_elr = mrs(ELR_EL12);
        status->last_far = mrs(FAR_EL12);
        return;
    }
    status->last_esr = mrs(ESR_EL12);
    status->last_elr = mrs(ELR_EL12);
    status->last_far = mrs(FAR_EL12);
    proxy_tracked(&vbar, &vbar_ipa);
    /* One atomic claim of a slot: with several vCPUs two exits may not both take the last one, and the index that is tested is the
     * index that is written (a reloaded plain counter could let both write proxy_trace[16]). The counter only grows; a slot past the end is
     * simply not recorded. */
    {
        u32 slot = __atomic_fetch_add(&proxy_trace_pos, 1, __ATOMIC_RELAXED);

        if (slot < ARRAY_SIZE(proxy_trace))
            proxy_trace[slot] = (struct proxy_rec){
                status->last_esr, status->last_elr, status->last_far, vec, vbar, guest_sp(mrs(SPSR_EL12))};
    }
    /* BRK-class exceptions get a bounded ring record with their argument registers: the Windows
     * assert/breakpoint reason is in these words. Ordinary PMU UNDEFs never reach here. */
    if (FIELD_GET(ESR_EC, status->last_esr) == ESR_EC_BRK) {
        struct el2_brk_rec *b = &status->brk[status->brk_total & 3];

        b->esr = status->last_esr;
        b->elr = status->last_elr;
        b->far = status->last_far;
        b->vec = vec;
        b->vbar = vbar;
        b->sp = guest_sp(mrs(SPSR_EL12));
        b->x0 = f->x[0];
        b->x1 = f->x[1];
        b->x2 = f->x[2];
        b->x3 = f->x[3];
        b->x30 = f->x[30];
        status->brk_total++;
    }
    if (!el2_vm.vector_catch || !el2_s2_proxy_vector(vbar, vbar_ipa, (u64)_el1_vectors_start, vec, &target)) {
        if (in_selftest())
            el2_guest_return(EL2_RUN_ERR_EL1_EXC(vec));
        f->esr = status->last_esr;
        f->elr = status->last_elr;
        f->far = status->last_far;
        f->spsr = mrs(SPSR_EL12);
        el2_fatal(f);
    }
    status->s2_passthrough++;
    proxy_enter_vector(f, vec, target);
}

/* Runs one event of the guest timer's state machine and writes its answer: the VM_TMR bits, and
 * HCR_EL2.VI for the virtual IRQ the guest is owed. */
#ifdef OB_FAIL_TEST
/* The token `obpack.py verify` refuses in an installable object (tools/obpack.py FAIL_TEST_TOKEN): this image raises failure <n> 20 s after every launch.
 * Kept by the compiler and the linker (used, retain) so the token is in openboot.bin of every OB_FAIL_TEST build and in no other. */
#define OB_FT_STR2(x) #x
#define OB_FT_STR(x)  OB_FT_STR2(x)
__attribute__((used, retain)) static const char ob_fail_test_token[] = "OBFAILTEST:" OB_FT_STR(OB_FAIL_TEST) ":";

/* A test build (make OB_FAIL_TEST=<n>): 20 s after the first tick of any vCPU, i.e. after the launch, raise failure n as if the firmware had. */
static u64 fail_test_t0;

static void fail_test_tick(void)
{
    u64 now = mrs(CNTPCT_EL0), t0 = __atomic_load_n(&fail_test_t0, __ATOMIC_ACQUIRE), none = 0;

    if (!t0)
        __atomic_compare_exchange_n(&fail_test_t0, &none, now, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    else if (now - t0 >= 20 * mrs(CNTFRQ_EL0))
        guest_stop_with(OB_FAIL_TEST, "test");
}
#endif

static void guest_timer(enum el2_vt_event ev)
{
    struct el2_vcpu *v = el2_this_vcpu();
    bool was_injected = v->vtimer.vf;

    msr_sync(SYS_IMP_APL_VM_TMR_FIQ_ENA_EL2, el2_vtimer_step(&v->vtimer, ev, mrs(CNTV_CTL_EL02), v->vm_tmr_on));
    msr(HCR_EL2, el2_vtimer_hcr(mrs(HCR_EL2), v->vtimer.vf));
    if (v->vtimer.vf && !was_injected)
        v->status.fiq_inject++;
}

/* Where the guest was when the tick arrived, in the layout of the old pcsample.sh sampler reader. */
static void pc_sample(const struct el2_frame *f)
{
    volatile OPENBOOT_PC_SAMPLER *s = &el2_this_vcpu()->pcs;
    volatile OPENBOOT_PC_SAMPLE *e = &s->Ring[s->Count % OPENBOOT_PC_SAMPLER_ENTRIES];

    e->Elr = f->elr;
    e->Spsr = f->spsr;
    e->Lr = f->x[30];
    e->Fp = f->x[29];
    e->Sp = guest_sp(f->spsr);
    s->Count = s->Count + 1;
}

/* The guest's exception registers and x0..x3, for a guest that is stuck in its own exception stub. */
static u64 guest_insn_at(u64 va);

static void gexc_sample(const struct el2_frame *f)
{
    struct el2_status *status = &el2_this_vcpu()->status;
    volatile struct el2_gexc *g = &status->gexc;

    g->pc = f->elr; /* the PC this tick actually interrupted, before any EL1 history register */
    g->pc_insn = guest_insn_at(g->pc);
    g->pc_insn_m4 = g->pc >= 4 ? guest_insn_at(g->pc - 4) : 0;
    g->esr = mrs(ESR_EL12);
    g->elr = mrs(ELR_EL12);
    g->far = mrs(FAR_EL12);
    g->spsr = mrs(SPSR_EL12);
    g->vbar = mrs(VBAR_EL12);
    g->sctlr = mrs(SCTLR_EL12);
    g->tcr = mrs(TCR_EL12);
    g->ttbr0 = mrs(TTBR0_EL12);
    g->ttbr1 = mrs(TTBR1_EL12);
    for (u32 i = 0; i < 4; i++)
        g->x[i] = f->x[i];
    g->insn = guest_insn_at(g->elr);
    g->insn_m4 = g->elr >= 4 ? guest_insn_at(g->elr - 4) : 0;
    g->last_insn = guest_insn_at(status->last_elr);
    sysop("dmb ish");
    g->seq = g->seq + 1;
}

/*
 * A guest VA as EL2 reaches it: the stage-1 output of the guest's own EL1&0 regime (the stage 2 is
 * the identity), or 0 when the guest has no mapping. With the guest MMU off the VA is the IPA. The
 * AT result lands in the guest's PAR_EL1, which is put back.
 */
static u64 guest_ipa(u64 va)
{
    u64 saved_par, par;

    if (!(mrs(SCTLR_EL12) & SCTLR_M))
        return va;
    saved_par = mrs(PAR_EL1);
    asm volatile("at s1e1r, %0" : : "r"(va));
    sysop("isb");
    par = mrs(PAR_EL1);
    msr_sync(PAR_EL1, saved_par);
    return el2_par_to_ipa(par, va);
}

/*
 * The instruction word the guest would execute at va, for the tick evidence: stage-1 translation
 * through guest_ipa (the guest's PAR_EL1 is put back untouched) and a direct read of the DRAM
 * word. 0 when the translation fails or the IPA is outside DRAM — the sample is best-effort
 * evidence and must never be a fault source.
 */
static u64 guest_insn_at(u64 va)
{
    u64 ipa = guest_ipa(va);

    if (!el2_s2_in_dram(ipa))
        return 0;
    return *(const u32 *)ipa;
}

#ifdef OB_PROF
/* guest_ipa for the profiler's instruction words (el2_prof.c): the current vCPU's guest regime, PAR_EL1 put back. */
u64 el2_guest_va_to_ipa(u64 va)
{
    return guest_ipa(va);
}
#endif

/* The proxy functions below with the _locked suffix run under el2_vm_proxy_lock. */
static void proxy_sync_locked(void)
{
    dc_cvac_range((void *)el2_vm.vbar_ipa, EL1_VECTORS_SIZE);
    sysop("dsb sy");
    /* The table is shared by every guest CPU. */
    sysop("ic ialluis");
    sysop("dsb sy");
    sysop("isb");
}

static void proxy_restore_locked(void)
{
    if (!el2_vm.proxy_armed)
        return;
    __atomic_store_n(&el2_fast_vectors.on, 0, __ATOMIC_RELEASE);
    memcpy((void *)el2_vm.vbar_ipa, el2_vm.original_vectors, EL1_VECTORS_SIZE);
    proxy_sync_locked();
    el2_vm.proxy_armed = false;
}

static void proxy_restore(void)
{
    spin_lock(&el2_vm_proxy_lock);
    proxy_restore_locked();
    spin_unlock(&el2_vm_proxy_lock);
}

/* The sync vector forwards a proxy HVC itself when the displaced first word of each of the four sync slots is one el2_fast_slot_of knows (Windows'),
 * and the HVC lies in the table that is tracked and armed. Otherwise on stays 0 and every proxy HVC takes the full path. */
static void fast_vectors_publish(void)
{
    static const u32 sync_vectors[] = {0, 4, 8, 12};
    struct el2_fast_vectors *fv = &el2_fast_vectors;

    for (u32 i = 0; i < ARRAY_SIZE(sync_vectors); i++) {
        u32 vec = sync_vectors[i];

        if (!el2_fast_slot_of(el2_vm.original_vectors[vec * 0x80 / 4], el2_vm.s2.vbar + vec * 0x80, &fv->slot[i]))
            return;
    }
    fv->vbar = el2_vm.s2.vbar;
    __atomic_store_n(&fv->on, 1, __ATOMIC_RELEASE);
}

static void proxy_arm_locked(void)
{
    static const u32 sync_vectors[] = {0, 4, 8, 12};

    if (el2_vm.proxy_armed || !el2_vm.s2.vbar || (el2_vm.s2.vbar & 0x7ff))
        return;
    /* A kernel VBAR may be written before its page is mapped: translate again on each try. */
    if (!el2_vm.vbar_ipa) {
        u64 ipa = guest_ipa(el2_vm.s2.vbar);

        if (!el2_s2_in_dram(ipa))
            return;
        el2_vm.vbar_ipa = ipa;
        memcpy(el2_vm.original_vectors, (const void *)el2_vm.vbar_ipa, EL1_VECTORS_SIZE);
    }
    memcpy((void *)el2_vm.vbar_ipa, el2_vm.original_vectors, EL1_VECTORS_SIZE);
    for (u32 i = 0; i < ARRAY_SIZE(sync_vectors); i++) {
        u32 vec = sync_vectors[i];

        memcpy((void *)(el2_vm.vbar_ipa + vec * 0x80), (const void *)((const u8 *)_el1_vectors_start + vec * 0x80), 4);
    }
    proxy_sync_locked();
    el2_vm.proxy_armed = true;
    fast_vectors_publish();
}

/* True when the proxy is in the guest's table afterwards. */
static bool proxy_arm(void)
{
    bool armed;

    spin_lock(&el2_vm_proxy_lock);
    proxy_arm_locked();
    armed = el2_vm.proxy_armed;
    spin_unlock(&el2_vm_proxy_lock);
    return armed;
}

static void proxy_replace(u64 vbar)
{
    struct el2_status *status = &el2_this_vcpu()->status;
    bool changed = false;

    /* the common case on every exit: the table is the one already tracked, and no lock is needed to see that */
    if (vbar == __atomic_load_n(&el2_vm.s2.vbar, __ATOMIC_RELAXED))
        return;
    spin_lock(&el2_vm_proxy_lock);
    if (vbar != el2_vm.s2.vbar) {
        proxy_restore_locked();
        el2_vm.s2.vbar = vbar;
        el2_vm.vbar_ipa = 0;
        status->vbar_tracked = vbar;
        status->s2_vbar_history[status->s2_vbar_history_pos & 7] = vbar;
        status->s2_vbar_history_pos++;
        proxy_arm_locked();
        changed = true;
    }
    spin_unlock(&el2_vm_proxy_lock);
    /* the guest's own vector table in kernel space is the stable point that `ms` reports as kernel=1: iBoot's boot-error counter is reset (once per boot, no lock held here) */
    if (changed && pmu_ec_kernel_vbar(vbar))
        pmu_errcount_stable(PMU_EC_GUEST_KERNEL);
}

static void track_vbar(void)
{
    u64 vbar = mrs(VBAR_EL12);

    if (el2_vm.vector_catch && !in_selftest() && vbar != (u64)_el1_vectors_start)
        proxy_replace(vbar);
}

static u64 tick_period(void)
{
    return mrs(CNTFRQ_EL0) * EL2_TICK_MS / 1000;
}

/* The CNTHP tick of this core, first deadline one period out. */
void el2_guest_arm_tick(void)
{
    msr(SYS_CNTHP_CVAL_EL2, mrs(CNTPCT_EL0) + tick_period());
    msr_sync(SYS_CNTHP_CTL_EL2, CNTx_CTL_ENABLE);
}

/* The register block of `monitor el2regs` (el2_vcpu_regs.h), sampled on this vCPU's own core at its tick and published through the seqlock:
 * EL2 control state, the guest's timer and translation registers, the vGIC shadow and the SGI model state. Nothing is printed here, and the
 * only lock taken is the vGIC leaf lock (el2_vgic_regs_snapshot). */
static void regs_sample(const struct el2_vcpu *v)
{
    struct el2_vcpu_regs r;

    memset(&r, 0, sizeof r);
    r.cpu = v->idx;
    r.hcr = mrs(HCR_EL2);
    r.vttbr = mrs(VTTBR_EL2);
    r.vtcr = mrs(VTCR_EL2);
    r.cnthctl = mrs(CNTHCTL_EL2);
    r.cntvoff = mrs(CNTVOFF_EL2);
    r.vm_tmr_fiq_ena = mrs(SYS_IMP_APL_VM_TMR_FIQ_ENA_EL2);
    r.vpidr = mrs(VPIDR_EL2);
    r.vmpidr = mrs(VMPIDR_EL2);
    r.midr = mrs(MIDR_EL1);
    r.mpidr = mrs(MPIDR_EL1);
    r.gpc = v->status.gexc.pc;
    r.gspsr = v->status.gexc.spsr;
    r.gsctlr = v->status.gexc.sctlr;
    r.gtcr = v->status.gexc.tcr;
    r.gttbr1 = v->status.gexc.ttbr1;
    r.cntv_ctl = mrs(CNTV_CTL_EL02);
    r.cntv_cval = mrs(CNTV_CVAL_EL02);
    r.cntkctl = mrs(CNTKCTL_EL12);
    r.cntvct = mrs(CNTVCT_EL0);
    el2_vgic_regs_snapshot(&r);
    el2_vcpu_regs_publish(v->idx, &r);
}

#ifdef OB_DCPX
/* the lines of a dcpext visit (dcpx_el2_tick, and with OB_DCPX_IRQ dcpx_el2_irq_event and dcpx_el2_kick): the DP event lines of the ports, and the edge of DISPLAY_EV */
void el2_dcpx_raise(u32 dpm)
{
#ifdef TB_SVC_PWR
    for (u32 p = 2; p <= 3; p++)
        if (dpm & (1u << p)) {
            u32 intid = tbsvc_irq_el2_dp_intid(p);

            if (intid) {
                el2_vgic_spi_line_now(intid, true);
                dcpx_el2_note_raised(p);
            }
        }
#else
    (void)dpm;
#endif
#ifdef OB_DCP_FLIP
    if (dpm & DCPX_TICK_EV) /* W3 A4: a display's state changed and the guest armed DISPLAY_EV: one edge on the flip SPI (the DP lines above are separate) */
        el2_vgic_spi_pulse_now(DCPF_INTID);
#endif
}
#endif

static void tick(const struct el2_frame *f)
{
    struct el2_vcpu *v = el2_this_vcpu();
    struct el2_status *status = &v->status;
    volatile struct dbg_mbox *mb = dbg_main_mbox();
    bool armed;
#ifdef OB_PROF
    u64 next;

    /* `prof start` (el2_prof.h): a profiling tick samples and, unless the 10 ms service work is due, only re-arms. Off: next is the plain period. */
    if (!el2_prof_tick(v->idx, f, mrs(SYS_CNTHP_CVAL_EL2), mrs(CNTPCT_EL0), tick_period(), &next)) {
        msr_sync(SYS_CNTHP_CVAL_EL2, next);
        return;
    }
#endif

    status->ticks++;
    el2_vxhci_tick();
#ifdef NVME_MED
    el2_nvme_med_tick();
#endif
    /* This vCPU's translation-fault retries start over with every tick: sixteen on one IPA hours apart are no loop. */
    el2_s2_retry_reset(&v->s2_retry);
    pc_sample(f);
    gexc_sample(f);
    /* A pass-through whose first vector word EL2 could not perform restored the real vector, and
     * the guest has had the tick's worth of time to run it; re-arm here, never inside the
     * forwarding call, which would recurse into the vector before it executed. Selftests manage
     * their own proxy (the predicate excludes them). */
    spin_lock(&el2_vm_proxy_lock);
    armed = el2_vm.proxy_armed;
    spin_unlock(&el2_vm_proxy_lock);
    if (el2_proxy_rearm_on_tick(el2_vm.vector_catch, in_selftest(), armed) && proxy_arm())
        status->s2_rearm++;
    if (mb)
        mb->main_hb++;
    psci_plat_guest_sample();
#ifdef OB_FAIL_TEST
    fail_test_tick();
#endif
    /* once the timers are PPIs, this tick's exit fold has already resampled them */
    if (!v->timer_gic)
        guest_timer(EL2_VT_TICK);
#ifdef OB_PROF
    msr_sync(SYS_CNTHP_CVAL_EL2, next);
#else
    msr_sync(SYS_CNTHP_CVAL_EL2, mrs(SYS_CNTHP_CVAL_EL2) + tick_period());
#endif
    el2_sec_sample(status, &v->sec_prev, mrs(CNTPCT_EL0));
    el2_vcpu_sum_publish(v, el2_vm.mpidr[v->idx]);
    regs_sample(v);
    el2_work_tick(ticks_to_usecs(get_ticks())); /* the EL2 work of every vCPU's tick: cpuperf (dead-man, tick-host step), the MTP service run, the WDT check (el2_work.h) */
#ifdef SMC_TELEM
    if (el2_smct_event_due()) /* lid, mains, charging or the percentage changed (smc_telem.h): one edge, the guest's Generic Event Device */
        el2_vgic_spi_pulse_now(SMCT_EV_INTID);
#endif
#ifdef OB_DCP_FLIP
    if (dcp_flip_tick()) /* display stage 2B: the try-locked reply poll of the flip service (dcp_flip.h); nothing before the guest opened it */
        el2_vgic_spi_pulse_now(DCPF_INTID);
#endif
#ifdef OB_DCPX
    {
        /* the dcpext sessions: one session per visit, try-locked, no-wait, no flip lock, prints nothing (dcpx_el2.h). It returns the ports whose DP event
         * line is to go high (a forwarded call is queued, or a FWD link changed stage): the vGIC calls are made here, never inside dcpx_el2.o. The line is
         * level, active high, lowered by the guest's DPX_EV_ACK (the HVC route below), the contract of the HPM line. */
        u32 dpm = dcpx_el2_tick();

        el2_dcpx_raise(dpm);
    }
#endif
}

/* The FIQ sources firing now (el2_fiq_classify of the live registers). */
static u32 fiq_sources(void)
{
    u64 ipi = cpu_features->fast_ipi ? mrs(SYS_IMP_APL_IPI_SR_EL1) : 0;

    return el2_fiq_classify(mrs(SYS_CNTHP_CTL_EL2), mrs(CNTP_CTL_EL02), mrs(CNTV_CTL_EL02), ipi,
                            mrs(SYS_IMP_APL_VM_TMR_FIQ_ENA_EL2));
}

/* An Apple PMC overflow is pending; el2_guest_fiq clears it as exc_fiq does. */
static bool pmc_fiq(void)
{
    return (mrs(SYS_IMP_APL_PMCR0) & (PMCR0_IMODE_MASK | PMCR0_IACT)) == (PMCR0_IMODE_FIQ | PMCR0_IACT);
}

void el2_guest_fiq(struct el2_frame *f)
{
    struct el2_vcpu *v = el2_this_vcpu();
    struct el2_status *status = &v->status;
    u32 src;
    bool pmc;

    track_vbar();
    if (in_selftest()) {
        el1_probe_fiq();
        return;
    }
    src = fiq_sources();
    pmc = pmc_fiq();
    if (pmc)
        reg_clr(SYS_IMP_APL_PMCR0, PMCR0_IACT | PMCR0_IMODE_MASK);

    if (src & EL2_FIQ_CNTHP)
        tick(f);
    /* Once the timers are PPIs the exit fold has raised the fired timer's line and the entry
     * keeps its source masked while the line is high (el2_vgic_sample_levels). CNTP is let
     * through only then (VM_TMR bit 1, EL2_VM_TMR_GIC). */
    if (src & EL2_FIQ_GUEST_V) {
        u64 cnt = mrs(CNTVCT_EL0), cval = mrs(CNTV_CVAL_EL02);

        status->fiq_cntv++;
        /* how late EL2 sees the guest's timer: the counter now less the compare value it fired at (T5; one writer, this vCPU's own core) */
        el2_lat_note(&el2_lat_rows[v->idx].vt, cnt > cval ? ticks_to_usecs(cnt - cval) : 0);
        if (!v->timer_gic)
            guest_timer(EL2_VT_FIQ);
    }
    if (src & EL2_FIQ_GUEST_P)
        status->fiq_cntp++;
    if (src & EL2_FIQ_IPI) {
        status->fiq_other++;
        msr(SYS_IMP_APL_IPI_SR_EL1, IPI_SR_PENDING);
    }
    if (pmc)
        status->fiq_other++;
    if (!src && !pmc)
        status->fiq_spurious++;
}

/*
 * HCR_EL2.TWI (spec 12.1): the guest's WFI traps here and the vCPU is wfi_waiting until it has a virtual interrupt (el2_wfi_wake): the
 * vGIC model is asked, after a resample of the timer lines, and before the handoff HCR_EL2.VI of the UEFI timer path counts and so does
 * the next 10 ms tick (a legal spurious wake, the native WFI's behaviour).
 *
 * The core sleeps in wfi (through _deep_wfi_helper, which keeps x18-x30: a bare wfi at EL2 loses registers on this hardware) until the
 * earliest of the tick and an enabled unmasked guest timer (el2_wfi_deadline; CNTHP_CVAL is moved to the deadline and put back to the
 * tick afterwards), or a FIQ: another vCPU's doorbell IPI, the PMC. Interrupts stay masked, so each wake is serviced here as el2_guest_fiq
 * would. The model is asked (the vGIC lock and a scan) only when el2_vgic_wfi_due says so: the wake hint another core sets before its
 * doorbell, a changed timer line, the tick, the first pass. The hint is taken before the model is read, and `run = WFI` is stored and
 * ordered (`dsb ish`) before the first take, so a pend that races the wait either is in the model when it is read or sees WFI and rings.
 * The guest then resumes after its WFI, and the entry's LR fill delivers what woke it.
 * Exit path of what the wait holds: nothing; the core is the vCPU's and the wait ends with the wake.
 */
static void guest_wfi(struct el2_frame *f)
{
    struct el2_vcpu *v = el2_this_vcpu();
    struct el2_status *status = &v->status;
    u64 t0 = mrs(CNTPCT_EL0), idle, ticks0 = status->ticks, seen_ticks = ticks0;
    bool first = true;

    status->wfi_traps++;
    status->wfi_waiting_now = 1;
#ifdef CPUPERF_CPPC
    el2_cppc_wfi_enter(v->idx);
#endif
    __atomic_store_n(&v->run, EL2_VCPU_WFI, __ATOMIC_RELEASE);
    sysop("dsb ish");
    /* Before the timer handoff the 10 ms tick ends the wait, as the physical FIQ ended the native
     * WFI: a UEFI idle loop that waits for no interrupt of its own must not stall (spec 6.5). */
    for (;;) {
        bool pending = false;
        u64 tick, now, deadline, cv_ctl, cp_ctl;
        u32 seen;

        if (el2_vgic_wfi_due(first || status->ticks != seen_ticks)) {
            seen_ticks = status->ticks;
            pending = el2_vgic_wfi_pending();
            if (pending)
                __atomic_fetch_add(&el2_vcpu_counts[v->idx].pend_wakes, 1, __ATOMIC_RELAXED);
        }
        first = false;
        if (el2_wfi_wake(f->esr, pending, mrs(HCR_EL2), v->timer_gic, status->ticks != ticks0))
            break;
        if (__atomic_load_n(&v->halt, __ATOMIC_ACQUIRE)) /* the kick of a fatal on another vCPU reaches a vCPU held here too */
            halt_park();
        /* a guest timer whose line the model holds is no new event: only the guest's own handling of it ends it */
        seen = el2_vgic_timer_lines();
        cv_ctl = mrs(CNTV_CTL_EL02);
        cp_ctl = mrs(CNTP_CTL_EL02);
        if (seen & EL2_FIQ_GUEST_V)
            cv_ctl |= CNTx_CTL_IMASK;
        if (seen & EL2_FIQ_GUEST_P)
            cp_ctl |= CNTx_CTL_IMASK;
        tick = mrs(SYS_CNTHP_CVAL_EL2);
        now = mrs(CNTPCT_EL0);
        deadline = el2_wfi_deadline(now, tick, cv_ctl, mrs(CNTV_CVAL_EL02), mrs(CNTVOFF_EL2), cp_ctl, mrs(CNTP_CVAL_EL02));
        if (deadline != tick)
            msr_sync(SYS_CNTHP_CVAL_EL2, deadline);
        sysop("dsb sy");
#ifdef NVME_MED
        if (el2_nvme_med_busy()) {
            /* hardware tags in flight: spin on the completion instead of sleeping (the 25 us quantum lets the loop see a doorbell IPI, the tick and
             * a halt); a completion may have raised the SPI for this very vCPU, so the model is read again */
            u64 quantum = mrs(CNTPCT_EL0) + mrs(CNTFRQ_EL0) / 40000;

            if (el2_nvme_med_wfi_poll(quantum < deadline ? quantum : deadline))
                first = true;
        } else
#endif
            _deep_wfi_helper();
        if (deadline != tick)
            msr_sync(SYS_CNTHP_CVAL_EL2, tick);
#if defined(USBPT) || defined(ANS_NATIVE) || defined(WLAN_BOOT)
        /* A forwarded AIC line that fires while this vCPU waits here: EL2 runs with IRQs masked, so the event is not taken until some vCPU is back in its
         * guest, and the wfi above returns at once for as long (run ans-n4-1: 6 ms a completion at queue depth 1 with every vCPU idle). Take it here, as
         * el2_guest_irq does first thing; the raised line is then seen by the pending check of the next turn (or its vCPU is kicked). */
        if (mrs(ISR_EL1) & BIT(7)) {
#if defined(USBPT) || defined(ANS_NATIVE)
            if (el2_usbpt_irq_take())
#else
            if (wlan_boot_irq_take())
#endif
                first = true;
        }
#endif
        if (fiq_sources() || pmc_fiq())
            el2_guest_fiq(f);
    }
    status->wfi_waiting_now = 0;
#ifdef CPUPERF_CPPC
    el2_cppc_wfi_exit(v->idx);
#endif
    __atomic_store_n(&v->run, EL2_VCPU_ON, __ATOMIC_RELEASE);
    idle = mrs(CNTPCT_EL0) - t0; /* the wait is not handler time: exit_ticks leaves it out */
    status->wfi_ticks += idle;
    v->wfi_idle += idle;
    f->elr = el2_resume_elr(f->esr, f->elr);
}

#ifdef CRUMB_FOLLOW
/* M1 hang hunt: one qword of guest memory by guest VA (stage 1 + stage 2 walk of the current guest context, AT S12E1R), false when it does not translate or EL2 cannot read the page */
static bool guest_va_q(u64 va, u64 *out)
{
    u64 saved = mrs(PAR_EL1), par, pa;

    asm volatile("at s12e1r, %0" : : "r"(va));
    sysop("isb");
    par = mrs(PAR_EL1);
    msr_sync(PAR_EL1, saved);
    if (par & 1)
        return false;
    pa = (par & 0x0000fffffffff000ULL) | (va & 0xfff);
    if (!mmu_el2_readable(pa & ~0xfffULL))
        return false;
    *out = *(volatile u64 *)(uintptr_t)pa;
    return true;
}
#endif

#ifdef CRUMB_FOLLOW
/* the PE image a kernel address lies in: walk back page by page (at most 16 MiB) to an MZ header whose PE header is plausible and prints base, SizeOfImage and TimeDateStamp; true when found */
static bool guest_modinfo(u64 va, u64 *base, u32 *size, u32 *stamp)
{
    for (u64 p = va & ~0xfffULL, n = 0; n < 4096; n++, p -= 0x1000) {
        u64 q, pe;

        if (!guest_va_q(p, &q) || (q & 0xffff) != 0x5a4d)
            continue;
        if (!guest_va_q(p + 0x38, &q))
            continue;
        pe = (q >> 32) & 0xffffffffu; /* e_lfanew at +0x3c */
        if (pe < 0x40 || pe > 0x400 || !guest_va_q(p + (pe & ~7ULL), &q))
            continue;
        if (!guest_va_q(p + pe, &q) || (q & 0xffffffffu) != 0x4550)
            continue;
        *base = p;
        *stamp = 0;
        if (guest_va_q(p + pe + 8, &q))
            *stamp = (u32)q;
        if (guest_va_q(p + pe + 0x50, &q))
            *size = (u32)q;
        return true;
    }
    return false;
}
#endif

#ifdef GUEST_RESET_HOLD
/*
 * GUEST_RESET_HOLD=1: a guest SYSTEM_RESET, SYSTEM_RESET2 or SYSTEM_OFF (UEFI's ResetSystem is the same hvc) does
 * not reach psci_dispatch and so not the reboot. One console line with the request and the guest's PC and LR,
 * then the guest is parked as el2_fatal parks it (the frame in the debug mailbox, the log cleaned to PoC), but
 * without the FATAL text: the debug core, its monitor and the panel go on. EL2 prints because the guest is
 * stopping, the same exception to "silent while it lives" as el2_fatal.
 */
static void guest_reset_hold(const struct el2_frame *f)
{
    enum guest_reset_kind kind = guest_reset_classify(f->x[0]);
    volatile struct dbg_mbox *mb = dbg_main_mbox();

    if (kind == GUEST_RESET_NONE)
        return;
    if (kind == GUEST_RESET_SYSTEM_OFF)
        dbg_main_set_guest_off(); /* `monitor ms` off=1 */
    fatal_latch_or_park(el2_this_vcpu());
    el2_this_vcpu()->guest_live = false;
    el2_this_vcpu()->run = EL2_VCPU_PARKED;
#ifdef TB_SVC_PWR
    tbsvc_pwr_el2_park("reset-hold"); /* the other vCPUs are halted: the guest is gone, the ACIO domains go off */
#endif
    if (mb) {
        volatile struct dbg_ctx *c = &mb->main_ctx;

        for (int i = 0; i < 31; i++)
            c->x[i] = f->x[i];
        c->sp = guest_sp(f->spsr);
        c->pc = f->elr - 4; /* an hvc is taken with ELR past it */
        c->elr = f->elr;
        c->cpsr = (u32)f->spsr;
        c->spsr = f->spsr;
        c->esr = f->esr;
        c->far = f->far;
        c->t = mrs(CNTPCT_EL0);
        c->kind = DBG_CTX_CHECKPOINT;
        __atomic_store_n(&mb->main_ctx_seq, mb->main_ctx_seq + 1, __ATOMIC_RELEASE);
        mb->main_stage = DBG_STAGE_PARKED;
    }
#ifdef CRUMB_FOLLOW
    el2_crumb_follow_flush(); /* the driver's last breadcrumbs before the guest's own words */
    printf("reset-hold regs: sp=0x%lx esr=0x%lx far=0x%lx spsr=0x%lx elr_el1=0x%lx\n", guest_sp(f->spsr), f->esr, f->far, f->spsr, mrs(ELR_EL12));
    {
        u64 sp = guest_sp(f->spsr) & ~7ULL;

        for (u32 i = 0; i < 128; i += 4) { /* the guest stack from SP: the bugcheck code and its parameters are among these words */
            u64 q[4];
            bool ok = true;

            for (u32 k = 0; k < 4; k++)
                ok = ok && guest_va_q(sp + (u64)(i + k) * 8, &q[k]);
            if (!ok) {
                printf("reset-hold stack +0x%x: not readable\n", i * 8);
                break;
            }
            printf("reset-hold stk +0x%x: %lx %lx %lx %lx\n", i * 8, q[0], q[1], q[2], q[3]);
        }
    }
    {
        u64 sp = guest_sp(f->spsr) & ~7ULL, seen[24];
        u32 ns = 0;

        for (u32 i = 0; i < 128 && ns < 24; i++) { /* every kernel-image-looking pointer of the stack: which module and where in it */
            u64 v, base = 0;
            u32 size = 0, stamp = 0;
            bool dup = false;

            if (!guest_va_q(sp + (u64)i * 8, &v) || v < 0xfffff80000000000ULL || v >= 0xfffffa0000000000ULL)
                continue;
            for (u32 k = 0; k < ns; k++)
                dup = dup || seen[k] == (v & ~0xfffULL);
            if (dup)
                continue;
            seen[ns++] = v & ~0xfffULL;
            if (guest_modinfo(v, &base, &size, &stamp))
                printf("reset-hold mod: %lx = base %lx + 0x%lx size 0x%x stamp 0x%x\n", v, base, v - base, size, stamp);
            else
                printf("reset-hold mod: %lx no image header within 16 MiB\n", v);
        }
    }
    for (int i = 0; i < 30; i += 5)
        printf("reset-hold x%d=0x%lx x%d=0x%lx x%d=0x%lx x%d=0x%lx x%d=0x%lx\n", i, f->x[i], i + 1, f->x[i + 1], i + 2, f->x[i + 2], i + 3, f->x[i + 3], i + 4, f->x[i + 4]);
#endif
    printf(GUEST_RESET_LINE_FMT, guest_reset_name(kind), f->x[0], f->x[1], f->x[2], f->x[3], f->elr - 4, f->x[30]);
    dc_civac_range((void *)LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE);
    sysop("dsb sy");
    for (;;) {
        cpuperf_park_hook(); /* no vCPU ticks again on this path: keep the drop retried (empty without CPUPERF_GUARD) */
        sysop("wfe");
    }
}
#endif

static void guest_psci(struct el2_frame *f)
{
    u64 elr = f->elr;

    el2_this_vcpu()->status.hvc_psci++;
#ifdef GUEST_RESET_HOLD
    guest_reset_hold(f);
#endif
#ifdef AGX_GUEST
    el2_agx_guest_psci_note(f->x[0]); /* task H: one console line for a RESET2 of a guest that owns the GPU (answered NOT_SUPPORTED below as always); RESET and OFF print in psci_plat.c */
#endif
#ifdef NVME_MED
    if (guest_reset_classify(f->x[0]) == GUEST_RESET_SYSTEM_OFF || guest_reset_classify(f->x[0]) == GUEST_RESET_SYSTEM_RESET)
        el2_nvme_med_system_off(); /* RESET2 is NOT_SUPPORTED in psci_dispatch: that guest continues and keeps its disk */ /* the proven nvme_shutdown before the reset below; the hold build parked above */
#endif
#if defined(SMC_TELEM) && defined(AGX_GUEST)
    if (guest_reset_classify(f->x[0]) == GUEST_RESET_SYSTEM_OFF || guest_reset_classify(f->x[0]) == GUEST_RESET_SYSTEM_RESET)
        el2_floor_lease_park(); /* the GPU is not reset with the guest */
#endif
    f->x[0] = psci_dispatch((u32)smp_id(), f->x[0], f->x[1], f->x[2], f->x[3]);
    /* CPU_OFF sends the return to the park loop; every other call comes back past the hvc */
    if (mrs(ELR_EL2) != elr) {
        f->elr = mrs(ELR_EL2);
        f->spsr = mrs(SPSR_EL2);
    } else {
        f->elr = el2_resume_elr(f->esr, f->elr);
    }
}

/*
 * EL2_HVC_FID_GPU_TLBI op 1 (el2_guest_cfg.h): `tlbi aside1os` of the operand in the regime gate 7b proved for the GPU, EL2&0: HCR_EL2.TGE is set for the
 * instruction only (E2H is already 1 in the guest's HCR; with {E2H,TGE} = {1,1} an EL1 TLBI executed at EL2 targets EL2&0) and the guest's HCR is put back
 * before the return. The guest is not running on this core meanwhile and no exception is taken between the two HCR writes. dsb oshst before (the guest's
 * table stores reach an outer-shareable walker), dsb osh after (completion of the OS-scope TLBI), the macOS barrier pair (SPTM unmap path, agx_uat.h).
 */
static void guest_gpu_tlbi(u64 operand)
{
    u64 hcr = mrs(HCR_EL2);

    msr(HCR_EL2, hcr | HCR_TGE);
    sysop("isb");
    __asm__ volatile("dsb oshst\n\tsys #0, c8, c1, #2, %0\n\tdsb osh\n\tisb" : : "r"(operand) : "memory");
    msr(HCR_EL2, hcr);
    sysop("isb");
}

#ifdef OB_DCP_FLIP
/* The flip service's MAP: the whole range is DRAM and every 4 KiB page of it is mapped in the guest's stage 2 (identity, so the
 * guest owns that PA). The DCP pool, the TZ ranges and every other range EL2 hid are therefore refused. */
static bool dcp_flip_guest_ram(u64 pa, u64 size)
{
    bool ok = size && pa + size > pa && el2_s2_in_dram(pa) && el2_s2_in_dram(pa + size - 1);

    spin_lock(&el2_vm_s2_lock);
    for (u64 a = pa; ok && a < pa + size; a += SZ_4K)
        ok = el2_s2_ipa_mapped(&el2_vm.s2, a);
    spin_unlock(&el2_vm_s2_lock);
    return ok;
}
#endif

/* `hvc #0`: PSCI, and OpenBoot's own calls in the SMCCC vendor range. */
static void guest_hvc(struct el2_frame *f)
{
    struct el2_vcpu *v = el2_this_vcpu();
    struct el2_status *status = &v->status;

#ifdef TB_SVC /* the Thunderbolt service block (src/tbsvc, TB_SVC=1): answered before the classifier, never on a build without the switch */
    if (tbsvc_fid_is_ours(f->x[0])) {
        tbsvc_el2_hvc(f->x);
        f->elr = el2_resume_elr(f->esr, f->elr);
        return;
    }
#endif
    switch (el2_hvc_classify(f->x[0], el2_guest_cpus())) {
        case EL2_HVC_PSCI:
            guest_psci(f);
            return;
        case EL2_HVC_PSCI_DENIED:
            status->hvc_denied++;
            f->x[0] = PSCI_RET_NOT_SUPPORTED;
            break;
        case EL2_HVC_OB_VERSION:
            f->x[0] = 1;
            break;
        case EL2_HVC_OB_FIQ_DONE:
            status->fiq_done++;
            if (!v->timer_gic) /* retired with the UEFI timer path */
                guest_timer(EL2_VT_FIQ_DONE);
            f->x[0] = 0;
            break;
        case EL2_HVC_OB_BOOT_FAIL:
            {
                u8 fail;
                const char *why;

                if (boot_fail_from_firmware(f->x[1], &fail, &why))
                    guest_stop_with(fail, why);
            }
            status->hvc_unknown++; /* a reason this EL2 does not know */
            f->x[0] = PSCI_RET_NOT_SUPPORTED;
            break;
        case EL2_HVC_OB_WLAN_FW: /* the firmware hands over the N1 blob; about 2 s on this vCPU, prints nothing (its lines go to `wlanpt`) */
#ifdef WLAN_BOOT
            f->x[0] = (u64)wlan_boot_fw(f->x[1], f->x[2], f->x[3]);
#else
            status->hvc_unknown++;
            f->x[0] = PSCI_RET_NOT_SUPPORTED;
#endif
            break;
        case EL2_HVC_OB_GPU_TLBI: /* agxkmd: the GPU TLB invalidate of a user context (TLB.md); one TLBI, prints nothing */
            {
                u64 operand;

                f->x[0] = el2_gpu_tlbi_decode(f->x[1], f->x[2], &operand);
                if (f->x[0] == 0)
                    guest_gpu_tlbi(operand);
            }
            break;
#ifdef OB_DCP_FLIP
        case EL2_HVC_OB_DCP_FLIP: /* agxkmd: display stage 2B (dcp_flip.h); posts at most one DCP command, a MAP walks and flushes both DARTs; prints nothing */
            {
                const u64 a[5] = {f->x[2], f->x[3], f->x[4], f->x[5], f->x[6]};
                u64 out[6];
                bool raise;
#ifdef OB_DCPX
                struct dcpx_req rq;

                /* the display index (x1 bits 16..23): 0 is the flip service as before, 1..4 the dcpext sessions (dcpx_svc_core.h) */
                switch (dcpx_svc_decode(f->x[1], &rq)) {
                    case DCPX_ROUTE_EXT:
                        f->x[0] = (u64)dcpx_el2_ext(&rq, a, dcp_flip_guest_ram, out);
#ifdef OB_DCPX_IRQ
                        if (rq.op == DCPF_OP_SWAP && f->x[0] == DCPF_OK)
                            el2_dcpx_raise(dcpx_el2_kick(rq.sess)); /* the swap's first command leaves now, not at the next tick */
#endif
                        raise = false;
                        break;
                    case DCPX_ROUTE_SVC: /* display 0: DPX_TUNNEL up (EL2 picks the session; try-locks only, no MMIO, print or wait), or DPX_EV_ACK (lock-free) */
                        if (rq.op == DCPX_OP_DPX_EV_ACK) {
                            /* x2 = the port. The line goes low first, then the mask is read and cleared: a call pushed after the read raises the line again at the
                             * next tick, so no event is lost (a spurious one is possible and harmless) */
                            u64 port = f->x[2];
                            u32 intid = 0;

                            if (port >> 8) {
                                f->x[0] = (u64)(s64)DCPF_E_INVALID;
                                for (u32 i = 0; i < 6; i++)
                                    out[i] = 0;
                            } else {
#ifdef TB_SVC_PWR
                                intid = tbsvc_irq_el2_dp_intid((unsigned)port);
#endif
                                if (intid)
                                    el2_vgic_spi_line_now(intid, false);
                                f->x[0] = (u64)dcpx_el2_dpev_ack((unsigned)port, out);
                            }
                        } else
                            f->x[0] = (u64)dcpx_el2_svc(&rq, f->x[2], f->x[3], out);
                        raise = false;
                        break;
                    case DCPX_ROUTE_INVALID:
                        f->x[0] = (u64)(s64)DCPF_E_INVALID;
                        for (u32 i = 0; i < 6; i++)
                            out[i] = 0;
                        raise = false;
                        break;
                    default:
                        f->x[0] = (u64)dcp_flip_hvc(f->x[1], a, out, dcp_flip_guest_ram, &raise);
                        break;
                }
#else
                f->x[0] = (u64)dcp_flip_hvc(f->x[1], a, out, dcp_flip_guest_ram, &raise);
#endif
                for (u32 i = 0; i < 6; i++)
                    f->x[1 + i] = out[i];
                if (raise)
                    el2_vgic_spi_pulse_now(DCPF_INTID);
            }
            break;
#endif
#ifdef SMC_TELEM
        case EL2_HVC_OB_GPU_FLOOR: /* agxkmd: the clock-floor lease (floor_lease.h); at most one 32-bit store of 0, prints nothing */
            f->x[0] = el2_floor_lease_hvc(f->x[1], f->x[2], f->x[3]);
            break;
#endif
        case EL2_HVC_OB_OBHID_CLAIM: /* obhid.sys takes MTP over; up to OBHID_CLAIM_SPIN_MS on this vCPU, prints nothing */
            el2_obhid_claim_regs(ui_mtp_input(), mrs(CNTPCT_EL0), mrs(CNTFRQ_EL0), &f->x[0], &f->x[1]); /* x1: the Port 0 record's Flags on rc 0 */
            break;
#ifndef RELEASE
        case EL2_HVC_OB_OBHID_TEST: /* a debug obhid.sys registers its test-input page; one mailbox store, prints nothing */
            f->x[0] = (u64)el2_obhid_test_hvc(dbg_main_mbox(), f->x[1], f->x[2], f->x[3]);
            break;
#else
        case EL2_HVC_OB_OBHID_TEST: /* never classified in a release build */
#endif
        case EL2_HVC_UNKNOWN:
            status->hvc_unknown++;
            f->x[0] = PSCI_RET_NOT_SUPPORTED;
            break;
    }
    f->elr = el2_resume_elr(f->esr, f->elr);
}

static void count_pmu_trap(const struct el2_sysreg_iss *iss)
{
    struct el2_status *status = &el2_this_vcpu()->status;
    u32 enc = EL2_PMU_ENC(iss->op0, iss->op1, iss->crn, iss->crm, iss->op2);

    status->pmu_traps++;
    for (u32 i = 0; i < ARRAY_SIZE(status->pmu_enc); i++) {
        if (status->pmu_cnt[i] && status->pmu_enc[i] != enc)
            continue;
        status->pmu_enc[i] = enc;
        status->pmu_cnt[i]++;
        return;
    }
}

static volatile u64 s2_vbar_traps;

static bool guest_vbar_write(struct el2_frame *f)
{
    struct el2_sysreg_iss iss;
    u64 vbar;

    if (!el2_iss_decode_sysreg(f->esr, &iss) || !el2_iss_is_vbar_write(&iss))
        return false;
    vbar = iss.rt == 31 ? 0 : f->x[iss.rt];
    if (in_selftest()) {
        u64 ipa = guest_ipa(vbar);

        spin_lock(&el2_vm_proxy_lock);
        el2_vm.s2.vbar = vbar;
        el2_vm.vbar_ipa = ipa;
        spin_unlock(&el2_vm_proxy_lock);
        el2_this_vcpu()->status.vbar_tracked = vbar;
        msr(VBAR_EL12, _el1_vectors_start);
    } else {
        proxy_replace(vbar);
        msr(VBAR_EL12, vbar);
    }
    s2_vbar_traps++;
    f->elr = el2_resume_elr(f->esr, f->elr);
    return true;
}

#ifdef TSO_GUEST
/* HCR_EL2.TACR sends every guest ACTLR_EL1 access here; no fast path completes an EC 0x18 ACTLR move. */
static bool guest_actlr_trap(struct el2_frame *f)
{
    struct el2_vcpu *v = el2_this_vcpu();
    struct el2_sysreg_iss iss;

    if (!el2_iss_decode_sysreg(f->esr, &iss) || !el2_actlr_emulate(&iss, &v->actlr, f->x, v->actlr_mask))
        return false;
    if (iss.read) {
        v->actlr_reads++;
    } else {
        v->actlr_last_write = iss.rt == 31 ? 0 : f->x[iss.rt];
        v->actlr_writes++;
#ifdef TSO_GUEST
        if (v->actlr_refused == EL2_TSO_OK)
            el2_guest_actlr_el12_apply(v->actlr); /* the guest's write lands in the bank it runs on, the selected mask kept on */
#endif
    }
    f->elr = el2_resume_elr(f->esr, f->elr);
    el2_vcpu_sum_publish(v, el2_vm.mpidr[v->idx]); /* counters only; nothing prints while the guest is live */
    return true;
}
#endif

/* A trapped PMU register (HACR_EL2 bit 56): emulated, or false for anything else. */
static bool guest_pmu_trap(struct el2_frame *f)
{
    struct el2_sysreg_iss iss;
    u64 value = 0;

    if (!el2_iss_decode_sysreg(f->esr, &iss) || !el2_pmu_emulate(&iss, mrs(CNTPCT_EL0), &value))
        return false;
    if (iss.read && iss.rt != 31)
        f->x[iss.rt] = value;
    f->elr = el2_resume_elr(f->esr, f->elr);
    count_pmu_trap(&iss);
    return true;
}

/*
 * A synchronous proxy HVC describes the guest's original exception and registers. Complete a PMU move
 * and resume after it; any other exception is forwarded to the real vector instead.
 */
static bool vector_pmu_undef(struct el2_frame *f)
{
    struct el2_status *status = &el2_this_vcpu()->status;
    u64 elr = mrs(ELR_EL12);
    u64 ipa;
    u32 insn;

    status->s2_undef_calls++;
    status->s2_undef_reject = 0;
    if (FIELD_GET(ESR_EC, mrs(ESR_EL12)) != ESR_EC_UNKNOWN) {
        status->s2_undef_reject = 1;
        return false;
    }
    ipa = guest_ipa(elr);
    if (!el2_s2_in_dram(ipa)) {
        status->s2_undef_reject = 2;
        return false;
    }
    insn = *(const u32 *)ipa;
    status->s2_undef_insn = insn;
    if (!el2_insn_pmu_emulate(insn, mrs(CNTPCT_EL0), f->x)) {
        status->s2_undef_reject = 3;
        return false;
    }
    f->elr = elr + 4;
    f->spsr = mrs(SPSR_EL12);
    status->pmu_emulated++;
    return true;
}

/* An instruction abort from the guest at stage 2: the execute-never vector page, or a fault EL2 has no answer for. */
static void s2_abort(struct el2_frame *f)
{
    struct el2_status *status = &el2_this_vcpu()->status;
    u64 hpfar = mrs(HPFAR_EL2);
    u64 vbar;
    bool xn, changed;
    struct s2_open_rec rec;

    /* the tracked table and its execute-never state as one read; nothing below holds the lock, a fatal exit must not */
    spin_lock(&el2_vm_proxy_lock);
    vbar = el2_vm.s2.vbar;
    xn = el2_vm.s2.xn;
    spin_unlock(&el2_vm_proxy_lock);
    rec = (struct s2_open_rec){vbar, f->elr, mrs(ELR_EL12), mrs(ESR_EL12), xn};

    if ((FIELD_GET(ESR_EC, rec.guest_esr) == ESR_EC_DABORT_LOWER) ||
        (FIELD_GET(ESR_EC, rec.guest_esr) == ESR_EC_DABORT)) {
        s2_guest_elr = rec.guest_elr;
        s2_guest_far = mrs(FAR_EL12);
        s2_guest_sp = guest_sp(mrs(SPSR_EL12));
        s2_guest_esr = rec.guest_esr;
    }
    if (!open_trace_pos || memcmp(&rec, &open_trace[(open_trace_pos - 1) & 3], sizeof rec)) {
        open_trace[open_trace_pos & 3] = rec;
        open_trace_pos++;
    }
    if (!(f->far & 0x7f)) {
        status->last_esr = f->esr;
        status->last_elr = f->elr;
        status->last_far = f->far;
        status->last_hpfar = hpfar;
        status->s2_open_vbar = vbar;
        status->s2_open_el1_elr = mrs(ELR_EL12);
    }
    switch (el2_s2_classify(f->esr, hpfar, f->far, xn ? vbar : 0)) {
        case EL2_S2_SYNC_VECTOR:
            if (vector_pmu_undef(f))
                return;
            /* fallthrough */
        case EL2_S2_VECTOR:
            status->s2_passthrough++;
            break;
        case EL2_S2_PAGE:
            status->s2_other++;
            break;
        case EL2_S2_OTHER:
            unexpected(f);
        case EL2_S2_ABORT_HOLE: /* el2_s2_classify never says it */
            unexpected(f);
    }
    /* The guest fetches again from an executable page; the next tick or guest ERET makes it execute-never. This writes a
     * descriptor of the shared map and may take a pool table: the proxy lock (the tracked page), then the stage-2 lock. */
    spin_lock(&el2_vm_proxy_lock);
    spin_lock(&el2_vm_s2_lock);
    changed = el2_s2_xn_vbar(&el2_vm.s2, false);
    sysop("dsb ishst");
    spin_unlock(&el2_vm_s2_lock);
    spin_unlock(&el2_vm_proxy_lock);
    if (changed)
        s2_flush();
}

/*
 * Delivers x as a synchronous exception taken at EL1: ESR_EL12, ELR_EL12, FAR_EL12 and SPSR_EL12 get its values, and EL2 resumes at
 * the synchronous vector the interrupted mode selects (el2_guest_sync_slot of x->spsr_el1), with the PSTATE
 * el2_guest_vector_pstate gives it.
 */
static void guest_inject_sync(struct el2_frame *f, const struct el2_sea *x)
{
    const u32 vec = el2_guest_sync_slot(x->spsr_el1);
    u64 target, vbar, vbar_ipa;

    msr(ESR_EL12, x->esr_el1);
    msr(ELR_EL12, x->elr_el1);
    msr(FAR_EL12, x->far_el1);
    msr(SPSR_EL12, x->spsr_el1);
    proxy_tracked(&vbar, &vbar_ipa);
    if (!el2_s2_proxy_vector(vbar, vbar_ipa, (u64)_el1_vectors_start, vec, &target)) {
        if (in_selftest())
            el2_guest_return(EL2_RUN_ERR_EL1_EXC(vec));
        el2_fatal(f);
    }
    el2_this_vcpu()->status.s2_passthrough++;
    f->spsr = el2_guest_vector_pstate(x->spsr_el1, mrs(SCTLR_EL12));
    proxy_enter_vector(f, vec, target);
}

/*
 * A data abort the vGIC layer refuses to own (a stage-1 PAR fault, an unknown in-window offset)
 * is the guest's own synchronous exception, delivered as taken at EL1: ESR_EL12 gets the abort
 * (EC 0x25 from EL1, 0x24 from EL0), ELR_EL12/SPSR_EL12/FAR_EL12 the fault, and EL2 resumes at
 * the synchronous vector the interrupted mode selects, with the PSTATE el2_guest_vector_pstate
 * gives it. Nothing about it is emulated as GIC.
 */
static void guest_sync_forward(struct el2_frame *f)
{
    struct el2_sea x = {
        .esr_el1 = el2_guest_sync_fwd_esr(f->esr, f->spsr), .far_el1 = f->far, .elr_el1 = f->elr, .spsr_el1 = f->spsr};

    guest_inject_sync(f, &x);
}

#if defined(NVME_MED) || defined(USBPT)
#ifdef NVME_MED
/* Guest data accesses to a real ANS or SART page (unmapped from stage 2 at launch); the mediator's stats take it over. */
static u64 real_ans_touch;

u64 el2_guest_real_ans_touch(void)
{
    return __atomic_load_n(&real_ans_touch, __ATOMIC_RELAXED);
}
#endif

/* A guest data access to a hole in the map below DRAM: counted, and the guest gets a synchronous external abort at its vector. A hole in a USB DART
 * page (USBPT) counts usbpt_dart_touch; every other one is an ANS or SART page. */
static bool s2_hole(struct el2_frame *f)
{
    struct el2_sea x;
    u64 vbar, vbar_ipa, hpfar = mrs(HPFAR_EL2);
    enum el2_s2_abort c;

    spin_lock(&el2_vm_s2_lock);
    c = el2_s2_classify_at(&el2_vm.s2, f->esr, hpfar, f->far, 0);
    spin_unlock(&el2_vm_s2_lock);
    if (c != EL2_S2_ABORT_HOLE)
        return false;
#ifdef WLAN_BOOT
    if (wlan_boot_bar_ipa(hpfar ? el2_s2_hpfar_ipa(hpfar) : f->far))
        return false; /* WLAN_BAR_SEQ: the Bluetooth function's BAR0 pages are EL2's to forward (wlan_boot_handle_dabort) */
#endif
#ifdef TB_SVC_PWR
    if (tbsvc_p0_ipa(hpfar ? el2_s2_hpfar_ipa(hpfar) : f->far))
        return false; /* the page-0 trap of apciec1 / apciec2 emulates it (tbsvc_p0_handle_dabort) */
#endif
#ifdef USBPT
    if (el2_usbpt_is_dart_ipa(hpfar ? el2_s2_hpfar_ipa(hpfar) : f->far))
        usbpt_dart_touch();
    else
#endif
    {
#ifdef NVME_MED
        __atomic_fetch_add(&real_ans_touch, 1, __ATOMIC_RELAXED);
#endif
    }
    proxy_tracked(&vbar, &vbar_ipa);
    el2_sea_compute(f->spsr, f->elr, vbar, f->far, f->esr & ESR_ISS_DABORT_WnR, &x);
    guest_inject_sync(f, &x);
    return true;
}
#endif

/* A stage-2 fault the guest map cannot recover from: the status page names it, then the usual fatal dump prints it after
 * the debug core has the frame (the selftest gets an error code and reads the status page). */
static void __attribute__((noreturn)) s2_fault_fatal(struct el2_frame *f, enum el2_s2_reaction kind, u64 ipa)
{
    struct el2_status *status = &el2_this_vcpu()->status;

    status->s2_fatal_kind = kind;
    status->s2_fatal_ipa = ipa;
    unexpected(f);
}

/*
 * Address size and translation faults of the guest map (el2_s2_react) before anything else looks at the abort:
 * an address size fault splits the 2 MiB block of the faulting IPA into pages and the guest retries; a translation
 * fault on a valid descriptor is retried a bounded number of times. True when the guest can retry.
 */
static bool s2_fault(struct el2_frame *f)
{
    struct el2_vcpu *v = el2_this_vcpu();
    struct el2_status *pub = &el2_state.status; /* the page the debug core reads: the VM totals are published there */
    u64 ipa;
    enum el2_s2_reaction r;

    if (el2_s2_fault_kind(f->esr) == EL2_S2F_OTHER)
        return false;
    ipa = el2_s2_hpfar_ipa(mrs(HPFAR_EL2));
    spin_lock(&el2_vm_s2_lock);
    r = el2_s2_react(&el2_vm.s2, &v->s2_retry, f->esr, ipa);
    sysop("dsb ishst");
    pub->s2_pool_used = el2_vm.s2.pool_used;
    if (r == EL2_S2R_SPLIT)
        pub->s2_splits = ++el2_vm.s2_splits;
    else if (r == EL2_S2R_RETRY)
        pub->s2_split_retry = ++el2_vm.s2_split_retry;
    spin_unlock(&el2_vm_s2_lock);
    switch (r) {
    case EL2_S2R_SPLIT:
        el2_vcpu_note_split(v, ipa, f->esr);
        return true;
    case EL2_S2R_RETRY:
        return true;
    case EL2_S2R_RETRY_LOOP:
    case EL2_S2R_ON_PAGE:
    case EL2_S2R_ABOVE_BLOCK:
    case EL2_S2R_POOL_EMPTY:
        s2_fault_fatal(f, r, ipa);
    case EL2_S2R_NOT_MINE:
        break;
    }
    return false;
}

void el2_guest_sync(struct el2_frame *f)
{
    struct el2_status *status = &el2_this_vcpu()->status;
    u32 ec = FIELD_GET(ESR_EC, f->esr);
    u32 imm = f->esr & 0xffff;

    el2_this_vcpu()->irq_streak = 0;
    track_vbar();
    if (s2_fault(f))
        return;
#if defined(NVME_MED) || defined(USBPT)
    if (ec == ESR_EC_DABORT_LOWER && s2_hole(f))
        return;
#endif
    if (ec == ESR_EC_HVC && imm >= HVC_EL1_VECTOR_0 && imm <= HVC_EL1_VECTOR_15) {
        el1_exception(f, imm - HVC_EL1_VECTOR_0);
        return;
    }
    if (ec == ESR_EC_IABORT_LOWER) {
        s2_abort(f);
        return;
    }
    if (ec == ESR_EC_DABORT_LOWER) {
        switch (el2_vgic_handle_dabort(f)) {
        case EL2_VGIC_EMULATED:
            return;
        case EL2_VGIC_GUEST_FAULT:
            guest_sync_forward(f);
            return;
        case EL2_VGIC_NOT_MINE:
            break;
        }
        switch (el2_vxhci_handle_dabort(f)) {
        case EL2_VGIC_EMULATED:
            return;
        case EL2_VGIC_GUEST_FAULT:
            guest_sync_forward(f);
            return;
        case EL2_VGIC_NOT_MINE:
            break;
        }
#ifdef KD_VUART
        switch (el2_kdvuart_handle_dabort(f)) {
        case EL2_VGIC_EMULATED:
            return;
        case EL2_VGIC_GUEST_FAULT:
            guest_sync_forward(f);
            return;
        case EL2_VGIC_NOT_MINE:
            break;
        }
#endif
#ifdef CPUPERF_CPPC
        switch (el2_cppc_handle_dabort(f)) {
        case EL2_VGIC_EMULATED:
            return;
        case EL2_VGIC_GUEST_FAULT:
            guest_sync_forward(f);
            return;
        case EL2_VGIC_NOT_MINE:
            break;
        }
#endif
#ifdef SMC_TELEM
        switch (el2_smct_handle_dabort(f)) {
        case EL2_VGIC_EMULATED:
            return;
        case EL2_VGIC_GUEST_FAULT:
            guest_sync_forward(f);
            return;
        case EL2_VGIC_NOT_MINE:
            break;
        }
#endif
#ifdef TB_SVC_PWR
        switch (tbsvc_p0_handle_dabort(f)) { /* apciec1 / apciec2 port-config page 0: emulated behind the allowlist (P2c step 2) */
        case EL2_VGIC_EMULATED:
            return;
        case EL2_VGIC_GUEST_FAULT:
            guest_sync_forward(f);
            return;
        case EL2_VGIC_NOT_MINE:
            break;
        }
#endif
#ifdef WLAN_BOOT
        switch ((enum el2_vgic_abort_result)wlan_boot_handle_dabort(f)) {
        case EL2_VGIC_EMULATED:
            return;
        case EL2_VGIC_GUEST_FAULT:
            guest_sync_forward(f);
            return;
        case EL2_VGIC_NOT_MINE:
            break;
        }
#endif
#ifdef ANS_NATIVE
        switch (el2_ans_native_handle_dabort(f)) {
        case EL2_VGIC_EMULATED:
            return;
        case EL2_VGIC_GUEST_FAULT:
            guest_sync_forward(f);
            return;
        case EL2_VGIC_NOT_MINE:
            break;
        }
#endif
#ifndef ANS_NATIVE
        { /* a native obansn installed in the Windows stamps the ANS info page from DriverEntry on every boot, also on an image that serves none: read as zero, write ignored */
            struct el2_mmio_access acc;
            u64 ipa;

            if (el2_abort_ipa(f, &ipa) && ipa >= ANSN_INFO_IPA && ipa < ANSN_INFO_IPA + 4096 && el2_mmio_decode(f->esr, &acc)) {
                if (!acc.write && acc.rt != 31)
                    f->x[acc.rt] = 0;
                f->elr = el2_resume_elr(f->esr, f->elr);
                return;
            }
        }
#endif
#ifdef NVME_MED
        switch (el2_nvme_med_handle_dabort(f)) {
        case EL2_VGIC_EMULATED:
            return;
        case EL2_VGIC_GUEST_FAULT:
            guest_sync_forward(f);
            return;
        case EL2_VGIC_NOT_MINE:
            break;
        }
#endif
    }
    if (ec == ESR_EC_ERET) {
        if (f->esr & 2)
            unexpected(f);
        status->s2_eret++;
        f->elr = mrs(ELR_EL12);
        f->spsr = mrs(SPSR_EL12);
        proxy_arm();
        return;
    }
    if (ec == ESR_EC_MSR && guest_vbar_write(f))
        return;
    if (ec == ESR_EC_MSR && el2_vgic_trace_sysreg(f))
        return;
    if (in_selftest()) {
        if (ec == ESR_EC_HVC && imm == HVC_SELFTEST_RETURN)
            el2_guest_return(f->x[0]);
        if (ec == ESR_EC_HVC && imm == HVC_SELFTEST_VBAR)
            return;
        /* The ready-HVC of the two-core fast-IPI rows: publish *ready and resume, nothing else of
         * the selftest behavior changes. */
        if (ec == ESR_EC_HVC && imm == HVC_SELFTEST_READY) {
            ich_probe_hw_ready();
            return;
        }
        /* The reset-hvc row: SYSTEM_RESET does not come back. reboot(), not psci_dispatch: its
         * console flush would reach the USB console from here. */
        if (ec == ESR_EC_HVC && imm == 0 && f->x[0] == (PSCI_FID_BASE | PSCI_FID_NUMBER_SYSTEM_RESET))
            reboot();
        unexpected(f); /* the probe row reports what the stub met, nothing is emulated */
    }
#ifdef TSO_GUEST
    if (ec == ESR_EC_MSR && guest_actlr_trap(f))
        return;
#endif
    if (ec == ESR_EC_WFI)
        guest_wfi(f);
    else if (ec == ESR_EC_HVC && imm == 0)
        guest_hvc(f);
    else if (ec != ESR_EC_MSR || !guest_pmu_trap(f))
        unexpected(f);
}

/*
 * Apple's world switch (spec 6.5): once the timers are PPIs, a synchronous exit takes both timer
 * FIQs away before the fold, and the entry gives back the run mask as its last write — every
 * bit except those of a timer whose PPI line is high. An IRQ/FIQ exit keeps the mask the guest
 * ran with; its fold raises the fired timer's line, which masks that source from the next entry.
 * The two hooks also bracket the exit for the status page: el2_exit_begin counts it and
 * el2_exit_end its time, the guest held at EL2 from this hook to the entry's.
 */
void el2_guest_world_exit(struct el2_frame *f, void (*handler)(struct el2_frame *f))
{
    struct el2_vcpu *v = el2_this_vcpu();

    /* A vCPU the fatal latch's owner halted (and kicked) parks at its next EL2 entry, before anything is counted or printed. */
    if (__atomic_load_n(&v->halt, __ATOMIC_ACQUIRE))
        halt_park();
    if (v->timer_gic && handler == el2_guest_sync)
        msr(SYS_IMP_APL_VM_TMR_FIQ_ENA_EL2, 0);
    /* the AArch32 entries are fatal and no class of their own: the EL2 GUEST FATAL dump has them */
#ifdef NVME_MED
    if (handler != el2_guest_serr)
        el2_nvme_med_exit_begin();
#endif
    v->exit_open = handler != el2_guest_aarch32;
    if (v->exit_open) {
        v->exit_cls = handler == el2_guest_sync  ? EL2_EXIT_SYNC
                      : handler == el2_guest_irq ? EL2_EXIT_IRQ
                      : handler == el2_guest_fiq ? EL2_EXIT_FIQ
                                                 : EL2_EXIT_SERR;
        v->exit_t0 = mrs(CNTPCT_EL0);
        v->wfi_idle = 0;
        el2_exit_begin(&v->status, v->exit_cls, f->esr, f->elr, v->exit_t0);
    }
    el2_vgic_exit();
}

void el2_guest_world_enter(void)
{
    struct el2_vcpu *v = el2_this_vcpu();

#ifdef TSO_GUEST
    /* First entry and every full re-entry (including the deep-WFI return) restore the EL2 bank and sample all
     * three actual read-backs, so the post-WFI retention is read-back evidence; a refused vCPU is never written
     * again (el2_tso_reentry_step re-arms the attempt flag only while the refusal is EL2_TSO_OK). */
    {
        struct el2_tso_apply_state s = el2_tso_reentry_step(
            (struct el2_tso_apply_state){(u32)v->actlr_refused, v->h2_actlr_attempted});

        v->h2_actlr_attempted = s.attempted;
        if (s.refused == EL2_TSO_OK) {
            el2_guest_actlr_apply(v->actlr_el2);
            el2_guest_actlr_el12_apply(v->actlr);
        }
    }
    el2_guest_actlr_sample(v);
#endif
#ifdef NVME_MED
    el2_nvme_med_exit_poll(); /* before the LR fill: a completion's SPI is delivered by this entry */
#endif
    el2_vgic_enter();
    {
        bool busy = false;

#ifdef NVME_MED
        busy = el2_nvme_med_busy();
#endif
        v->fast_deadline = mrs(CNTPCT_EL0) + el2_fast_bound_ticks(mrs(CNTFRQ_EL0), busy);
    }
    if (v->exit_open) {
        el2_exit_end(&v->status, v->exit_cls, mrs(CNTPCT_EL0) - v->exit_t0 - v->wfi_idle);
        v->exit_open = false;
    }
    if (v->timer_gic)
        msr(SYS_IMP_APL_VM_TMR_FIQ_ENA_EL2, el2_timer_run_mask(el2_vgic_timer_lines()));
}

void el2_guest_timer_handoff(void)
{
    struct el2_vcpu *v = el2_this_vcpu();

    v->timer_gic = true;
    msr(HCR_EL2, el2_vtimer_retire(&v->vtimer, mrs(HCR_EL2)));
}

/*
 * IMO is 1: physical IRQs come here; the ICH probe owns the path while a row runs. For a launched
 * guest the vGIC maintenance IRQ is serviced (el2_vgic_irq after the exit fold, the refill at the
 * entry). Any other IRQ counts in irq_ignored and extends a run that a sync exit or an expected
 * maintenance ends; at VGIC_IRQ_STREAK_BOUND the guest is stopped loudly rather than re-entered
 * into a line nothing clears.
 */
void el2_guest_irq(struct el2_frame *f)
{
    struct el2_vcpu *v = el2_this_vcpu();
    struct el2_status *status = &v->status;
    bool bound;

    if (in_selftest()) {
        el1_probe_irq();
        return;
    }
#if defined(USBPT) || defined(ANS_NATIVE)
    /* the AIC-to-vGIC forwarder first: a taken row event is a raised vGIC line and does not extend the streak */
    if (el2_usbpt_irq_take())
        return;
#elif defined(WLAN_BOOT)
    /* the passed Bluetooth function's MSI (one AIC reader per build: not with USBPT, whose take reads the event first) */
    if (wlan_boot_irq_take())
        return;
#endif
#if !defined(USBPT) && defined(AGX_EXT)
    /* the same, GPU-only build: one event read, the GPU rows beside nothing */
    if (el2_agx_irq_take())
        return;
#endif
    bound = vgic_irq_streak(&v->irq_streak, el2_vgic_irq());

    if (!v->irq_streak)
        return; /* expected maintenance */
    status->irq_ignored++;
    if (v->irq_streak > status->irq_unknown_streak_max)
        status->irq_unknown_streak_max = v->irq_streak;
    if (!bound)
        return;
    v->guest_live = false;
    printf("\n!!! EL2 IRQ STORM: %u physical IRQs in a row not serviced, no sync exit between\n", v->irq_streak);
    el2_vgic_irq_dump();
    el2_fatal(f);
}

void el2_guest_serr(struct el2_frame *f)
{
#ifdef NVME_MED
    if (el2_nvme_med_serr(f))
        return;
#endif
    unexpected(f);
}

/* The AArch32 vectors: no core of this SoC has AArch32, HCR_EL2.RW is 1. */
void el2_guest_aarch32(struct el2_frame *f)
{
    unexpected(f);
}

/* Stage 2 refused the zero-copy GOP's maps. The pool would stay guest-writable while the coprocessor uses it, so
 * there is no launch: the guest has not run, the log is cleaned to PoC and the core parks. */
static void __attribute__((noreturn)) zc_stage2_refused(const struct el2_guest_zc *zc)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();

    printf("\n!!! EL2 zero-copy GOP: stage 2 refused fb [%llx, +%llx) or the DCP pool [%llx, +%llx), no launch\n",
           (unsigned long long)zc->fb_base, (unsigned long long)zc->fb_size, (unsigned long long)zc->pool_base,
           (unsigned long long)zc->pool_size);
    if (mb)
        mb->main_stage = DBG_STAGE_PARKED;
    dc_civac_range((void *)LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE);
    sysop("dsb sy");
    for (;;) {
        cpuperf_park_hook(); /* no vCPU ticks again on this path: keep the drop retried (empty without CPUPERF_GUARD) */
        sysop("wfe");
    }
}

#ifdef OB_DCPX
/* The dcpext sessions' DMA (pools, DART table pages) and registers must not stay reachable from the guest while a session runs: stage 2 could not take
 * the plan's ranges (or one is still mapped afterwards), or there is no plan that holds every latched session. The guest has not run: the log is
 * cleaned to PoC and the core parks (zc_stage2_refused pattern). */
static void __attribute__((noreturn)) dcpx_hide_refused(const struct dcpx_hide_fail *f)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();

    printf("\n!!! dcpx hide: %s (range %u, kind %u, at %llx), no launch\n",
           f->why == DCPX_HF_UNMAP ? "stage 2 could not unmap" : f->why == DCPX_HF_MAPPED ? "still mapped after the unmap" : "no complete hide plan",
           f->idx, f->kind, (unsigned long long)f->pa);
    if (mb)
        mb->main_stage = DBG_STAGE_PARKED;
    dc_civac_range((void *)LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE);
    sysop("dsb sy");
    for (;;) {
        cpuperf_park_hook(); /* no vCPU ticks again on this path: keep the drop retried (empty without CPUPERF_GUARD) */
        sysop("wfe");
    }
}

/* the pass line of the hide (hold console): what went out of the guest's stage 2, and whether the guest mapped iBoot's table pages before */
static void dcpx_hide_report(const struct dcpx_hide_plan *p, const struct dcpx_hide_fail *f)
{
    u32 blocks = 0, pages = 0, mmio = 0;

    for (u32 i = 0; i < p->nrng; i++) {
        blocks += p->rng[i].kind == DCPX_HR_DRAM_BLOCK;
        pages += p->rng[i].kind == DCPX_HR_DRAM_PAGE;
        mmio += p->rng[i].kind == DCPX_HR_MMIO_PAGE;
    }
    printf("dcpx: hide pools %u blocks %u pages %u tables %u (iBoot table pages mapped-before=%s) mmio %u : ok\n", dcpx_el2_pool_count(), blocks,
           pages, p->ntbl, f->tbl_mapped_before ? "Y" : "N", mmio);
}

#ifdef AGX_GUEST
static void dcpx_hide_list(const struct dcpx_hide_plan *p)
{
    for (u32 i = 0; i < p->nrng; i++)
        el2_agx_guest_hide(p->rng[i].pa, p->rng[i].len,
                           p->rng[i].kind == DCPX_HR_MMIO_PAGE ? "dcpx registers" : p->rng[i].kind == DCPX_HR_DRAM_BLOCK ? "dcpx pool" : "dcpx table", true);
}
#endif
#endif

#ifdef OBMEDIA
/* The RAM media are EL2's alone: the loaded stick content leaves the guest's stage 2 before it runs. A reservation that cannot be unmapped
 * would be guest-writable, so there is no launch (as the ANS pages below): the log is cleaned and the core parks. */
static void obmedia_unmap_or_refuse(void)
{
    u64 base, size;

    if (!el2_obmedia_range(&base, &size))
        return;
#ifdef AGX_GUEST
    el2_agx_guest_hide(base, size, "obmedia ram", true);
#endif
    if (el2_s2_unmap(&el2_vm.s2, base, size)) {
        s2_flush();
        return;
    }
    volatile struct dbg_mbox *mb = dbg_main_mbox();

    printf("\n!!! vmsc: stage 2 could not unmap the RAM media [%llx, +%llx), no launch\n", (unsigned long long)base,
           (unsigned long long)size);
    if (mb)
        mb->main_stage = DBG_STAGE_PARKED;
    dc_civac_range((void *)LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE);
    sysop("dsb sy");
    for (;;) {
        cpuperf_park_hook(); /* no vCPU ticks again on this path: keep the drop retried (empty without CPUPERF_GUARD) */
        sysop("wfe");
    }
}
#endif

/*
 * The regions the memory controller keeps from the application processor (mcc_carveouts; on the M5 Pro the ANS region and region-id-4 of
 * the carveout map, mcc.c) leave the guest's stage 2 before it runs. No access to them can succeed: the hardware answers a load with an
 * external abort and a bus error. Mapped, they are one more place a speculative access can reach, and that bus error then arrives as an
 * SError with nothing to attribute it to (task-serror-rootcause-report.md). Nothing is hidden from the guest: the firmware's memory map and
 * the ACPI tables never offered these ranges, and an access now stops at EL2 with its address (dump_fatal) instead of as an SError. A range
 * that cannot be unmapped is reported and the launch goes on as it did before this existed.
 */
static void tz_unmap(void)
{
    for (size_t i = 0; i < mcc_carveout_count; i++) {
        int pages;

#ifdef AGX_GUEST
        el2_agx_guest_hide(mcc_carveouts[i].base, mcc_carveouts[i].size, mcc_carveouts[i].band ? "tz band" : "tz", false);
#endif
        pages = el2_s2_unmap_range(&el2_vm.s2, mcc_carveouts[i].base, mcc_carveouts[i].size);

        if (pages < 0)
            printf("tz-s2: could NOT unmap 0x%lx size 0x%lx, the guest keeps a map of it\n", mcc_carveouts[i].base, mcc_carveouts[i].size);
        else
            printf("tz-s2: unmap 0x%lx size 0x%lx, %d pages%s\n", mcc_carveouts[i].base, mcc_carveouts[i].size, pages, mcc_carveouts[i].band ? " (guard band)" : "");
    }
    if (mcc_carveout_count)
        s2_flush();
    else
        printf("tz-s2: no region known, nothing unmapped\n");
}

#ifdef NVME_MED
static void ans_range_line(void *ctx, u64 base, u64 size, const char *shared)
{
    (void)ctx;
#ifdef AGX_GUEST
    el2_agx_guest_hide(base, size, "ans-sart", true);
#endif
    printf("nvme-s2: unmap 0x%llx size 0x%llx shared=%s%s\n", (unsigned long long)base, (unsigned long long)size,
           shared ? "/arm-io/" : "none", shared ? shared : "");
}

/* The real ANS and SART pages leave the guest's stage 2 before it runs. A page that cannot be unmapped would stay guest-writable
 * while EL2 owns the coprocessor, so there is no launch: the guest has not run, the log is cleaned and the core parks. */
static void ans_unmap_or_refuse(void)
{
    u32 pages = el2_s2_unmap_ans_report(&el2_vm.s2, adt, ans_range_line, NULL);

    if (pages != EL2_S2_ANS_FAILED && pages) {
        printf("nvme-s2: %u pages unmapped\n", pages);
        s2_flush();
        return;
    }
    volatile struct dbg_mbox *mb = dbg_main_mbox();

    printf("\n!!! nvme-s2: stage 2 could not unmap the ANS and SART pages, no launch\n");
    if (mb)
        mb->main_stage = DBG_STAGE_PARKED;
    dc_civac_range((void *)LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE);
    sysop("dsb sy");
    for (;;) {
        cpuperf_park_hook(); /* no vCPU ticks again on this path: keep the drop retried (empty without CPUPERF_GUARD) */
        sysop("wfe");
    }
}
#endif

#ifdef NVME_REHEARSAL
/* The rehearsal overlay holds what the guest "wrote": it is EL2's alone. A reservation that cannot be unmapped would be guest-writable, so no launch. */
static void reh_unmap_or_refuse(void)
{
    u64 base, size;

    if (!el2_nvme_reh_range(&base, &size))
        return;
#ifdef AGX_GUEST
    el2_agx_guest_hide(base, size, "rehearsal overlay", true);
#endif
    if (el2_s2_unmap(&el2_vm.s2, base, size)) {
        s2_flush();
        return;
    }
    volatile struct dbg_mbox *mb = dbg_main_mbox();

    printf("\n!!! nvme-reh: stage 2 could not unmap the overlay [%llx, +%llx), no launch\n", (unsigned long long)base, (unsigned long long)size);
    if (mb)
        mb->main_stage = DBG_STAGE_PARKED;
    dc_civac_range((void *)LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE);
    sysop("dsb sy");
    for (;;) {
        cpuperf_park_hook(); /* no vCPU ticks again on this path: keep the drop retried (empty without CPUPERF_GUARD) */
        sysop("wfe");
    }
}
#endif

#ifdef USBPT
#ifdef AGX_GUEST
static void usb_dart_hide(void *ctx, u64 base, u64 size, const char *shared)
{
    (void)ctx;
    (void)shared;
    el2_agx_guest_hide(base, size, "usb dart", true);
}
#endif
static void usbpt_unmap_or_refuse(void)
{
    u32 pages;
    int rc = 0;

    if (!el2_usbpt_ports()) {
        if (el2_usbpt_tbl.n) /* no port passed, but a row of another passed device (the native ANS line): the forwarder still runs */
            el2_vgic_set_hw_table(&el2_usbpt_tbl);
        return;
    }
    /* the DART pages and the table pages leave the guest's stage 2: a write there would be a write to the DMA map of the passed ports */
#ifdef AGX_GUEST
    pages = el2_s2_unmap_usbpt_dart_report(&el2_vm.s2, adt, el2_usbpt_ports(), usb_dart_hide, NULL);
    {
        u64 tb, ts;

        if (el2_usbpt_table_range(&tb, &ts))
            el2_agx_guest_hide(tb, ts, "usb dart table", true);
    }
#else
    pages = el2_s2_unmap_usbpt_dart(&el2_vm.s2, adt, el2_usbpt_ports());
#endif
    if (pages == EL2_S2_ANS_FAILED || !el2_usbpt_unmap_table(&el2_vm.s2)) {
        printf("\n!!! usbpt: stage 2 could not unmap the DART or table pages, no launch\n");
        rc = -1;
    } else {
        s2_flush();
        rc = el2_usbpt_launch_check(&el2_vm.s2);
    }
    if (rc) {
        volatile struct dbg_mbox *mb = dbg_main_mbox();

        if (mb)
            mb->main_stage = DBG_STAGE_PARKED;
        dc_civac_range((void *)LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE);
        sysop("dsb sy");
        for (;;) {
            cpuperf_park_hook(); /* no vCPU ticks again on this path: keep the drop retried (empty without CPUPERF_GUARD) */
            sysop("wfe");
        }
    }
    /* once, before the first guest entry: the rows stay masked until Windows enables its SPI */
    el2_vgic_set_hw_table(&el2_usbpt_tbl);
}
#elif defined(ANS_NATIVE)
/* ANS_NATIVE without USBPT: no port is passed, but the native ANS completion line is a row of the forwarder (el2_ans_native.c): the table is installed, once,
 * before the first guest entry; the row stays masked until the driver's interrupt object enables its SPI. No row (the ADT names no line): nothing is installed. */
static void ans_native_fwd_install(void)
{
    if (el2_usbpt_tbl.n)
        el2_vgic_set_hw_table(&el2_usbpt_tbl);
}
#endif

#ifdef AGX_GUEST
static bool agx_s2_mapped(void *ctx, u64 ipa)
{
    return el2_s2_ipa_mapped(ctx, ipa);
}

/* Task H (DESIGN.md sections 4, 6, 7): the launch gate and the GFX power step, once, before the guest's first entry. A refusal is a launch that does not
 * happen: no guest has run, so, as for every other refusal at this point (ANS, USB DART, RAM media), the log is cleaned and the core parks. */
static void agx_guest_launch_gate(void)
{
    volatile struct dbg_mbox *mb;

    if (el2_agx_guest_check(adt, agx_s2_mapped, &el2_vm.s2) == 0) {
        dc_civac_range((void *)LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE);
        sysop("dsb sy");
        return;
    }
    mb = dbg_main_mbox();
    printf("\n!!! agx guest gate refused the launch, no guest\n");
    if (mb)
        mb->main_stage = DBG_STAGE_PARKED;
    dc_civac_range((void *)LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE);
    sysop("dsb sy");
    for (;;) {
        cpuperf_park_hook(); /* no vCPU ticks again on this path: keep the drop retried (empty without CPUPERF_GUARD) */
        sysop("wfe");
    }
}
#endif

bool el2_guest_s2_pool_range(u64 *base, u64 *size)
{
    *base = (u64)(uintptr_t)el2_vm.s2_pool;
    *size = (u64)el2_vm.s2_pool_count * sizeof *el2_vm.s2_pool;
    return el2_vm.s2_pool_count != 0;
}

bool el2_guest_vcpus_range(u64 *base, u64 *size)
{
    *base = (u64)(uintptr_t)el2_vm.vcpu_mem;
    *size = (u64)el2_vm.vcpu_mem_count * sizeof(struct el2_vcpu);
    return el2_vm.vcpu_mem_count != 0;
}

int el2_guest_s2_pool_reserve(u64 win_base, u64 win_size)
{
    u32 want = el2_s2_pool_tables_for(win_size);
    size_t bytes = (size_t)want * sizeof *el2_vm.s2_pool;
    u64 (*p)[EL2_S2_TABLE_ENTRIES];

    /* A pool kept from an earlier prepare must also be clear of this window: its base may have moved. */
    if (el2_vm.s2_pool_count >= want &&
        el2_s2_pool_fits((u64)(uintptr_t)el2_vm.s2_pool, (u64)el2_vm.s2_pool_count * sizeof *el2_vm.s2_pool, win_base,
                         (u64)(uintptr_t)_base, (u64)(_end - _base)))
        return 0;
    if (el2_vm.s2_pool) {
        free(el2_vm.s2_pool);
        el2_vm.s2_pool = NULL;
        el2_vm.s2_pool_count = 0;
    }
    /* dlmalloc panics rather than return NULL, and heapblock moves a block past the holes without an error, so the
     * address is checked: inside DRAM, below the window, clear of the image, and not moved by a hole. */
    p = memalign(SZ_4K, bytes);
    if (!p || !el2_s2_pool_fits((u64)(uintptr_t)p, bytes, win_base, (u64)(uintptr_t)_base, (u64)(_end - _base)) ||
        heap_holes_skip((uintptr_t)p, bytes, SZ_4K) != (uintptr_t)p) {
        printf("el2: s2 pool of %u tables (%lu bytes) at 0x%lx is not usable: launch refused\n", want, (u64)bytes,
               (u64)(uintptr_t)p);
        if (p) /* a refused block is given back, or every retried prepare would take another one */
            free(p);
        return -ENOMEM;
    }
    el2_vm.s2_pool = p;
    el2_vm.s2_pool_count = want;
    return 0;
}

void el2_guest_s2_pool_print(void)
{
    printf("el2: s2 pool %u tables at 0x%lx end 0x%lx\n", el2_vm.s2_pool_count, (u64)(uintptr_t)el2_vm.s2_pool,
           (u64)(uintptr_t)(el2_vm.s2_pool + el2_vm.s2_pool_count));
}

int el2_guest_vcpus_reserve(u32 cpus, u32 boot, u64 win_base)
{
    u32 want = el2_vcpus_extra(cpus, boot);
    size_t bytes = (size_t)want * sizeof(struct el2_vcpu);
    struct el2_vcpu *p;

    /* A block kept from an earlier prepare must also be clear of this window. */
    if (el2_vm.vcpu_mem_count >= want &&
        (!el2_vm.vcpu_mem_count || el2_vcpus_fit((u64)(uintptr_t)el2_vm.vcpu_mem,
                                                 (u64)el2_vm.vcpu_mem_count * sizeof(struct el2_vcpu), win_base,
                                                 (u64)(uintptr_t)_base, (u64)(_end - _base))))
        return 0;
    if (el2_vm.vcpu_mem) {
        free(el2_vm.vcpu_mem);
        el2_vm.vcpu_mem = NULL;
        el2_vm.vcpu_mem_count = 0;
    }
    if (!want)
        return 0;
    /* As the split pool: dlmalloc panics rather than return NULL and heapblock moves a block past the holes without an error,
     * so the address is checked. The block holds the EL2 frames and stacks of the guest's cores, which must lie outside
     * the guest's window, and the launch must not have to allocate. */
    p = memalign(SZ_16K, bytes);
    if (!p || !el2_vcpus_fit((u64)(uintptr_t)p, bytes, win_base, (u64)(uintptr_t)_base, (u64)(_end - _base)) ||
        heap_holes_skip((uintptr_t)p, bytes, SZ_16K) != (uintptr_t)p) {
        printf("el2: %u vCPU structs (%lu bytes) at 0x%lx are not usable: launch refused\n", want, (u64)bytes,
               (u64)(uintptr_t)p);
        if (p)
            free(p);
        return -ENOMEM;
    }
    el2_vm.vcpu_mem = p;
    el2_vm.vcpu_mem_count = want;
    return 0;
}

bool el2_guest_vcpus_cover(u32 cpus, u32 boot)
{
    return el2_vcpus_extra(cpus, boot) <= el2_vm.vcpu_mem_count;
}

/*
 * One vCPU per guest core below guest_cpus, indexed by the cpu number (TPIDR_EL2 of that core). The launching core's is
 * `el2_state`; the others are the zeroed structs of the block el2_guest_vcpus_reserve took in uefi_prepare (a zeroed vCPU is off),
 * handed out in cpu order. Nothing is allocated here and nothing can fail or print: the launch runs after the window check, and
 * uefi_prepare refused a count the block does not cover (el2_guest_vcpus_cover). A slot a selftest left pointing at el2_state
 * on another core is cleared first.
 */
static void el2_vm_alloc_vcpus(u32 guest_cpus)
{
    u32 boot = (u32)mrs(TPIDR_EL2);
    u32 used = 0;

    for (u32 i = 0; i < MAX_CPUS; i++)
        el2_vcpu_ptr[i] = NULL;
    el2_vcpu_ptr[boot] = &el2_state;
    el2_state.idx = boot;
    el2_state.halt = 0;
    el2_state.halted = 0;
    el2_state.wake_hint = 0;
    for (u32 i = 0; i < guest_cpus && i < MAX_CPUS && used < el2_vm.vcpu_mem_count; i++) {
        if (i == boot)
            continue;
        el2_vcpu_ptr[i] = &el2_vm.vcpu_mem[used++];
        memset(el2_vcpu_ptr[i], 0, sizeof(struct el2_vcpu));
        el2_vcpu_ptr[i]->idx = i;
    }
}

void __attribute__((noreturn)) el2_guest_launch_uefi(u64 entry, u64 handoff, u64 stack_top, u64 wb_base,
                                                     u64 wb_size, const struct el2_guest_zc *zc
#ifdef OB_DCPX
                                                     , const struct el2_guest_hide *hide
#endif
                                                     )
{
    struct el2_guest_policy policy = {
        .pmu_trap = EL2_GUEST_POLICY & EL2_POLICY_PMU_TRAP,
        .midr = mrs(MIDR_EL1),
        .mpidr = mrs(MPIDR_EL1),
        .cptr_now = mrs(CPTR_EL2),
    };
    struct el2_guest_regs r;
    struct el1_entry_regs e;

    el2_guest_regs_for(&policy, &r);
    el1_entry_regs_for(entry, handoff, stack_top, (u64)_el1_vectors_start, &e);
    /* A guest with its MMU off fetches the vectors from PoC, as el1_probe's stubs. */
    dc_cvac_range(_el1_vectors_start, EL1_VECTORS_SIZE);
    sysop("dsb sy");

    msr(DAIF, 0xf << 6);
    el2_vm_alloc_vcpus(el2_guest_cpus());
    {
        u64 hw[MAX_CPUS] = {0};

        for (u32 i = 0; i < el2_guest_cpus() && i < MAX_CPUS; i++)
            hw[i] = smp_get_mpidr((int)i);
        el2_vm_prepare(&r, el2_guest_cpus(), hw);
    }
    el2_vcpu_prepare(&e);
    /* vCPU0's page lists every vCPU's own page, so the monitor reaches the per-vCPU numbers from the one address it has. */
    for (u32 i = 0; i < MAX_CPUS; i++)
        el2_state.status.vcpu_status[i] = el2_vcpu_ptr[i] ? (u64)(uintptr_t)&el2_vcpu_ptr[i]->status : 0;
    /* The rows of `monitor el2cpus`: every vCPU's, with its MPIDR and state, before the first guest instruction (the count is in the mailbox). */
    for (u32 i = 0; i < MAX_CPUS; i++)
        if (el2_vcpu_ptr[i])
            el2_vcpu_sum_publish(el2_vcpu_ptr[i], el2_vm.mpidr[i]);
    /* Memory for the splits the guest's faults ask for, reserved before the overlap check of the window. */
    el2_s2_set_pool(&el2_vm.s2, el2_vm.s2_pool, el2_vm.s2_pool_count);
    el2_state.status.s2_pool_tables = EL2_S2_POOL_TABLES + el2_vm.s2_pool_count;
    /* The debug core reads the shadow write-back; a guest map of it that is not would be a
     * mismatched-attribute alias (observation: write-back on both sides). Only FWB
     * lets stage 2 make it write-back. The range is whole 2 MiB blocks of the tables just built, so
     * it is not refused; nothing may print here (the log ring is cleaned). The guest has not run:
     * the flush drops what the walk in prepare cached. */
    if (wb_size) {
        (void)el2_s2_force_wb(&el2_vm.s2, wb_base, wb_size);
        msr(HCR_EL2, mrs(HCR_EL2) | HCR_FWB);
        /* FWB is part of the vCPU control set: the tables are now FWB-coded for every core, so each secondary's el2_vcpu_prepare must load it. */
        el2_vm.regs.hcr |= HCR_FWB;
        s2_flush();
        el2_state.status.s2_hcr = mrs(HCR_EL2);
    }
    /* The zero-copy GOP: the guest writes the buffer and the display reads it, so Normal non-cacheable here (EL2 has
     * filled it with opaque black and cleaned and invalidated it, uefi_launch); never force_wb on the same range, it would undo this.
     * The pool goes unmapped. The tables were just built (no split), so whole blocks cannot be refused; if they are
     * the guest does not run. TLBI as for the shadow above. */
    if (zc) {
        if ((zc->fb_size && !el2_s2_force_nc(&el2_vm.s2, zc->fb_base, zc->fb_size)) ||
            !el2_s2_unmap(&el2_vm.s2, zc->pool_base, zc->pool_size))
            zc_stage2_refused(zc);
        s2_flush();
    }
#ifdef AGX_GUEST
    /* task H: the list of ranges stage 2 hides or protects, built as they are hidden, for the launch gate below */
    el2_agx_guest_begin();
    if (zc)
        el2_agx_guest_hide(zc->pool_base, zc->pool_size, "dcp pool", false);
#endif
#ifdef OB_DCPX
    {
        /* D1: the latch of the other images is the hide here. The plan must hold every session latched now (R-D4); every listed range leaves stage 2 and
         * is asked again, page by page; a launch that cannot do that parks before the first guest instruction. Whole blocks go first, before any page split. */
        struct dcpx_hide_fail hf = {.why = DCPX_HF_PLAN, .kind = 0xff};

        if (!hide || dcpx_hide_apply(&el2_vm.s2, hide->plan, dcpx_el2_latched_mask(), &hf))
            dcpx_hide_refused(&hf);
        s2_flush();
#ifdef AGX_GUEST
        dcpx_hide_list(hide->plan);
#endif
        dcpx_hide_report(hide->plan, &hf);
        /* SEC appends to the ring with the MMU off: the pass line must not stay dirty in a cache line over its bytes */
        dc_civac_range((void *)LIFELINE_REGION_BASE, LIFELINE_REGION_SIZE);
        sysop("dsb sy");
    }
#endif
    tz_unmap(); /* after force_wb, which takes only tables nothing has split */
#ifdef NVME_MED
    ans_unmap_or_refuse();
#endif
#ifdef OBMEDIA
    obmedia_unmap_or_refuse();
#endif
#ifdef NVME_REHEARSAL
    reh_unmap_or_refuse();
#endif
#ifdef USBPT
    usbpt_unmap_or_refuse();
#elif defined(ANS_NATIVE)
    ans_native_fwd_install();
#endif
#ifdef TB_SVC_PWR
    (void)tbsvc_rc_el2_isolate(&el2_vm.s2); /* page 0 of apciec1 / apciec2, their DARTs and piodma leave stage 2; refused INSTALL on a failure, never a parked launch */
    s2_flush();
#endif
#ifdef WLAN_BOOT
    /* the N1 module's DMA memory and tables are EL2's: a block that cannot leave stage 2 keeps the module unbooted (nothing prints here) */
    if (wlan_boot_s2_unmap(&el2_vm.s2))
        s2_flush();
#endif
#ifdef AGX_EXT
    el2_agx_fwd_install();
#endif
#ifdef AGX_GUEST
    agx_guest_launch_gate();
#endif
    if (EL2_GUEST_POLICY & EL2_POLICY_PMU_CATCH) {
        el2_guest_catch_vectors();
        el2_pmu_fast_dram_end = EL2_S2_DRAM_END;
        __atomic_store_n(&el2_pmu_fast_on, el2_pmu_fast_window_ok(), __ATOMIC_RELEASE);
    }
#ifdef OB_DCPX
    {
        u32 dpm = 0; /* bit p: port p has a DP event line (the TB record's DP_EV, after tbsvc_irq_el2_init); without it FWD is refused */

#ifdef TB_SVC_PWR
        for (u32 p = 2; p <= 3; p++)
            if (tbsvc_irq_el2_dp_intid(p))
                dpm |= 1u << p;
#endif
        dcpx_el2_set_dp_ports(dpm);
#ifdef OB_DCPX_LAB_GOP
#ifdef OB_DCP_FLIP /* OB_DCPX needs OB_DCP_FLIP (Makefile) */
        dcpx_el2_lab_gop_ram(dcp_flip_guest_ram); /* W3 A5 (lab): the stage 2 check of the GOP's MAP */
#endif
#endif
    }
#endif
    el2_state.status.policy = EL2_GUEST_POLICY;
    el2_guest_arm_tick();
    el2_guest_enter();
}
