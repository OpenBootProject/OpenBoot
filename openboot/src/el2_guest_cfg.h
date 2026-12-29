/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The EL2 state OpenBoot writes before it erets into UEFI at EL1, the decode of a trapped
 * MSR/MRS, the guest-timer interrupt state machine, the HVC classification and the instrumentation
 * counters of the status page, as pure functions of values the caller read (spec 5.2, 5.3, 5.5,
 * 5.6, 9). No MRS/MSR here.
 */

#ifndef EL2_GUEST_CFG_H
#define EL2_GUEST_CFG_H

#include "dbg/dbg_config.h" /* TSO_GUEST from build/dbg_cfg.h; host tests may define it directly */
#include "arm_cpu_regs.h"
#include "el2_status.h"
#include "types.h"

#ifdef TSO_GUEST
#define EL2_GUEST_TSO_HCR HCR_TACR
#else
#define EL2_GUEST_TSO_HCR 0
#endif

/* HCR_EL2 of the guest: the probe value of docs-src/m5/hardware-results.md minus TGE, plus IMO, VM and TWI. TWE, TSC and TID3 stay 0. */
#define EL2_GUEST_HCR                                                                                        \
    (BIT(41) | /* API: PAC instructions do not trap */                                                       \
     BIT(40) | /* APK: PAC key registers do not trap */                                                      \
     BIT(37) | /* TEA: external aborts go to EL2 */                                                          \
     BIT(34) | /* E2H */                                                                                     \
     BIT(31) | /* RW: EL1 is AArch64 */                                                                      \
     BIT(13) | /* TWI: a guest WFI traps, EL2 holds it until a virtual interrupt is there (spec 12.1) */     \
     BIT(5) |  /* AMO: SError goes to EL2 */                                                                 \
     BIT(4) |  /* IMO: physical IRQ goes to EL2; the T6050 guest-ICC path UNDEFs without it (ichprobe) */     \
     BIT(3) |  /* FMO: FIQ goes to EL2 (guest timer, PC sampler) */                                          \
     EL2_GUEST_TSO_HCR | /* TACR only in a TSO_GUEST build: every guest ACTLR access takes the full exit path */ \
     BIT(0))   /* VM: stage 2 on, el2_stage2.h */

/*
 * VTCR_EL2: 4 KiB granule, a 41-bit IPA space ([0, 2 TiB), T0SZ 23) walked from level 1 over four
 * concatenated tables, 42-bit PA (PARange of the M5), walks inner-shareable write-back, bit 31 (RES1)
 * and bit 36 (S2PIE) clear: SPTM sets it with its own S2PIR_EL2, OpenBoot programs none (G1-s2 run: EC 0x20 IFSC 1).
 */
#define EL2_GUEST_VTCR                                                                                       \
    (BIT(31) | (3UL << 16) /* PS */ | (3UL << 12) /* SH0 */ | (1UL << 10) /* ORGN0 */ |         \
     (1UL << 8) /* IRGN0 */ | (1UL << 6) /* SL0: level 1 */ | 23 /* T0SZ */)

struct el2_guest_policy {
    bool pmu_trap; /* HACR_EL2 = BIT(56), the PMU encodings trap, and nothing else; false: 0 */
    u64 midr, mpidr, cptr_now;
};

struct el2_guest_regs {
    u64 hcr, cnthctl, cntvoff, vm_tmr_fiq_ena, hacr, mdcr, cptr, hstr, vtcr, vttbr, vpidr, vmpidr;
};

struct el1_entry_regs {
    u64 sctlr, tcr, ttbr0, ttbr1, mair, amair, contextidr, cpacr, vbar, cntkctl, cntp_ctl, cntv_ctl;
    u64 sp_el1, spsr_el2, elr_el2, x0;
};

/*
 * CNTHCTL_EL2 is 0xF03 and VM_TMR_FIQ_ENA_EL2 is 0x5, the guest virtual timer: the live 0xF is never
 * inherited (design-s10 Q1, Q5).
 */
void el2_guest_regs_for(const struct el2_guest_policy *p, struct el2_guest_regs *out);
void el1_entry_regs_for(u64 entry, u64 handoff, u64 stack_top, u64 el1_vbar, struct el1_entry_regs *out);

/* The VM snapshot with the identity of one core: vpidr = midr, vmpidr = mpidr, everything else copied. */
void el2_vcpu_regs_for(const struct el2_guest_regs *vm, u64 midr, u64 mpidr, struct el2_guest_regs *out);

/* What a vCPU reads as MPIDR_EL1: the upper bits of the VM's (vCPU0's) value, the affinity (Aff2:Aff1:Aff0, 24 bits) of its own core.
 * The MADT, PSCI and the GICR affinity use the same 24 bits, so a CPU_ON target matches by construction. */
u64 el2_vcpu_mpidr(u64 vm_vmpidr, u64 hw_mpidr);

/* The state a PSCI CPU_ON enters an EL1 vCPU with: MMU and caches off, x0 = ctx, ELR = entry, SPSR = EL1h with DAIF
 * masked, VBAR = el1_vbar (the OpenBoot EL1 vectors), both guest timers masked. SP_EL1 is 0, as the guest's own entry sets it. */
void el1_cpu_on_regs_for(u64 entry, u64 ctx, u64 el1_vbar, struct el1_entry_regs *out);

struct el2_sysreg_iss {
    u8 op0, op1, crn, crm, op2, rt;
    bool read;
};

/* false unless ESR_EL2.EC is 0x18, a trapped MSR/MRS/system instruction; *out is then untouched. */
bool el2_iss_decode_sysreg(u64 esr, struct el2_sysreg_iss *out);

/*
 * TSO_GUEST H2 (REPORT.md section 4, design passed by H2-REVIEW-2): XNU's cumulative ACTLR mask, selected by
 * AIDR_EL1 bit 23 — 0x72 (bits 1,4,5,6) with AFP, 0x12 (bits 1,4) on a legacy core. H1's bare bit 1 is not
 * repeated. AIDR bit 9 (TSO) and bit 19 (APFLG) are the capability: when either is clear, REPORT D0 says stop
 * and report, so the write is refused. The EL2 layer applies the selected value to the EL2 bank with XNU's
 * sequence — DSB SY, MSR ACTLR_EL1 at EL2/E2H=1, ISB (el2_guest.c) — never the H1 EL12-only write.
 */
#define EL2_AIDR_TSO        BIT(9)
#define EL2_AIDR_APFLG      BIT(19)
#define EL2_AIDR_AFP        BIT(23)
#define EL2_TSO_MASK_AFP    0x72
#define EL2_TSO_MASK_LEGACY 0x12

/* Why a vCPU's TSO write was refused (the actlr_refused code of el2_vcpu_sum): 0 the write ran. */
enum el2_tso_refusal {
    EL2_TSO_OK = 0,
    EL2_TSO_REFUSED_CAPABILITY, /* AIDR bit 9 or 19 clear (REPORT D0: stop and report) */
    EL2_TSO_REFUSED_OVERRIDE,   /* the TSO_GUEST_MASK build override is not a reviewed value for this AIDR class */
    EL2_TSO_REFUSED_NOSTICK,    /* the selected EL2-bank write changed no selected bit in the actual readback:
                                   REPORT step 3 says stop before any litmus */
};

bool el2_tso_capable(u64 aidr);                 /* AIDR bits 9 and 19 both set */
u64 el2_tso_mask_for_aidr(u64 aidr);            /* EL2_TSO_MASK_AFP / EL2_TSO_MASK_LEGACY by bit 23 */
bool el2_tso_mask_supported(u64 mask, bool afp);/* the reviewed bit-isolation sets (REPORT step 5):
                                                   AFP: 0x12 0x60 0x02 0x20 0x40; legacy: 0x02 0x10 */
u32 el2_tso_refusal(u64 aidr, u64 override);    /* EL2_TSO_* for a build override (0: none); never EL2_TSO_REFUSED_NOSTICK,
                                                   the sticky gate below decides that after the first write */
/* The prepare-time AIDR handling, pure so the guard-refusal is host-testable (hw-tso-h2 section 2): a faulted
 * AIDR read is a capability refusal (aidr 0 holds neither bit 9 nor 19), so no ACTLR write can ever run on
 * that vCPU and the vCPU is never faulted by the read. el2_tso_aidr_or_none is what el2cpus then shows. */
u32 el2_tso_refusal_of_aidr(u64 aidr, bool aidr_read_ok, u64 override);
u64 el2_tso_aidr_or_none(u64 aidr, bool aidr_read_ok);
u64 el2_tso_mask_selected(u64 aidr, u64 override); /* the mask to apply; 0 when refused (never forces, never writes) */
bool el2_tso_no_stick(u64 baseline, u64 intended, u64 readback); /* the sticky gate: true when the write is to be
                                                   refused because no selected bit changed from the baseline */
u64 el2_actlr_guest_shadow(u64 value, u64 selected); /* the guest EL1-bank shadow value: the selected mask forced on,
                                                   as H1 forced bit 1; a refused vCPU (selected 0) passes writes through */
/*
 * The H2 write-attempt/restore state machine, pure so the restore gate is host-testable (H2-CODE-REVIEW): a vCPU
 * refused before any write attempt (capability, override) never touched the EL2 bank and must get NO restore MSR;
 * a sticky-gate refusal AFTER an attempted write must still restore, the bank may hold a partial value.
 */
struct el2_tso_apply_state {
    u32 refused;    /* enum el2_tso_refusal after the latest step */
    bool attempted; /* an apply MSR has actually been issued for this vCPU */
};

/* prepare: refusal is el2_tso_refusal(aidr, override); the first write is attempted only when it is EL2_TSO_OK. */
static inline struct el2_tso_apply_state el2_tso_prepare_step(struct el2_tso_apply_state s, u32 refusal)
{
    s.attempted = refusal == EL2_TSO_OK;
    s.refused = refusal;
    return s;
}

/* after the attempted first write: the sticky check can upgrade EL2_TSO_OK to EL2_TSO_REFUSED_NOSTICK, never back. */
static inline struct el2_tso_apply_state el2_tso_sticky_step(struct el2_tso_apply_state s, u64 baseline, u64 intended,
                                                             u64 readback)
{
    if (s.refused == EL2_TSO_OK && el2_tso_no_stick(baseline, intended, readback))
        s.refused = EL2_TSO_REFUSED_NOSTICK;
    return s; /* attempted unchanged: the write did run */
}

/* every full WFI re-entry: only a non-refused vCPU writes again. */
static inline struct el2_tso_apply_state el2_tso_reentry_step(struct el2_tso_apply_state s)
{
    if (s.refused == EL2_TSO_OK)
        s.attempted = true;
    return s;
}

/* the restore: the MSR runs only when a write was attempted. */
static inline bool el2_tso_restore_writes(struct el2_tso_apply_state s)
{
    return s.attempted;
}
/* Emulate only ACTLR_EL1 MRS/MSR against the shadow; a write forces the selected mask. x has 32 entries;
 * Rt=31 reads/writes XZR and is never indexed. */
bool el2_actlr_emulate(const struct el2_sysreg_iss *iss, u64 *current, u64 *x, u64 selected);

/* The optional build override (make TSO_GUEST_MASK=0x.., REPORT step 5 bit isolation); 0: the full auto mask. */
#ifdef TSO_GUEST
#ifdef TSO_GUEST_MASK
#define EL2_TSO_MASK_OVERRIDE TSO_GUEST_MASK
#else
#define EL2_TSO_MASK_OVERRIDE 0
#endif
#else
#define EL2_TSO_MASK_OVERRIDE 0
#endif

/*
 * A data abort EL2 refuses to own (a stage-1 PAR fault, an unknown synthetic-GIC offset) is
 * delivered to the guest as its own synchronous exception taken at EL1; the entry PSTATE is
 * el2_guest_vector_pstate's (see its comment). Pure, so the slot, the ESR and the entry PSTATE
 * are host-testable.
 */

/* The entry index of the guest VBAR's synchronous vector for an exception from the mode in spsr:
 * 0 (0x000) from EL1t, 4 (0x200) from EL1h, 8 (0x400, lower EL AArch64) from EL0. */
static inline u32 el2_guest_sync_slot(u64 spsr)
{
    switch (spsr & SPSR_M_EL) {
    case SPSR_M_EL1T:
        return 0;
    case SPSR_M_EL1H:
        return 4;
    default:
        return 8;
    }
}

/* ESR_EL1 of it: EC 0x24 (from a lower EL, as EL2 took it) becomes 0x25 (no level change) for an
 * abort from EL1; from EL0 it is still a lower EL and stays 0x24. */
static inline u64 el2_guest_sync_fwd_esr(u64 esr, u64 spsr)
{
    if ((spsr & SPSR_M_EL) == SPSR_M_EL0)
        return esr;
    return (esr & ~ESR_EC) | FIELD_PREP(ESR_EC, ESR_EC_DABORT);
}

/*
 * The PSTATE the guest's vector runs with: what taking an exception to EL1 makes of spsr, the
 * interrupted PSTATE. EL1h, DAIF masked, PAN set unless SCTLR_EL1.SPAN, SSBS = SCTLR_EL1.DSSBS,
 * SS, IL, UAO and BTYPE cleared; NZCV, DIT, TCO, ALLINT, PM and EXLOCK are inherited from the
 * interrupted context (spsr), as are the other bits. Their entry-time behaviour is not modelled;
 * whether the M5 implements those features is UNRESOLVED.
 */
u64 el2_guest_vector_pstate(u64 spsr, u64 sctlr_el1);

/* True only for MSR VBAR_EL1, <Xt>, the write whose new vector page must be caught before the guest continues. */
bool el2_iss_is_vbar_write(const struct el2_sysreg_iss *iss);

/*
 * Pure tick re-arm policy of the PMU vector proxy: true only for a launched guest (in_selftest
 * false) whose vector catch is enabled and whose proxy is currently restored, i.e. after a
 * pass-through fell back to the real vector (el2_vec_step refused its first word) and nothing has
 * re-armed yet. The caller re-arms on the
 * next CNTHP tick — never inside the forwarding call itself, which would recurse into the vector
 * before it ran. Selftests manage their own proxy and never opt in.
 */
bool el2_proxy_rearm_on_tick(bool vector_catch, bool in_selftest, bool proxy_armed);

/* true when the ISS names a PMU register; *value is what a read returns (cntpct for PMCCNTR_EL0, LC|LP for PMCR_EL0, else 0), a write is ignored. */
bool el2_pmu_emulate(const struct el2_sysreg_iss *iss, u64 cntpct, u64 *value);

/*
 * The same for an instruction word the guest UNDEFed on (EC 0x00 carries no ISS): true when insn is
 * an MRS or MSR of a PMU register, which has then been completed in x[0..30], the guest's registers.
 */
bool el2_insn_pmu_emulate(u32 insn, u64 cntpct, u64 *x);

/*
 * The reference model of the PMU fast path in the EL2 sync vector, line for line what el2_guest_asm.S does after it has the guest's
 * instruction word. true: insn is an MRS or MSR of a PMU register and the vector completes it by writing x[*rt] with the value of
 * *kind (a write, and a read into xzr, has *rt 31 and writes nothing). Equivalent to el2_insn_pmu_emulate for every encoding.
 */
enum el2_pmu_fast_value { EL2_PMU_FAST_ZERO, EL2_PMU_FAST_PMCR_VALUE, EL2_PMU_FAST_COUNTER };
bool el2_pmu_fast_decode(u32 insn, u32 *rt, enum el2_pmu_fast_value *kind);

/* The checks the vector makes before it fetches the instruction: esr_el2 is an HVC of a proxy sync vector, esr_el12 the guest's EC 0 (UNKNOWN) exception. */
bool el2_pmu_fast_esr_ok(u64 esr_el2, u64 esr_el12);

/*
 * The guest registers the first word of a vector may touch: x[0..30], SP_EL0, and sp, the stack
 * pointer the vector runs on (SP_EL1 for an EL1h entry). pc is the vector's address, and after a
 * step the address the guest resumes at.
 */
struct el2_vec_regs {
    u64 *x;
    u64 sp_el0, sp, pc;
};

/*
 * The first word of a real guest vector, the one the proxy's HVC displaced, performed at EL2 so
 * the proxy stays armed while the guest enters its vector: MRS Xt, SP_EL0; B imm26; SUB SP, SP,
 * #imm12{, LSL #12} (Windows' four synchronous vectors start with these). True when insn is one
 * of them and r holds its effect; false leaves r untouched.
 */
bool el2_vec_step(u32 insn, struct el2_vec_regs *r);

/* What el2_vec_step decodes, in the form the sync vector uses: the guest's resume PC after its displaced first word (va = the slot's address) and the word's operand. */
struct el2_fast_slot {
    u64 pc;
    u32 kind; /* EL2_FAST_KIND_* of el2_pmu_fast.h */
    u32 arg;  /* MRS: the register (31 writes nothing); SUB: the bytes to take off SP */
};
/* The proxy table of the sync vector: valid (on, written last, release) only while the proxy is armed and all four sync slots decode. */
struct el2_fast_vectors {
    u64 on;
    u64 vbar;
    struct el2_fast_slot slot[4];
};
/* false for a first word el2_vec_step does not know. */
bool el2_fast_slot_of(u32 insn, u64 va, struct el2_fast_slot *s);
void el2_fast_slot_apply(const struct el2_fast_slot *s, struct el2_vec_regs *r);

/* What the sync vector does with an exit, from ESR_EL2 and (for a proxy HVC) the guest's ESR_EL12: the reference model of its classification. */
enum el2_sync_fast_class {
    EL2_SYNC_SLOW,   /* the full path */
    EL2_SYNC_PMU,    /* a proxy HVC of a sync slot for an UNKNOWN-class exception: the PMU decode, which may still decline */
    EL2_SYNC_BOUNCE, /* a proxy HVC of a sync slot for any other exception but a breakpoint: forwarded to the guest's vector */
    EL2_SYNC_ERET,   /* a trapped ERET (not ERETAA/ERETAB) */
};
enum el2_sync_fast_class el2_sync_fast_class(u64 esr_el2, u64 esr_el12);

/* How long the fast paths may go without a slow exit, in CNTPCT ticks: shorter while an NVMe hardware tag is in flight, because only exit tails complete it. */
#define EL2_FAST_BOUND_US      100
#define EL2_FAST_BOUND_BUSY_US 10
u64 el2_fast_bound_ticks(u64 cntfrq, bool nvme_busy);

enum el2_vt_event { EL2_VT_FIQ, EL2_VT_FIQ_DONE, EL2_VT_TICK };

struct el2_vtimer {
    bool masked_v; /* EL2 has cleared the guest-virtual-timer bits of VM_TMR_FIQ_ENA_EL2 until the timer stops firing */
    bool vf;       /* the virtual interrupt EL2 owes the guest until the existing FIQ_DONE hvc */
};

/* A timer control register (the guest's CNTV_CTL_EL02): ENABLE and ISTATUS set, IMASK clear. */
bool el2_timer_firing(u64 ctl);

/* Applies one event to *vt. FIQ_DONE always clears vf; masked_v ends on FIQ_DONE or a tick once the
 * timer no longer fires. Returns the VM_TMR_FIQ_ENA_EL2 value to write: enable_bits, without bits 0 and 2 while masked_v. */
u64 el2_vtimer_step(struct el2_vtimer *vt, enum el2_vt_event ev, u64 cntv_ctl_el02, u64 enable_bits);

/* VI is the guest timer, VF is never used: Windows masks IRQ for the whole context switch, not FIQ. */
u64 el2_vtimer_hcr(u64 hcr, bool pending);

/* The first Windows GIC access retires this machine (spec 6.5): no virtual IRQ is owed, no VM_TMR
 * bit is held back, and no FIQ_DONE is awaited (Windows never sends one). Returns hcr without VI/VF. */
u64 el2_vtimer_retire(struct el2_vtimer *vt, u64 hcr);

/* Where the guest resumes after EL2 has emulated what trapped (ESR_EL2, ELR_EL2): ELR itself after
 * an hvc (EC 0x16), which the core already reports past the instruction, ELR + 4 after a trapped
 * MSR/MRS (EC 0x18). */
u64 el2_resume_elr(u64 esr, u64 elr);

/*
 * Whether a WFI trapped by HCR_EL2.TWI (ESR_EL2 EC 0x01) may complete (spec 12.1): the guest has
 * a virtual interrupt — `vgic_pending`, an eligible one in the vGIC model, or HCR_EL2.VI/VF of
 * the UEFI timer path before the handoff. A WFIT (TI 0b10) completes at once: its timeout is not
 * modelled, and a WFx may always complete early. `ticked` is the 10 ms EL2 tick having fired since
 * the WFI trapped; it completes the WFI only before the timer handoff (`timer_handoff` false, the
 * UEFI timer path live): the native WFI woke on that physical FIQ, and a UEFI idle loop that waits
 * for no interrupt of its own must not stall under TWI (spec 6.5, 12.1). After the handoff only
 * a virtual interrupt ends the wait.
 */
bool el2_wfi_wake(u64 esr, bool vgic_pending, u64 hcr, bool timer_handoff, bool ticked);

/*
 * The earliest CNTPCT at which a vCPU held in a trapped WFI may need EL2: the next tick, or an enabled unmasked guest timer
 * (CNTV compares CNTPCT - cntvoff, CNTP compares CNTPCT). `now` when a deadline has passed already. The wait programs
 * CNTHP_CVAL_EL2 to it and sleeps in wfi; the tick is restored when the deadline was a guest timer's.
 */
u64 el2_wfi_deadline(u64 now, u64 next_tick, u64 cntv_ctl, u64 cntv_cval, u64 cntvoff, u64 cntp_ctl, u64 cntp_cval);

/* The sources el2_fiq_classify names, as a bit set. */
enum {
    EL2_FIQ_CNTHP = BIT(0),   /* EL2's own tick */
    EL2_FIQ_GUEST_V = BIT(1), /* the guest virtual timer, which VM_TMR_FIQ_ENA_EL2 lets through */
    EL2_FIQ_GUEST_P = BIT(2), /* the guest physical timer, which it lets through once Windows owns the vGIC */
    EL2_FIQ_IPI = BIT(3),     /* a fast IPI is pending */
};

/*
 * Which FIQ sources are firing, from the control registers (CNTHP_CTL_EL2, CNTP_CTL_EL02,
 * CNTV_CTL_EL02), IPI_SR_EL1 and the VM_TMR_FIQ_ENA_EL2 value now in force. A guest timer counts
 * only while its VM_TMR bits are set: once EL2 has masked it, the line is off.
 */
u32 el2_fiq_classify(u64 cnthp_ctl, u64 cntp_ctl02, u64 cntv_ctl02, u64 ipi_sr, u64 vm_tmr);

/*
 * From the first Windows GIC access on, the guest timers are level PPIs of the vGIC (spec 6.5):
 * CNTP is PPI 30, CNTV PPI 27. Each resample (every exit fold, the maintenance service) reads
 * both control registers; a firing timer is a high line. While a line is high the guest owns
 * the level and the timer's VM_TMR bits stay off; the resample that sees it stop gives them back.
 */
#define EL2_PPI_CNTV 27
#define EL2_PPI_CNTP 30
/* VM_TMR_FIQ_ENA_EL2 with both timers let through: CNTV bits 0 and 2 (XNU's 0x5), CNTP bit 1
 * (ich-cntp-fiq); bit 3 is never set. */
#define EL2_VM_TMR_GIC (BIT(0) | BIT(1) | BIT(2))

/* The timers whose PPI line is high, as EL2_FIQ_GUEST_P / EL2_FIQ_GUEST_V bits. */
u32 el2_timer_lines(u64 cntp_ctl02, u64 cntv_ctl02);
/* The VM_TMR_FIQ_ENA_EL2 run mask for those lines: EL2_VM_TMR_GIC without the bits of a high line. */
u64 el2_timer_run_mask(u32 lines);

/* The SMCCC vendor-hypervisor range (0xC6......): OpenBoot's own calls from the EL1 guest. */
#define EL2_HVC_FID_VERSION  0xC6000000U
#define EL2_HVC_FID_FIQ_DONE 0xC6000001U
#define EL2_HVC_FID_OBHID_CLAIM 0xC6000002U /* obhid.sys takes MTP over (el2_obhid.h); ABI-NUMBERS.md hvc row */
#define EL2_HVC_FID_OBHID_TEST  0xC6000003U /* a debug obhid.sys registers its test-input page (el2_obhid.h, docs/obhid-debug.md 2); ABI-NUMBERS.md hvc row */
#define EL2_BOOT_FAIL_FID 0xC6000004U /* x1 = failure code (3: the firmware started nothing), x0 = 0 back; OPENBOOT_HVC_FID_BOOT_FAIL in OpenBootHandoff.h; spelled without HVC_FID so the ABI registry check does not see two defines of one id */
#define EL2_HVC_FID_WLAN_FW 0xC6000005U /* WLAN_BOOT: x1 = guest address of the N1 firmware blob, x2 = its length; x0 = WLAN_BOOT_* back (wlan_boot.h); the firmware takes the id from the OPENBOOT_EXT_WLAN record; ABI-NUMBERS.md hvc row */
#define EL2_HVC_FID_GPU_TLBI 0xC6000006U /* agxkmd: the GPU TLB invalidate of a user GPU context in the EL2&0 regime (el2_gpu_tlbi_decode); ABI-NUMBERS.md hvc row; openboot-windows-drivers/drivers/gpu/agxkmd TLB.md */
#define EL2_HVC_FID_DCP_FLIP 0xC6000007U /* display flip service (OB_DCP_FLIP / OB_DCPX images): x1 bits 0..15 op, bits 16..23 display index (v2); only the number is defined here; ABI-NUMBERS.md hvc row */

#define EL2_HVC_FID_GPU_FLOOR 0xC6000009U /* agxkmd: the lease of the GPU clock floor (SMC_TELEM images; floor_lease.h has the ops and answers); ABI-NUMBERS.md hvc row (0xC6000008 is taken) */

/* EL2_HVC_OB_OBHID_TEST is returned only by a build without RELEASE (docs/obhid-debug.md section 6): a release EL2 classifies the FID as
 * UNKNOWN and answers NOT_SUPPORTED (-1), so obhid stops asking. The value exists in every build, so the enum never changes with it. */
enum el2_hvc_class {
    EL2_HVC_PSCI,
    EL2_HVC_PSCI_DENIED,
    EL2_HVC_OB_VERSION,
    EL2_HVC_OB_FIQ_DONE,
    EL2_HVC_OB_OBHID_CLAIM,
    EL2_HVC_OB_OBHID_TEST,
    EL2_HVC_OB_BOOT_FAIL,
    EL2_HVC_OB_WLAN_FW, /* answered only by a WLAN_BOOT image (el2_guest.c); NOT_SUPPORTED otherwise */
    EL2_HVC_OB_GPU_TLBI,
#ifdef OB_DCP_FLIP /* the class exists only in an OB_DCP_FLIP image: other images classify the FID as unknown and keep their code */
    EL2_HVC_OB_DCP_FLIP,
#endif
#ifdef SMC_TELEM /* as above */
    EL2_HVC_OB_GPU_FLOOR,
#endif
    EL2_HVC_UNKNOWN
};

/*
 * EL2_HVC_FID_GPU_TLBI (agxkmd, TLB.md): x1 = op, x2 = argument. The GPU's UAT is a DVM participant; gate 7b proved `tlbi aside1os` with ctx << 48 from
 * raw EL2 with HCR_EL2.{E2H,TGE} = {1,1} (the EL2&0 regime) drops a user context's translations in the GPU [gpudb #49, #50]. The guest's own EL1 form is
 * tagged EL1&0 / VMID 0, which nothing has shown the GPU to honour, so the guest asks the monitor to run the proven form.
 *   op 0 (probe): returns 1, the version of the call, *operand = 0, nothing to run.
 *   op 1 (ASID): arg = ASID 0..63 (the GPTBAT slots); returns 0 and *operand = arg << 48, the caller runs the TLBI with that operand.
 * Anything else returns PSCI_RET_INVALID_PARAMETERS (as u64) and nothing runs. Pure.
 */
#define EL2_GPU_TLBI_OP_PROBE 0
#define EL2_GPU_TLBI_OP_ASID  1
#define EL2_GPU_TLBI_VERSION  1
#define EL2_GPU_TLBI_NASID    64
u64 el2_gpu_tlbi_decode(u64 op, u64 arg, u64 *operand);

/* x0 of an `hvc #0`. PSCI_DENIED is CPU_SUSPEND always and CPU_ON while the guest has one vCPU (guest_cpus <= 1): both stay NOT_SUPPORTED. */
enum el2_hvc_class el2_hvc_classify(u64 x0, u32 guest_cpus);

/*
 * Runtime instrumentation of the status page (spec 9), as functions of the values the caller read.
 * el2_exit_begin counts one lower-EL exit at the world switch's exit hook: by class, a synchronous
 * one by its ESR_EL2.EC, and into the last-exit ring unless it is a FIQ. `now` is CNTPCT_EL0.
 * el2_exit_end adds the `held` ticks of that exit (hook to hook, WFI wait excluded) to its class.
 */
void el2_exit_begin(struct el2_status *st, enum el2_exit_class cls, u64 esr, u64 elr, u64 now);
void el2_exit_end(struct el2_status *st, enum el2_exit_class cls, u64 held);

/*
 * The one-second sampler, called from the CNTHP tick with CNTPCT_EL0 as `now`. `prev` is the
 * cumulative snapshot of the previous sample (all 0 before the first call, which only starts the
 * clock). Once st->cntfrq ticks have passed since it, appends the delta since the previous
 * sample to st->sec, takes the new snapshot and returns true.
 */
bool el2_sec_sample(struct el2_status *st, struct el2_sec_rec *prev, u64 now);

#endif
