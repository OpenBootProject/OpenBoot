/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "release_gate.h" /* `#ifndef RELEASE` below */
#include "el2_guest_cfg.h"
#include "arm_cpu_regs.h"
#include "cpu_regs.h"
#include "psci.h"
#include "el2_pmu_fast.h"
#define OPENBOOT_PMU_EMU_STANDALONE
#include "../../uefi/OpenBootPkg/Include/OpenBootPmuEmu.h"

#define EC_HVC64  0x16
#define EC_ERET   0x1a
#define EC_SYSREG 0x18

/* MRS or MSR (register): 1101 0101 00 L 1 o0 op1 CRn CRm op2 Rt, L = bit 21, o0 = bit 19 (op0 is 2 + o0) */
#define SYSREG_MOVE_MASK 0xFFD00000U
#define SYSREG_MOVE      0xD5100000U

#define HACR_PMU_TRAP BIT(56)
#define FPEN          GENMASK(21, 20) /* CPACR_EL1 and, with E2H=1, CPTR_EL2: 0b11 does not trap FP/SIMD */

/* EL0 and EL1 read the counters and program both timers, nothing traps (design-s10 Q1) */
#define CNTHCTL_GUEST                                                                              \
    (CNTHCTL_EL0PCTEN | CNTHCTL_EL0VCTEN | CNTHCTL_EL0VTEN | CNTHCTL_EL0PTEN | CNTHCTL_EL1PCTEN | \
     CNTHCTL_EL1PTEN)

/* The guest virtual timer: XNU writes 0x5 on entry and 0 on exit, bits 1 and 3 are never set (design-s10 Q5). */
#define VM_TMR_GUEST_V (VM_TMR_FIQ_ENA_ENA_V | BIT(2))

/* psci_is_function_id() of psci.c, which this file does not link, narrowed to the PSCI numbers 0..0x1F */
#define PSCI_FID_NUMBER GENMASK(4, 0)
#define PSCI_FID_SMC64  BIT(30)

/* RES1 bits only: MMU, caches, alignment checks and the EnIx/EnDx bits are off (the SEC contract) */
#define SCTLR_EL1_MMU_OFF 0x30D00800ULL

void el2_guest_regs_for(const struct el2_guest_policy *p, struct el2_guest_regs *out)
{
    *out = (struct el2_guest_regs){
        .hcr = EL2_GUEST_HCR,
        .cnthctl = CNTHCTL_GUEST,
        .vm_tmr_fiq_ena = VM_TMR_GUEST_V,
        .hacr = p->pmu_trap ? HACR_PMU_TRAP : 0,
        .cptr = p->cptr_now | FPEN,
        .vtcr = EL2_GUEST_VTCR,
        .vpidr = p->midr,
        .vmpidr = p->mpidr,
    };
}

void el1_entry_regs_for(u64 entry, u64 handoff, u64 stack_top, u64 el1_vbar, struct el1_entry_regs *out)
{
    *out = (struct el1_entry_regs){
        .sctlr = SCTLR_EL1_MMU_OFF,
        .cpacr = FPEN,
        .vbar = el1_vbar,
        .cntp_ctl = CNTx_CTL_IMASK,
        .cntv_ctl = CNTx_CTL_IMASK,
        .sp_el1 = stack_top,
        .spsr_el2 = SPSR_D | SPSR_A | SPSR_I | SPSR_F | SPSR_M_EL1H,
        .elr_el2 = entry,
        .x0 = handoff,
    };
}

void el2_vcpu_regs_for(const struct el2_guest_regs *vm, u64 midr, u64 mpidr, struct el2_guest_regs *out)
{
    *out = *vm;
    out->vpidr = midr;
    out->vmpidr = mpidr;
}

u64 el2_vcpu_mpidr(u64 vm_vmpidr, u64 hw_mpidr)
{
    return (vm_vmpidr & ~0xFFFFFFULL) | (hw_mpidr & 0xFFFFFFULL);
}

void el1_cpu_on_regs_for(u64 entry, u64 ctx, u64 el1_vbar, struct el1_entry_regs *out)
{
    el1_entry_regs_for(entry, ctx, 0, el1_vbar, out);
}

bool el2_iss_decode_sysreg(u64 esr, struct el2_sysreg_iss *out)
{
    if (((esr >> 26) & 0x3f) != EC_SYSREG)
        return false;

    out->op0 = (esr >> 20) & 3;
    out->op2 = (esr >> 17) & 7;
    out->op1 = (esr >> 14) & 7;
    out->crn = (esr >> 10) & 15;
    out->rt = (esr >> 5) & 31;
    out->crm = (esr >> 1) & 15;
    out->read = esr & 1;
    return true;
}

bool el2_iss_is_vbar_write(const struct el2_sysreg_iss *iss)
{
    return !iss->read && iss->op0 == 3 && iss->op1 == 0 && iss->crn == 12 && iss->crm == 0 && iss->op2 == 0;
}

bool el2_tso_capable(u64 aidr)
{
    return (aidr & (EL2_AIDR_TSO | EL2_AIDR_APFLG)) == (EL2_AIDR_TSO | EL2_AIDR_APFLG);
}

u64 el2_tso_mask_for_aidr(u64 aidr)
{
    return aidr & EL2_AIDR_AFP ? EL2_TSO_MASK_AFP : EL2_TSO_MASK_LEGACY;
}

bool el2_tso_mask_supported(u64 mask, bool afp)
{
    if (afp)
        return mask == 0x12 || mask == 0x60 || mask == 0x02 || mask == 0x20 || mask == 0x40;
    return mask == 0x02 || mask == 0x10;
}

u32 el2_tso_refusal(u64 aidr, u64 override)
{
    if (!el2_tso_capable(aidr))
        return EL2_TSO_REFUSED_CAPABILITY;
    if (override && !el2_tso_mask_supported(override, aidr & EL2_AIDR_AFP))
        return EL2_TSO_REFUSED_OVERRIDE;
    return EL2_TSO_OK;
}

u32 el2_tso_refusal_of_aidr(u64 aidr, bool aidr_read_ok, u64 override)
{
    if (!aidr_read_ok)
        return EL2_TSO_REFUSED_CAPABILITY;
    return el2_tso_refusal(aidr, override);
}

u64 el2_tso_aidr_or_none(u64 aidr, bool aidr_read_ok)
{
    return aidr_read_ok ? aidr : 0;
}

u64 el2_tso_mask_selected(u64 aidr, u64 override)
{
    if (el2_tso_refusal(aidr, override))
        return 0;
    return override ? override : el2_tso_mask_for_aidr(aidr);
}

bool el2_tso_no_stick(u64 baseline, u64 intended, u64 readback)
{
    u64 newly = intended & ~baseline;

    if (!newly) /* the baseline already holds every selected bit: stickiness cannot be judged by change */
        return false;
    return (readback & newly) == 0;
}

u64 el2_actlr_guest_shadow(u64 value, u64 selected)
{
    return value | selected;
}

bool el2_actlr_emulate(const struct el2_sysreg_iss *iss, u64 *current, u64 *x, u64 selected)
{
    u64 value;

    if (iss->op0 != 3 || iss->op1 != 0 || iss->crn != 1 || iss->crm != 0 || iss->op2 != 1 || iss->rt >= 32)
        return false;
    if (iss->read) {
        if (iss->rt != 31)
            x[iss->rt] = *current;
        return true;
    }
    value = iss->rt == 31 ? 0 : x[iss->rt];
    *current = el2_actlr_guest_shadow(value, selected);
    return true;
}

bool el2_proxy_rearm_on_tick(bool vector_catch, bool in_selftest, bool proxy_armed)
{
    return vector_catch && !in_selftest && !proxy_armed;
}

bool el2_pmu_emulate(const struct el2_sysreg_iss *iss, u64 cntpct, u64 *value)
{
    if (!OpenBootPmuIsPmuRegister(iss->op0, iss->op1, iss->crn, iss->crm, iss->op2))
        return false;

    if (iss->read)
        *value = OpenBootPmuReadValue(iss->op1, iss->crn, iss->crm, iss->op2, cntpct);
    return true;
}

bool el2_insn_pmu_emulate(u32 insn, u64 cntpct, u64 *x)
{
    struct el2_sysreg_iss iss = {
        .op0 = (insn & BIT(19)) ? 3 : 2,
        .op1 = (insn >> 16) & 7,
        .crn = (insn >> 12) & 15,
        .crm = (insn >> 8) & 15,
        .op2 = (insn >> 5) & 7,
        .rt = insn & 31,
        .read = insn & BIT(21),
    };
    u64 value = 0;

    if ((insn & SYSREG_MOVE_MASK) != SYSREG_MOVE || !el2_pmu_emulate(&iss, cntpct, &value))
        return false;
    if (iss.read && iss.rt != 31)
        x[iss.rt] = value;
    return true;
}

_Static_assert(EL2_PMU_FAST_ESR_HVC_HI == (EC_HVC64 << 10 | BIT(9)), "ESR_EL2 >> 16 of an HVC");
_Static_assert(EL2_PMU_FAST_MOVE_HI12 == ((SYSREG_MOVE >> 20) | 2), "MRS/MSR (register) with L set");
_Static_assert(SYSREG_MOVE_MASK == 0xFFD00000U && SYSREG_MOVE == 0xD5100000U, "the fast path tests bits 31:20 minus L and bit 19 separately");

bool el2_pmu_fast_esr_ok(u64 esr_el2, u64 esr_el12)
{
    u64 vec = (esr_el2 & 0xffff) - EL2_PMU_FAST_HVC_BASE;

    return (esr_el2 >> 16) == EL2_PMU_FAST_ESR_HVC_HI && vec <= 12 && !(vec & 3) && ((esr_el12 >> 26) & 0x3f) == 0;
}

bool el2_pmu_fast_decode(u32 insn, u32 *rt, enum el2_pmu_fast_value *kind)
{
    u32 key, crm, op2;

    *rt = insn & 31;
    if (!(insn & BIT(21)))
        *rt = 31;
    if (((insn >> 20) | 2) != EL2_PMU_FAST_MOVE_HI12 || !(insn & BIT(19)))
        return false;
    key = (insn >> 12) & 0xff;
    crm = (insn >> 8) & 15;
    op2 = (insn >> 5) & 7;
    *kind = EL2_PMU_FAST_ZERO;
    if (key == EL2_PMU_FAST_KEY_PMU_EL0) {
        if (crm - 12 > 2)
            return false;
        if (op2 == 0 && crm == 13)
            *kind = EL2_PMU_FAST_COUNTER;
        else if (op2 == 0 && crm == 12)
            *kind = EL2_PMU_FAST_PMCR_VALUE;
        return true;
    }
    if (key == EL2_PMU_FAST_KEY_PMU_EL1)
        return crm == 14 && (op2 == 1 || op2 == 2 || op2 == 6);
    return key == EL2_PMU_FAST_KEY_PMEV && crm >= 8;
}

bool el2_fast_slot_of(u32 insn, u64 va, struct el2_fast_slot *s)
{
    if ((insn & ~0x1fu) == 0xd5384100u) { /* MRS Xt, SP_EL0 */
        *s = (struct el2_fast_slot){va + 4, EL2_FAST_KIND_MRS, insn & 0x1f};
        return true;
    }
    if ((insn & 0xfc000000u) == 0x14000000u) { /* B imm26: a signed word offset */
        *s = (struct el2_fast_slot){va + (u64)((s64)((u64)insn << 38) >> 36), EL2_FAST_KIND_B, 0};
        return true;
    }
    if ((insn & 0xff8003ffu) == 0xd10003ffu) { /* SUB SP, SP, #imm12{, LSL #12} */
        u32 imm = (insn >> 10) & 0xfff;

        *s = (struct el2_fast_slot){va + 4, EL2_FAST_KIND_SUB, insn & BIT(22) ? imm << 12 : imm};
        return true;
    }
    return false;
}

void el2_fast_slot_apply(const struct el2_fast_slot *s, struct el2_vec_regs *r)
{
    if (s->kind == EL2_FAST_KIND_MRS && s->arg != 31)
        r->x[s->arg] = r->sp_el0;
    else if (s->kind == EL2_FAST_KIND_SUB)
        r->sp -= s->arg;
    r->pc = s->pc;
}

bool el2_vec_step(u32 insn, struct el2_vec_regs *r)
{
    struct el2_fast_slot s;

    if (!el2_fast_slot_of(insn, r->pc, &s))
        return false;
    el2_fast_slot_apply(&s, r);
    return true;
}

_Static_assert(EL2_FAST_BOUND_BUSY_US < EL2_FAST_BOUND_US, "a hardware tag in flight shortens the bound");

u64 el2_fast_bound_ticks(u64 cntfrq, bool nvme_busy)
{
    return cntfrq * (nvme_busy ? EL2_FAST_BOUND_BUSY_US : EL2_FAST_BOUND_US) / 1000000;
}

enum el2_sync_fast_class el2_sync_fast_class(u64 esr_el2, u64 esr_el12)
{
    u32 ec12 = (esr_el12 >> 26) & 0x3f;

    if (((esr_el2 >> 26) & 0x3f) == EC_ERET)
        return (esr_el2 & 2) ? EL2_SYNC_SLOW : EL2_SYNC_ERET;
    if (!el2_pmu_fast_esr_ok(esr_el2, 0)) /* the HVC gate and the slot, whatever the guest's class is */
        return EL2_SYNC_SLOW;
    if (ec12 == 0)
        return EL2_SYNC_PMU;
    return ec12 == EL2_FAST_EC_BRK ? EL2_SYNC_SLOW : EL2_SYNC_BOUNCE;
}

u64 el2_guest_vector_pstate(u64 spsr, u64 sctlr_el1)
{
    u64 p = spsr & ~(SPSR_M | SPSR_SS | SPSR_IL | SPSR_UAO | SPSR_BTYPE | SPSR_SSBS);

    p |= SPSR_D | SPSR_A | SPSR_I | SPSR_F | SPSR_M_EL1H;
    if (!(sctlr_el1 & SCTLR_SPAN))
        p |= SPSR_PAN;
    if (sctlr_el1 & SCTLR_DSSBS)
        p |= SPSR_SSBS;
    return p;
}

bool el2_timer_firing(u64 ctl)
{
    return (ctl & (CNTx_CTL_ENABLE | CNTx_CTL_IMASK | CNTx_CTL_ISTATUS)) == (CNTx_CTL_ENABLE | CNTx_CTL_ISTATUS);
}

u64 el2_vtimer_step(struct el2_vtimer *vt, enum el2_vt_event ev, u64 cntv_ctl_el02, u64 enable_bits)
{
    bool firing = el2_timer_firing(cntv_ctl_el02);

    /* FIQ_DONE retires the virtual IRQ even while the timer still fires: TimerDxe ends the
     * interrupt before it moves CVAL, and a VI still set when DxeCore unmasks I inside the handler
     * is taken again at once (G2). The VM_TMR bits stay off until the line drops. */
    if (ev == EL2_VT_FIQ) {
        if (firing && !vt->masked_v) {
            vt->masked_v = true;
            vt->vf = true;
        }
    } else if (ev == EL2_VT_FIQ_DONE && firing) {
        vt->vf = false;
    } else if (vt->masked_v && !firing) {
        vt->masked_v = false;
        vt->vf = false;
    }
    return vt->masked_v ? enable_bits & ~VM_TMR_GUEST_V : enable_bits;
}

u64 el2_vtimer_hcr(u64 hcr, bool pending)
{
    hcr &= ~HCR_VF;
    return pending ? hcr | HCR_VI : hcr & ~HCR_VI;
}

u64 el2_vtimer_retire(struct el2_vtimer *vt, u64 hcr)
{
    *vt = (struct el2_vtimer){0};
    return el2_vtimer_hcr(hcr, false);
}

u64 el2_resume_elr(u64 esr, u64 elr)
{
    /* an hvc is taken with ELR past it already; a trapped MSR/MRS with ELR at the instruction */
    return ((esr >> 26) & 0x3f) == EC_HVC64 ? elr : elr + 4;
}

bool el2_wfi_wake(u64 esr, bool vgic_pending, u64 hcr, bool timer_handoff, bool ticked)
{
    /* ISS TI 0 is WFI */
    return (esr & 3) != 0 || vgic_pending || (hcr & (HCR_VI | HCR_VF)) || (!timer_handoff && ticked);
}

/* A guest timer's wake time in CNTPCT units, or ~0 when it cannot fire: only ENABLE without IMASK fires. */
static u64 wfi_timer_at(u64 ctl, u64 cval, u64 offset)
{
    return (ctl & CNTx_CTL_ENABLE) && !(ctl & CNTx_CTL_IMASK) ? cval + offset : ~0ULL;
}

u64 el2_wfi_deadline(u64 now, u64 next_tick, u64 cntv_ctl, u64 cntv_cval, u64 cntvoff, u64 cntp_ctl, u64 cntp_cval)
{
    u64 at = next_tick, v = wfi_timer_at(cntv_ctl, cntv_cval, cntvoff), p = wfi_timer_at(cntp_ctl, cntp_cval, 0);

    if (v < at)
        at = v;
    if (p < at)
        at = p;
    return at < now ? now : at;
}

u32 el2_fiq_classify(u64 cnthp_ctl, u64 cntp_ctl02, u64 cntv_ctl02, u64 ipi_sr, u64 vm_tmr)
{
    u32 src = 0;

    if (el2_timer_firing(cnthp_ctl))
        src |= EL2_FIQ_CNTHP;
    if (el2_timer_firing(cntv_ctl02) && (vm_tmr & VM_TMR_GUEST_V))
        src |= EL2_FIQ_GUEST_V;
    if (el2_timer_firing(cntp_ctl02) && (vm_tmr & VM_TMR_FIQ_ENA_ENA_P))
        src |= EL2_FIQ_GUEST_P;
    if (ipi_sr & IPI_SR_PENDING)
        src |= EL2_FIQ_IPI;
    return src;
}

u32 el2_timer_lines(u64 cntp_ctl02, u64 cntv_ctl02)
{
    return (el2_timer_firing(cntp_ctl02) ? EL2_FIQ_GUEST_P : 0) | (el2_timer_firing(cntv_ctl02) ? EL2_FIQ_GUEST_V : 0);
}

u64 el2_timer_run_mask(u32 lines)
{
    u64 mask = EL2_VM_TMR_GIC;

    if (lines & EL2_FIQ_GUEST_P)
        mask &= ~VM_TMR_FIQ_ENA_ENA_P;
    if (lines & EL2_FIQ_GUEST_V)
        mask &= ~VM_TMR_GUEST_V;
    return mask;
}

enum el2_hvc_class el2_hvc_classify(u64 x0, u32 guest_cpus)
{
    if (x0 == EL2_HVC_FID_VERSION)
        return EL2_HVC_OB_VERSION;
    if (x0 == EL2_HVC_FID_FIQ_DONE)
        return EL2_HVC_OB_FIQ_DONE;
    if (x0 == EL2_HVC_FID_OBHID_CLAIM)
        return EL2_HVC_OB_OBHID_CLAIM;
#ifndef RELEASE
    if (x0 == EL2_HVC_FID_OBHID_TEST)
        return EL2_HVC_OB_OBHID_TEST;
#endif
    if (x0 == EL2_BOOT_FAIL_FID)
        return EL2_HVC_OB_BOOT_FAIL;
    if (x0 == EL2_HVC_FID_WLAN_FW)
        return EL2_HVC_OB_WLAN_FW;
    if (x0 == EL2_HVC_FID_GPU_TLBI)
        return EL2_HVC_OB_GPU_TLBI;
#ifdef OB_DCP_FLIP /* other images classify the FID as unknown, so their code is the same as before the service existed */
    if (x0 == EL2_HVC_FID_DCP_FLIP)
        return EL2_HVC_OB_DCP_FLIP;
#endif
#ifdef SMC_TELEM
    if (x0 == EL2_HVC_FID_GPU_FLOOR)
        return EL2_HVC_OB_GPU_FLOOR;
#endif
    if ((x0 & ~(PSCI_FID_SMC64 | PSCI_FID_NUMBER)) != PSCI_FID_BASE)
        return EL2_HVC_UNKNOWN;

    switch (x0 & PSCI_FID_NUMBER) {
        case PSCI_FID_NUMBER_CPU_ON:
            return guest_cpus > 1 ? EL2_HVC_PSCI : EL2_HVC_PSCI_DENIED;
        case PSCI_FID_NUMBER_CPU_SUSPEND:
            return EL2_HVC_PSCI_DENIED;
        default:
            return EL2_HVC_PSCI;
    }
}

u64 el2_gpu_tlbi_decode(u64 op, u64 arg, u64 *operand)
{
    *operand = 0;
    if (op == EL2_GPU_TLBI_OP_PROBE)
        return EL2_GPU_TLBI_VERSION;
    if (op == EL2_GPU_TLBI_OP_ASID && arg < EL2_GPU_TLBI_NASID) {
        *operand = arg << 48;
        return 0;
    }
    return (u64)(s64)PSCI_RET_INVALID_PARAMETERS;
}

void el2_exit_begin(struct el2_status *st, enum el2_exit_class cls, u64 esr, u64 elr, u64 now)
{
    /* the frame's ESR means something only for a synchronous exit and an SError */
    u64 exc = cls == EL2_EXIT_SYNC || cls == EL2_EXIT_SERR ? esr : 0;

    st->exit_count[cls]++;
    if (cls == EL2_EXIT_SYNC)
        st->exit_ec[(esr >> 26) & 0x3f]++;
    /* the record first, then the total: a reader never sees a total ahead of its record */
    if (cls != EL2_EXIT_FIQ) {
        st->exit_ring[st->exit_ring_total & (EL2_EXIT_RING - 1)] =
            (struct el2_exit_rec){.t = now, .esr = exc, .elr = elr, .cls = cls};
        st->exit_ring_total++;
    }
}

void el2_exit_end(struct el2_status *st, enum el2_exit_class cls, u64 held)
{
    st->exit_ticks[cls] += held;
    if (held > st->exit_ticks_max[cls])
        st->exit_ticks_max[cls] = held;
}

/* The cumulative values a second sample is the delta of. */
static void sec_cumulative(const struct el2_status *st, u64 now, struct el2_sec_rec *c)
{
    *c = (struct el2_sec_rec){
        .t = now,
        .fiq_timer = st->fiq_cntp + st->fiq_cntv,
        .ppi_inject = st->vgic_ppi_inject_cntp + st->vgic_ppi_inject_cntv,
        .maint = st->vgic_maint_eoi + st->vgic_maint_uie + st->vgic_maint_lrenpie + st->vgic_maint_npie,
        .lr_fill = st->vgic_lr_fill,
        .lr_refill = st->vgic_lr_refill,
        .irq_ignored = st->irq_ignored,
        .icc_trap = st->vgic_icc_trap,
    };
    for (u32 i = 0; i < EL2_EXIT_CLASSES; i++) {
        c->exits += st->exit_count[i];
        c->handler_ticks += st->exit_ticks[i];
    }
}

bool el2_sec_sample(struct el2_status *st, struct el2_sec_rec *prev, u64 now)
{
    struct el2_sec_rec cum;

    if (!st->cntfrq)
        return false;
    sec_cumulative(st, now, &cum);
    if (!prev->t) {
        *prev = cum;
        return false;
    }
    if (now - prev->t < st->cntfrq)
        return false;
    st->sec[st->sec_total & (EL2_SEC_RING - 1)] = (struct el2_sec_rec){
        .t = now,
        .dt = now - prev->t,
        .fiq_timer = cum.fiq_timer - prev->fiq_timer,
        .ppi_inject = cum.ppi_inject - prev->ppi_inject,
        .maint = cum.maint - prev->maint,
        .lr_fill = cum.lr_fill - prev->lr_fill,
        .lr_refill = cum.lr_refill - prev->lr_refill,
        .irq_ignored = cum.irq_ignored - prev->irq_ignored,
        .icc_trap = cum.icc_trap - prev->icc_trap,
        .exits = cum.exits - prev->exits,
        .handler_ticks = cum.handler_ticks - prev->handler_ticks,
    };
    st->sec_total++;
    *prev = cum;
    return true;
}
