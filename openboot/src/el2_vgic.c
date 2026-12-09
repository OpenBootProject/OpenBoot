/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "el2_vgic.h"
#include "el2_vcpu.h"

#include "aic.h"
#include "arm_cpu_regs.h"
#include "cpu_regs.h"
#include "el2_guest_cfg.h" /* el2_resume_elr */
#include "el2_mmio.h"
#include "el2_vxhci.h"
#include "smp.h"
#include "string.h"
#include "dbg/dbg_config.h"
#ifdef USBPT
#include "el2_usbpt.h"
#endif
#include "usbpt_irq.h"
#ifdef TB_SVC_PWR
#include "tbsvc/tbsvc_irq_el2.h"
#endif
#include "utils.h"
#include "vgic.h"
#ifdef AGX_EXT
#include "agx_irqfwd.h"
#endif

/* The EL12 aliases: under E2H the plain ICC_EL1 names reach the EL2 copy from EL2, so the guest's
 * EL1 state goes through these — the same convention as ich_probe.c. */
#define SYS_ICC_SRE_EL12     sys_reg(3, 4, 12, 12, 5)
#define SYS_ICC_IGRPEN1_EL12 sys_reg(3, 4, 12, 12, 7)

/* The backend wires no physical AIC line but the forwarder's rows (below; SGIs are the fast-IPI doorbell): the other callbacks are harmless
 * stubs, so no other physical AIC interrupt can be enabled by guest MMIO. irqs_per_die is the measured AIC P (CAP0[15:0] =
 * 3104); the stubs never use it, the value keeps the config honest for the M2 backend. */
#define EL2_VGIC_IRQS_PER_DIE 3104

/* The model, its per-CPU vectors (the config requires them, the stubs never dereference one) and the MPIDR table are the
 * VM's (el2_vm); the ICH side below is the calling core's vCPU. The model's cpu index is the vCPU number.
 *
 * One lock, el2_vm_vgic_lock, guards the whole model (GICD, every vCPU's GICR bank, the SGI pending bits). It is the innermost
 * lock of the VM: the order is el2_vm_proxy_lock, then el2_vm_s2_lock, then el2_vm_vgic_lock. Nothing is taken or printed
 * with it held (a model call touches only the model and, for an SGI, the doorbell MSR), no path takes either of the other two
 * from inside it, so it cannot close a cycle; it is held for one model call or one exit fold, never across an ICH register
 * sequence, an `unexpected()` or a WFI wait. The ICH registers and the shadow are the calling core's own and need no lock. */
#define vgic (el2_vm.vgic)
#define VGIC_LOCK()   spin_lock(&el2_vm_vgic_lock)
#define VGIC_UNLOCK() spin_unlock(&el2_vm_vgic_lock)

static void stub_global_enable(void *ctx)
{
    UNUSED(ctx);
}
static void stub_route(void *ctx, u32 vector, u8 target)
{
    UNUSED(ctx);
    UNUSED(vector);
    UNUSED(target);
}
/* Tell vCPU `cpu` the model holds something new for it. The caller has pended it already (under the vGIC lock). The wake hint is stored
 * (release) and a `dsb ish` orders it, and the pend, before the IPI can be taken or the target's run state is read: the WFI wait stores
 * run = WFI, then `dsb ish`, then takes the hint, so one side always sees the other (no lost wakeup). The IPI goes only to a vCPU that is
 * in the guest or in the wait (el2_run_takes_doorbell); a core that is parked or not started yet is not sent one, and its pended bits
 * wait for the first fill after the start (the reset is the CPU_ON caller's, before it posts: el2_vgic_vcpu_reset_for). The vCPU index is
 * the ADT cpu index, which is what smp_send_ipi takes. Fast-IPI
 * path only: no AIC register, no print. */
static void vgic_wake(u32 cpu)
{
    struct el2_vcpu *t = cpu < MAX_CPUS ? el2_vcpu_ptr[cpu] : NULL;

    if (!t)
        return;
    __atomic_store_n(&t->wake_hint, 1, __ATOMIC_RELEASE);
    sysop("dsb ish");
    if (el2_run_takes_doorbell(__atomic_load_n(&t->run, __ATOMIC_ACQUIRE)))
        smp_send_ipi((int)cpu);
}

static void sgi_raise(void *ctx, u32 target_cpu, u32 sgi)
{
    UNUSED(ctx);
    UNUSED(sgi);
    if (target_cpu < MAX_CPUS)
        __atomic_fetch_add(&el2_vcpu_counts[target_cpu].sgi_rx, 1, __ATOMIC_RELAXED); /* the row `monitor el2cpus` prints */
    vgic_wake(target_cpu);
}

/* A write by this vCPU that may have made something deliverable to another one. A write into another vCPU's GICR frame (ISPENDR0,
 * ISENABLER0, ...) wakes that vCPU, in the guest or in its wait: bound, one IPI. A distributor write (an SPI's enable, pending or route) may
 * concern any vCPU; it wakes the ones held in the WFI wait, a vCPU in the guest picks the change up at its next exit (the bound is that
 * exit, at most one 10 ms tick). */
static void vgic_wake_after_write(u32 self, bool gicr, u32 fcpu)
{
    if (gicr) {
        if (fcpu != self)
            vgic_wake(fcpu);
        return;
    }
    for (u32 i = 0; i < el2_vm.cpus && i < MAX_CPUS; i++)
        if (i != self && el2_vcpu_ptr[i] && __atomic_load_n(&el2_vcpu_ptr[i]->run, __ATOMIC_ACQUIRE) == EL2_VCPU_WFI)
            vgic_wake(i);
}

void el2_vgic_spi_line(u32 intid, bool level)
{
    u32 self = el2_this_vcpu()->idx;
    u32 target = 0;
    bool routed;

    VGIC_LOCK();
    vgic_spi_set_line(&vgic, intid, level);
    routed = level && vgic_spi_target_cpu(&vgic, intid, &target);
    VGIC_UNLOCK();
    /* a vCPU held in the WFI wait is woken; the vCPU the SPI is routed to is kicked out of the guest (one IPI) so a completion is not left to its next exit (up to one 10 ms tick) */
    vgic_wake_after_write(self, false, 0);
    if (routed && target != self)
        vgic_wake(target);
}

/* usbpt hooks begin */
/* The vGIC side of the AIC-to-vGIC forwarder (EL2-held, no removing task: later plan, Windows-side driver/HAL work). It touches the model and the
 * mask word of a row's own vector, never a USB register, and it prints, allocates and waits for nothing. The table is set once before the
 * first guest entry and immutable afterwards, so a core that loads the pointer sees complete rows. */
_Static_assert(USBPT_LR_STATE_SHIFT == ICH_LR_STATE_SHIFT, "usbpt LR state field");
_Static_assert(USBPT_LR_HW == (1ULL << 61), "ICH_LR HW bit");

static const struct usbpt_irq_table *usbpt_tbl;
static u64 usbpt_fwd, usbpt_eoi;
static u64 usbpt_row_eoi[USBPT_ROWS];
static u8 usbpt_row_on[USBPT_ROWS];

#ifdef AGX_EXT
/* The GPU rows beside the USBPT ones: same contract, a second immutable table set before the first guest entry. Only latched
 * (a diagnostic count) ever changes, under the vGIC lock in the fold below. The SAPT row (2465) is LATCH: its EOI lowers the
 * line and never unmasks the vector (no device-side ack, D 25.3). */
static struct agx_fwd_table *agx_tbl;
static u64 agx_fwd, agx_eoi;
#endif

/* AIC CONFIG.ENABLE, set once: iBoot leaves it clear and nothing is delivered before it is set. Read first, written only when bit 0 is clear. Reached
 * only from el2_vgic_set_hw_table, i.e. on the USBPT=1 path and before any row vector can be unmasked. */
static u8 usbpt_aic_enabled;

static void usbpt_aic_enable(void)
{
    u32 cfg, next;

    if (!aic || __atomic_exchange_n(&usbpt_aic_enabled, 1, __ATOMIC_RELAXED))
        return;
    cfg = read32(aic->base + USBPT_AIC_CONFIG_OFF);
    if (usbpt_aic_enable_word(cfg, &next))
        write32(aic->base + USBPT_AIC_CONFIG_OFF, next);
}

void el2_vgic_set_hw_table(const struct usbpt_irq_table *t)
{
    if (t)
        usbpt_aic_enable();
    __atomic_store_n(&usbpt_tbl, t, __ATOMIC_RELEASE);
}

#ifdef AGX_EXT
void el2_vgic_set_agx_table(struct agx_fwd_table *t)
{
    if (t)
        usbpt_aic_enable(); /* the same AIC global CONFIG.ENABLE: iBoot leaves it clear, one write ever */
    __atomic_store_n(&agx_tbl, t, __ATOMIC_RELEASE);
}

void el2_vgic_agx_counts(u64 *fwd, u64 *eoi)
{
    *fwd = __atomic_load_n(&agx_fwd, __ATOMIC_RELAXED);
    *eoi = __atomic_load_n(&agx_eoi, __ATOMIC_RELAXED);
}
#endif

/* Under the vGIC lock (ISENABLER/ICENABLER). Every row stays masked at launch until Windows enables its SPI. */
static void hw_mask(u32 vector, bool enable)
{
    const struct usbpt_irq_table *t = __atomic_load_n(&usbpt_tbl, __ATOMIC_ACQUIRE);
    const struct usbpt_irq_row *row = t ? usbpt_irq_by_model_vector(t, vgic.cfg.spi_vector_base, vector) : NULL;

    if (row) {
#ifdef TB_SVC_PWR
        /* a Thunderbolt row: the guest's wish is kept; the vector is unmasked only while the port's ACIO domain is on and the row is not storm-flagged
         * (tbsvc_irq_el2.h); after the MaskClr the gate is checked again, so an ACIO off racing on another vCPU never leaves the vector unmasked */
        if (row->owner == USBPT_OWN_TB) {
            tbsvc_irq_el2_want(row->intid, enable);
            if (enable && tbsvc_irq_el2_may_unmask(row->intid)) {
                aic_unmask_irq(row->vector);
                if (!tbsvc_irq_el2_may_unmask(row->intid))
                    aic_mask_irq(row->vector);
            } else if (!enable)
                aic_mask_irq(row->vector);
        } else
#endif
        if (enable)
            aic_unmask_irq(row->vector);
        else
            aic_mask_irq(row->vector);
        __atomic_store_n(&usbpt_row_on[row - t->row], enable, __ATOMIC_RELAXED);
#ifdef USBPT /* the debug core reads the port's bit (`monitor usbpt`) */
        if (enable)
            __atomic_fetch_or(&el2_usbpt_stat.enabled, 1u << (row->port & 7), __ATOMIC_RELAXED);
        else
            __atomic_fetch_and(&el2_usbpt_stat.enabled, ~(1u << (row->port & 7)), __ATOMIC_RELAXED);
#endif
        return;
    }
#ifdef AGX_EXT
    /* not a USBPT row: the GPU rows mask the same way, with no USBPT port stat */
    {
        const struct agx_fwd_table *at = __atomic_load_n(&agx_tbl, __ATOMIC_ACQUIRE);
        const struct agx_fwd_row *ar = at ? agx_fwd_by_model_vector(at, vgic.cfg.spi_vector_base, vector) : NULL;

        if (!ar)
            return;
        AGX_STAT(enable ? &el2_usbpt_stat.agx_en[ar - at->row] : &el2_usbpt_stat.agx_dis[ar - at->row]);
        if (enable)
            aic_unmask_irq(ar->vector);
        else
            aic_mask_irq(ar->vector);
    }
#endif
}

static void hw_mask_set(void *ctx, u32 vector)
{
    UNUSED(ctx);
    hw_mask(vector, false);
}

static void hw_mask_clear(void *ctx, u32 vector)
{
    UNUSED(ctx);
    hw_mask(vector, true);
}

/* An edge SPI's rising and falling edge under one lock hold: the model latches it pending when the guest configured it edge (a GICv2m frame's
 * SPIs; a level SPI is left low, so nothing is pending). The vCPU it is routed to is rung, as el2_vgic_spi_line_now. Takes only the vGIC lock. */
void el2_vgic_spi_pulse_now(u32 intid)
{
    u32 self = el2_this_vcpu()->idx;
    u32 owed = 0;
    bool routed;

    VGIC_LOCK();
    vgic_spi_pulse(&vgic, intid);
    routed = vgic_spi_target_cpu(&vgic, intid, &owed);
    VGIC_UNLOCK();
    vgic_wake_after_write(self, false, 0);
    if (routed && owed != self)
        vgic_wake(owed);
}

void el2_vgic_aic_enable(void)
{
    usbpt_aic_enable();
}

void el2_vgic_spi_line_now(u32 intid, bool level)
{
    u32 self = el2_this_vcpu()->idx;
    u32 owed = 0;
    bool routed;

    VGIC_LOCK();
    vgic_spi_set_line(&vgic, intid, level);
    routed = vgic_spi_target_cpu(&vgic, intid, &owed);
    VGIC_UNLOCK();
    if (!level)
        return;
#ifdef AGX_EXT
    /* the raised-line counter attributes the line to its owner: a GPU INTID (140..143) is no USBPT forward */
    {
        const struct agx_fwd_table *at = __atomic_load_n(&agx_tbl, __ATOMIC_ACQUIRE);

        const struct agx_fwd_row *ar = at ? agx_fwd_by_intid(at, intid) : NULL;

        if (ar) {
            __atomic_fetch_add(&agx_fwd, 1, __ATOMIC_RELAXED);
            AGX_STAT(&el2_usbpt_stat.agx_inj[ar - at->row]);
        } else
            __atomic_fetch_add(&usbpt_fwd, 1, __ATOMIC_RELAXED);
    }
#else
    __atomic_fetch_add(&usbpt_fwd, 1, __ATOMIC_RELAXED);
#endif
    /* the calling core's own entry refill follows; a SPI the model does not deliver yet is refilled by the guest's later enable */
    if (routed && owed != self)
        vgic_wake(owed);
}

/* The take: the IACK read already acked the event (and, measured, masked the vector). MaskSet first when the AIC did not, then the line, so the guest
 * cannot EOI (and unmask) a vector that is not yet masked. The unmask is the guest's EOI, usbpt_fold_eoi. */
bool el2_vgic_usbpt_event(u32 event)
{
    const struct usbpt_irq_table *t = __atomic_load_n(&usbpt_tbl, __ATOMIC_ACQUIRE);
    const struct usbpt_irq_row *row;
    u32 act;

    if (!t || !aic || usbpt_event_classify(t, event, aic->max_irq, &row) != USBPT_EV_ROW)
        return false;
    act = usbpt_take_actions(t, row);
    if (act & USBPT_ACT_MASK_SET)
        aic_mask_irq(row->vector);
    if (act & USBPT_ACT_RAISE)
        el2_vgic_spi_line_now(row->intid, true);
    return true;
}

void el2_vgic_usbpt_counts(u64 *fwd, u64 *eoi)
{
    *fwd = __atomic_load_n(&usbpt_fwd, __ATOMIC_RELAXED);
    *eoi = __atomic_load_n(&usbpt_eoi, __ATOMIC_RELAXED);
}

bool el2_vgic_usbpt_row_stats(u32 intid, u64 *eoi, bool *enabled)
{
    const struct usbpt_irq_table *t = __atomic_load_n(&usbpt_tbl, __ATOMIC_ACQUIRE);
    const struct usbpt_irq_row *row = t ? usbpt_irq_by_intid(t, intid) : NULL;

    if (!row)
        return false;
    *eoi = __atomic_load_n(&usbpt_row_eoi[row - t->row], __ATOMIC_RELAXED);
    *enabled = __atomic_load_n(&usbpt_row_on[row - t->row], __ATOMIC_RELAXED) != 0;
    return true;
}

/* After the fold, under the vGIC lock: the guest's EOI of a row's level SPI. The line goes low first and the vector is unmasked second: an unmask
 * first could lose a re-fire taken on another core between the two steps and leave the line masked for ever. The ELRSR bit decides whether an
 * LR is free (the shadow of a free LR is stale), as in the fold. */
static void usbpt_fold_eoi(struct el2_vgic_vcpu *g)
{
    const struct usbpt_irq_table *t = __atomic_load_n(&usbpt_tbl, __ATOMIC_ACQUIRE);
#ifdef AGX_EXT
    struct agx_fwd_table *at = __atomic_load_n(&agx_tbl, __ATOMIC_ACQUIRE);
#endif

    for (u32 n = 0; n < VGIC_NR_LR; n++) {
        const struct usbpt_irq_row *row;
        struct usbpt_step steps[2];
        int count;

        if (t && usbpt_lr_eoi(t, g->ich.lr[n], !!(g->ich.elrsr & BIT(n)), &row)) {
            count = usbpt_eoi_plan(row, steps);
            for (int i = 0; i < count; i++) {
                if (steps[i].op == USBPT_STEP_LINE0)
                    vgic_spi_set_line(&vgic, steps[i].arg, false);
#ifdef TB_SVC_PWR
                else if (row->owner == USBPT_OWN_TB) { /* the same gate as the enable: no unmask with the port's ACIO off or a storm flag */
                    if (tbsvc_irq_el2_may_unmask(row->intid)) {
                        aic_unmask_irq(steps[i].arg);
                        if (!tbsvc_irq_el2_may_unmask(row->intid))
                            aic_mask_irq(steps[i].arg);
                    }
                }
#endif
                else
                    aic_unmask_irq(steps[i].arg);
            }
            __atomic_fetch_add(&usbpt_eoi, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&usbpt_row_eoi[row - t->row], 1, __ATOMIC_RELAXED);
#ifdef USBPT
            __atomic_fetch_add(&el2_usbpt_stat.eoi[row->port & 7], 1, __ATOMIC_RELAXED);
#endif
            continue;
        }
#ifdef AGX_EXT
        /* a GPU row's EOI: same line-low-then-unmask order; the LATCH row (SAPT) plans no MaskClr and never re-delivers */
        if (at) {
            const struct agx_fwd_row *arow;
            struct agx_fwd_step asteps[2];
            int acount;

            if (!agx_fwd_lr_eoi(at, g->ich.lr[n], !!(g->ich.elrsr & BIT(n)), &arow))
                continue;
            acount = agx_fwd_eoi_plan(at, arow, asteps); /* latched++ is a diagnostic count */
            for (int i = 0; i < acount; i++) {
                if (asteps[i].op == AGX_FWD_STEP_LINE0)
                    vgic_spi_set_line(&vgic, asteps[i].arg, false);
                else
                    aic_unmask_irq(asteps[i].arg);
                if (asteps[i].op == AGX_FWD_STEP_MASK_CLR)
                    AGX_STAT(&el2_usbpt_stat.agx_unmask[arow - at->row]);
            }
            __atomic_fetch_add(&agx_eoi, 1, __ATOMIC_RELAXED);
            AGX_STAT(&el2_usbpt_stat.agx_eoi[arow - at->row]);
        }
#endif
    }
}
/* usbpt hooks end */

/* The LRs of each vCPU's latest fill [0] and latest fold [1] for `monitor el2regs`: written and read by the vCPU's own core only. Static, so
 * struct el2_vcpu (and the EL2_STATE_* offsets of the vector asm) keep their layout. */
static u64 lr_trace[MAX_CPUS][2][VGIC_NR_LR];

/* The clock of the model's SGI rings: the physical counter, the one the tick and the sample use. */
static u64 vgic_clock(void *ctx)
{
    UNUSED(ctx);
    return mrs(CNTPCT_EL0);
}

static const struct vgic_aic_backend vgic_backend = {
    .ctx = NULL,
    .global_enable = stub_global_enable,
    .mask_set = hw_mask_set,
    .mask_clear = hw_mask_clear,
    .route = stub_route,
    .sgi_raise = sgi_raise,
    .now = vgic_clock,
};

/* =================== the hardware ICH, up lazily on the first synthetic access =================== */

static u64 ich_lr_rd(u32 n)
{
    switch (n) {
    case 0:
        return mrs(SYS_ICH_LR0_EL2);
    case 1:
        return mrs(SYS_ICH_LR1_EL2);
    case 2:
        return mrs(SYS_ICH_LR2_EL2);
    case 3:
        return mrs(SYS_ICH_LR3_EL2);
    case 4:
        return mrs(SYS_ICH_LR4_EL2);
    case 5:
        return mrs(SYS_ICH_LR5_EL2);
    case 6:
        return mrs(SYS_ICH_LR6_EL2);
    default:
        return mrs(SYS_ICH_LR7_EL2);
    }
}

static void ich_lr_wr(u32 n, u64 v)
{
    switch (n) {
    case 0:
        msr(SYS_ICH_LR0_EL2, v);
        break;
    case 1:
        msr(SYS_ICH_LR1_EL2, v);
        break;
    case 2:
        msr(SYS_ICH_LR2_EL2, v);
        break;
    case 3:
        msr(SYS_ICH_LR3_EL2, v);
        break;
    case 4:
        msr(SYS_ICH_LR4_EL2, v);
        break;
    case 5:
        msr(SYS_ICH_LR5_EL2, v);
        break;
    case 6:
        msr(SYS_ICH_LR6_EL2, v);
        break;
    default:
        msr(SYS_ICH_LR7_EL2, v);
        break;
    }
}

static void ich_wr(u32 reg, u64 v)
{
    switch (reg) {
    case VGIC_ICH_AP0R0:
        msr(SYS_ICH_AP0R0_EL2, v);
        break;
    case VGIC_ICH_AP1R0:
        msr(SYS_ICH_AP1R0_EL2, v);
        break;
    case VGIC_ICH_VMCR:
        msr(SYS_ICH_VMCR_EL2, v);
        break;
    case VGIC_ICH_HCR:
        msr(SYS_ICH_HCR_EL2, v);
        break;
    default:
        ich_lr_wr(reg - VGIC_ICH_LR0, v);
        break;
    }
}

/* The level sources behind the model's lines are read again here, at every exit fold and on
 * every maintenance IRQ (spec 6.5): the guest timers' CNT{P,V}_CTL_EL02 drive PPI 30 and PPI 27.
 * A line still high after an EOI pends again through the model's level semantics; a line that
 * dropped retires. The entry derives the timers' VM_TMR bits from these lines. */
static void el2_vgic_sample_levels_locked(void)
{
    struct el2_vcpu *v = el2_this_vcpu();
    struct el2_vgic_vcpu *g = &v->vg;
    struct el2_status *st = &v->status;
    u32 lines = el2_timer_lines(mrs(CNTP_CTL_EL02), mrs(CNTV_CTL_EL02));
    u32 rose = lines & ~g->timer_lines;

    vgic_ppi_set_line(&vgic, v->idx, EL2_PPI_CNTP - VGIC_NR_SGI, lines & EL2_FIQ_GUEST_P);
    vgic_ppi_set_line(&vgic, v->idx, EL2_PPI_CNTV - VGIC_NR_SGI, lines & EL2_FIQ_GUEST_V);
    if (rose & EL2_FIQ_GUEST_P)
        st->vgic_ppi_inject_cntp++;
    if (rose & EL2_FIQ_GUEST_V)
        st->vgic_ppi_inject_cntv++;
    g->timer_lines = lines;
}

static void el2_vgic_sample_levels(void)
{
    VGIC_LOCK();
    el2_vgic_sample_levels_locked();
    VGIC_UNLOCK();
}

bool el2_vgic_wfi_pending(void)
{
    struct el2_vcpu *v = el2_this_vcpu();
    struct el2_vgic_vcpu *g = &v->vg;
    bool pending;

    if (!g->ich_on)
        return false;
    VGIC_LOCK();
    el2_vgic_sample_levels_locked();
    pending = vgic_wfi_pending(&vgic, v->idx);
    VGIC_UNLOCK();
    return pending;
}

bool el2_vgic_wfi_due(bool force)
{
    struct el2_vcpu *v = el2_this_vcpu();
    bool hinted = __atomic_exchange_n(&v->wake_hint, 0, __ATOMIC_ACQUIRE) != 0;
    u32 lines = el2_timer_lines(mrs(CNTP_CTL_EL02), mrs(CNTV_CTL_EL02));

    if (hinted)
        __atomic_fetch_add(&el2_vcpu_counts[v->idx].hint_wakes, 1, __ATOMIC_RELAXED); /* its own core is the only writer */
    return force || hinted || lines != v->vg.timer_lines;
}

void el2_vgic_vcpu_reset_for(u32 idx)
{
    struct el2_vcpu *v = idx < MAX_CPUS ? el2_vcpu_ptr[idx] : NULL;

    if (!v)
        return;
    VGIC_LOCK();
    vgic_cpu_reset(&vgic, idx);
    v->vg.timer_lines = 0;
    VGIC_UNLOCK();
    __atomic_store_n(&v->wake_hint, 0, __ATOMIC_RELEASE);
}

void el2_vgic_vcpu_reset(void)
{
    el2_vgic_vcpu_reset_for(el2_this_vcpu()->idx);
}

u32 el2_vgic_timer_lines(void)
{
    struct el2_vcpu *v = el2_this_vcpu();
    struct el2_vgic_vcpu *g = &v->vg;
    return g->timer_lines;
}

/* Save the host ICH state, enable SRE and Group 1, and set up the shadow the first guest entry
 * loads: empty LRs and active priorities, VMCR = VENG1 | VPMR 0xf0, ICH_HCR En|TC|TALL1.
 * TC|TALL1 arms the one-shot local-ICC trace: the first EL1 Group-1 ICC access traps here
 * (EC 0x18), is recorded, and re-executes natively once TC/TALL1 are dropped
 * (el2_vgic_trace_sysreg). The guest ICH registers are written by the world switch only. */
static void ich_enable(void)
{
    struct el2_vcpu *v = el2_this_vcpu();
    struct el2_vgic_vcpu *g = &v->vg;
    if (!g->host_ich_saved) {
        g->host.hcr = mrs(SYS_ICH_HCR_EL2);
        g->host.vmcr = mrs(SYS_ICH_VMCR_EL2);
        g->host.ap0r0 = mrs(SYS_ICH_AP0R0_EL2);
        g->host.ap1r0 = mrs(SYS_ICH_AP1R0_EL2);
        for (u32 i = 0; i < 8; i++)
            g->host.lr[i] = ich_lr_rd(i);
        g->host.sre = mrs(SYS_ICC_SRE_EL12);
        g->host.ig = mrs(SYS_ICC_IGRPEN1_EL12);
        g->host_ich_saved = true;
    }
    msr(SYS_ICC_SRE_EL12, g->host.sre | ICC_SRE_SRE);
    msr(SYS_ICC_IGRPEN1_EL12, ICC_IGRPEN1_EN);
    sysop("isb");
    memset(&g->ich, 0, sizeof(g->ich));
    g->ich.vmcr = ICH_VMCR_VENG1 | ((u64)0xf0 << ICH_VMCR_VPMR_SHIFT);
    g->ich.hcr = ICH_HCR_EN | ICH_HCR_TC | ICH_HCR_TALL1;
    g->last_fold = 0;
    g->entry_misr = 0;
    g->ich_on = true;
    /* the first Windows GIC access is the timer handoff point: the timers become PPI lines */
    el2_guest_timer_handoff();
    g->timer_lines = 0;
    el2_vgic_sample_levels();
}

/*
 * Guest exit (spec 6.3, XNU's baseline): MISR, ELRSR and the EOIcount of ICH_HCR are snapshotted
 * while En is still set, then En is cleared (the write from the shadow also zeroes EOIcount) and
 * VMCR, the active priorities and every loaded LR the ELRSR does not mark free are read into the
 * shadow and folded into the model, the EOIcount completions included.
 */
void el2_vgic_exit(void)
{
    struct el2_vcpu *v = el2_this_vcpu();
    struct el2_vgic_vcpu *g = &v->vg;
    struct el2_status *st = &v->status;
    u32 eoicount;

    if (!g->ich_on)
        return;
    g->ich.misr = mrs(SYS_ICH_MISR_EL2);
    g->ich.elrsr = mrs(SYS_ICH_ELRSR_EL2);
    eoicount = FIELD_GET(ICH_HCR_EOICOUNT, mrs(SYS_ICH_HCR_EL2));
    msr(SYS_ICH_HCR_EL2, g->ich.hcr & ~ICH_HCR_EN);
    sysop("isb");
    g->ich.vmcr = mrs(SYS_ICH_VMCR_EL2);
    g->ich.ap0r0 = mrs(SYS_ICH_AP0R0_EL2);
    g->ich.ap1r0 = mrs(SYS_ICH_AP1R0_EL2);
    for (u32 n = 0; n < VGIC_NR_LR; n++)
        if (g->ich.lr[n] && !(g->ich.elrsr & BIT(n)))
            g->ich.lr[n] = ich_lr_rd(n);
    for (u32 n = 0; n < VGIC_NR_LR; n++)
        lr_trace[v->idx][1][n] = g->ich.lr[n];
    VGIC_LOCK();
    g->last_fold = vgic_lr_fold(&vgic, v->idx, g->ich.lr, g->ich.elrsr);
    st->vgic_lr_fold += g->last_fold;
    if (eoicount) {
        st->vgic_maint_eoicount += eoicount;
        g->last_fold += vgic_eoicount_fold(&vgic, v->idx, g->ich.lr, eoicount);
    }
    usbpt_fold_eoi(g);
    st->vgic_vmcr = g->ich.vmcr;
    el2_vgic_sample_levels_locked();
    __atomic_store_n(&el2_vcpu_counts[v->idx].sgi_taken, vgic.sgi_taken[v->idx], __ATOMIC_RELAXED);
    VGIC_UNLOCK();
}

/* Guest entry: the LRs are rebuilt from the model, then written in the order of
 * vgic_ich_enter_writes — AP0R0, AP1R0, LR0..7, VMCR, ICH_HCR from the shadow (En last). MISR
 * is read back once En is set: a refill that left a maintenance cause behind shows there. */
void el2_vgic_enter(void)
{
    struct el2_vcpu *v = el2_this_vcpu();
    struct el2_vgic_vcpu *g = &v->vg;
    struct el2_status *st = &v->status;
    struct vgic_ich_write w[VGIC_ICH_ENTER_WRITES];
    u32 filled;

    if (!g->ich_on)
        return;
    VGIC_LOCK();
    filled = vgic_lr_fill(&vgic, v->idx, g->ich.lr);
    __atomic_store_n(&el2_vcpu_counts[v->idx].sgi_lr, vgic.sgi_lr[v->idx], __ATOMIC_RELAXED);
    VGIC_UNLOCK();
    for (u32 n = 0; n < VGIC_NR_LR; n++)
        lr_trace[v->idx][0][n] = g->ich.lr[n];
    if (filled) {
        st->vgic_lr_fill++;
        if (g->last_fold)
            st->vgic_lr_refill++;
    }
    g->last_fold = 0;
    vgic_ich_enter_writes(&g->ich, w);
    for (u32 i = 0; i < VGIC_ICH_ENTER_WRITES; i++)
        ich_wr(w[i].reg, w[i].val);
    sysop("isb");
    g->entry_misr = mrs(SYS_ICH_MISR_EL2);
}

enum vgic_irq_kind el2_vgic_irq(void)
{
    struct el2_vcpu *v = el2_this_vcpu();
    struct el2_vgic_vcpu *g = &v->vg;
    struct el2_status *st = &v->status;
    enum vgic_irq_kind kind = vgic_irq_classify(g->ich_on, g->ich.misr, g->entry_misr);

    if (g->ich_on && g->ich.misr) {
        struct vgic_maint_cnt cause = vgic_maint_decode(g->ich.misr);

        st->vgic_maint_eoi += cause.eoi;
        st->vgic_maint_uie += cause.uie;
        st->vgic_maint_lrenpie += cause.lrenpie;
        st->vgic_maint_npie += cause.npie;
        el2_vgic_sample_levels();
    }
    if (kind == VGIC_IRQ_MAINT_UNKNOWN || kind == VGIC_IRQ_UNCLEARED) {
        st->vgic_maint_unknown++;
        st->vgic_maint_unknown_misr = kind == VGIC_IRQ_UNCLEARED ? g->entry_misr : g->ich.misr;
    }
    return kind;
}

/* The tick's sample of this vCPU's vGIC side for `monitor el2regs`: the shadow, the LRs of the latest fill and fold, the model's SGI state and
 * the SGI rings (under the vGIC lock, like every model read). No print. */
void el2_vgic_regs_snapshot(struct el2_vcpu_regs *r)
{
    struct el2_vcpu *v = el2_this_vcpu();
    const struct el2_vgic_vcpu *g = &v->vg;
    const struct vgic_cpu_state *c;
    u32 i = v->idx;

    r->ich_hcr = g->ich.hcr;
    r->ich_vmcr = g->ich.vmcr;
    for (u32 n = 0; i < MAX_CPUS && n < EL2_REGS_LRS && n < VGIC_NR_LR; n++) {
        r->fill_lr[n] = lr_trace[i][0][n];
        r->fold_lr[n] = lr_trace[i][1][n];
    }
    if (i >= MAX_CPUS || i >= vgic.cfg.num_cpus)
        return;
    c = &vgic.cpu[i];
    VGIC_LOCK();
    r->sgi_pending = c->sgi_pending;
    r->sgi_active = c->sgi_active;
    r->sgi_loaded = c->loaded[0] & 0xffff;
    r->sgi_repend = c->sgi_repend;
    r->sgi_kept = vgic.sgi_kept[i];
    r->sgi_lr = vgic.sgi_lr[i];
    r->sgi_taken = vgic.sgi_taken[i];
    r->tx_n = vgic.sgi_tx_n[i];
    r->fold_n = vgic.sgi_fold_n[i];
    for (u32 n = 0; n < EL2_REGS_RING; n++) {
        r->tx[n][0] = vgic.sgi_tx[i][n].meta;
        r->tx[n][1] = vgic.sgi_tx[i][n].time;
        r->fold[n][0] = vgic.sgi_fold[i][n].meta;
        r->fold[n][1] = vgic.sgi_fold[i][n].time;
    }
    VGIC_UNLOCK();
}

void el2_vgic_irq_dump(void)
{
    struct el2_vcpu *v = el2_this_vcpu();
    struct el2_vgic_vcpu *g = &v->vg;
    printf("EL2 vGIC IRQ: ich_on=%u misr=0x%lx entry_misr=0x%lx elrsr=0x%lx hcr=0x%lx vmcr=0x%lx\n",
           g->ich_on, g->ich.misr, g->entry_misr, g->ich.elrsr, g->ich.hcr, g->ich.vmcr);
    for (u32 n = 0; n < VGIC_NR_LR; n++)
        if (g->ich.lr[n])
            printf("EL2 vGIC IRQ: lr%u=0x%lx\n", n, g->ich.lr[n]);
}

void el2_vgic_restore_host(void)
{
    struct el2_vcpu *v = el2_this_vcpu();
    struct el2_vgic_vcpu *g = &v->vg;
    if (!g->ich_on)
        return;
    msr(SYS_ICH_HCR_EL2, g->host.hcr & ~ICH_HCR_EN);
    for (u32 i = 0; i < 8; i++)
        ich_lr_wr(i, g->host.lr[i]);
    msr(SYS_ICH_AP0R0_EL2, g->host.ap0r0);
    msr(SYS_ICH_AP1R0_EL2, g->host.ap1r0);
    msr(SYS_ICH_VMCR_EL2, g->host.vmcr); /* VMCR last, like the probe harness */
    msr(SYS_ICH_HCR_EL2, g->host.hcr);
    msr(SYS_ICC_SRE_EL12, g->host.sre);
    msr(SYS_ICC_IGRPEN1_EL12, g->host.ig);
    sysop("isb");
    g->ich_on = false;
}

/* =================== the one-shot local-ICC trace =================== */

/*
 * Consume the first EL1 ICC trap after the lazy activation, or count the ones that should no
 * longer arrive. The CONSUME path records the raw ESR, disarms TC/TALL1 in the HCR shadow (En
 * retained; only the world switch writes ICH_HCR) and leaves ELR and every register
 * untouched — the trapped MSR/MRS simply runs again, now against the hardware virtual
 * interface instead of the trap. Nothing is emulated here.
 */
bool el2_vgic_trace_sysreg(struct el2_frame *f)
{
    struct el2_vcpu *v = el2_this_vcpu();
    struct el2_vgic_vcpu *g = &v->vg;
    struct el2_status *st = &v->status;
    struct el2_sysreg_iss iss;

    if (!g->ich_on || !el2_iss_decode_sysreg(f->esr, &iss))
        return false;
    switch (el2_vgic_trace_classify(g->icc_traced, &iss)) {
    case EL2_VGIC_TRACE_CONSUME:
        st->vgic_icc_first_esr = f->esr; /* raw ESR, ISS included */
        st->vgic_icc_first = 1;
        g->ich.hcr &= ~(ICH_HCR_TC | ICH_HCR_TALL1); /* the one-shot: the entry drops TC/TALL1, En retained */
        g->icc_traced = true;
        return true; /* f->elr untouched: the instruction re-executes natively */
    case EL2_VGIC_TRACE_UNEXPECTED:
        st->vgic_icc_trap++;
        st->vgic_icc_unexp_esr = f->esr; /* raw ESR: the ISS names the exact register */
        return false; /* the caller's pmu filter and unexpected() stay in charge */
    case EL2_VGIC_TRACE_SGI: {
        u32 reached;

        VGIC_LOCK();
        reached = vgic_icc_sgi1r_write(&vgic, v->idx, iss.rt == 31 ? 0 : f->x[iss.rt]);
        VGIC_UNLOCK();
        st->vgic_sgi_trap++;
        if (reached & VGIC_SGI_SELF)
            st->vgic_sgi_self++;
        if (reached & VGIC_SGI_UNMATCHED)
            st->vgic_sgi_remote_reject++;
        f->elr = el2_resume_elr(f->esr, f->elr);
        return true;
    }
    default:
        return false;
    }
}

void el2_vgic_vm_prepare(u32 ncpus, const u64 *mpidrs)
{
    struct vgic_config cfg = {
        .num_cpus = ncpus,
        .irqs_per_die = EL2_VGIC_IRQS_PER_DIE,
        .spi_count = EL2_VGIC_SPI_COUNT,
        .spi_vector_base = 0,
        .cpu_vectors = el2_vm.stub_vector,
        .cpu_mpidrs = el2_vm.mpidr,
    };

    if (ncpus == 0 || ncpus > MAX_CPUS)
        el2_guest_return(EL2_RUN_ERR_UNEXPECTED);
    /* what each vCPU reads as MPIDR: the GICR affinity and the SGI targets match by construction */
    for (u32 i = 0; i < ncpus; i++)
        el2_vm.mpidr[i] = mpidrs[i];
    if (!vgic_init(&vgic, &cfg, &vgic_backend))
        el2_guest_return(EL2_RUN_ERR_UNEXPECTED);
}

/* vCPU 0 keeps the lazy activation (the first Windows GIC access). A secondary starts after it, so it takes the state vCPU 0
 * had once its one-shot ICC trace had fired: ICH on, the same shadow with TC/TALL1 already dropped, icc_traced true (the first
 * ICC access of the secondary is then no trap, an ICC trap after it counts in vgic_icc_trap), timers as PPI lines. Exit path:
 * el2_vgic_restore_host on this core (from el2_guest_restore_host) puts the host's ICH and ICC state back and clears ich_on. */
void el2_vgic_vcpu_prepare(u32 vcpu)
{
    struct el2_vgic_vcpu *g = &el2_this_vcpu()->vg;

    el2_vgic_restore_host(); /* a guest that died without restoring leaves the ICH on */
    g->host_ich_saved = false;
    g->icc_traced = false;
    if (vcpu) {
        /* No model reset here: the CPU_ON caller reset the vCPU's bank before it posted the start (el2_smp_cpu_on), so an SGI or GICR
         * write another vCPU made after that stands. */
        ich_enable();
        g->ich.hcr = ICH_HCR_EN;
        g->icc_traced = true;
    }
}

u64 el2_vgic_gicr_size(void)
{
    return (u64)el2_vm.cpus * VGIC_GICR_FRAME_SIZE;
}

/* =================== the synthetic window: offset classification =================== */
/* The GICR window is one 0x20000 frame per vCPU (vgic_gicr_frame maps an offset to a vCPU); the checks below are per frame. */

/*
 * Whether the model documents an offset for an access of this size and direction. The model's
 * reads return 0 and cannot distinguish an unimplemented offset from an architectural RAZ, so the
 * unknown offsets are rejected here — counted in vgic_mmio_reject and failed closed — instead of
 * being silently RAZ/WI. Architectural RAZ/WI subranges (GICD bitmap word 0, private INTIDs,
 * IROUTER RES0 halves) are documented and count as known. Mirrors the coverage of vgic_gicd_*.
 */
static bool el2_vgic_gicd_known(u32 off, u8 size, bool write, u32 spi_count)
{
    u32 bank_bytes = 4 * (spi_count / 32);

    if (off & (size - 1)) /* the decoder hands us architecturally aligned accesses */
        return false;
    if (size == 1) /* byte-addressable IPRIORITYR only (Windows programs it with byte stores) */
        return off >= VGIC_GICD_IPRIORITYR_BASE && off < VGIC_GICD_IPRIORITYR_BASE + spi_count;
    if (size == 2) /* no GICD register is halfword-addressable */
        return false;
    if (size == 8)
        return off >= VGIC_GICD_IROUTER_BASE && off < VGIC_GICD_IROUTER_BASE + 8 * spi_count;

    switch (off) {
    case VGIC_GICD_CTLR:
        return true;
    case VGIC_GICD_TYPER:
    case VGIC_GICD_IIDR:
        return !write;
    default:
        break;
    }
    if (off >= VGIC_GICD_PIDR4 && off <= VGIC_GICD_CIDR0 + 12)
        return !write; /* CoreLink ID bank: read-only */
    if ((off >= VGIC_GICD_IGROUPR_BASE && off < VGIC_GICD_IGROUPR_BASE + bank_bytes) ||
        (off >= VGIC_GICD_ISENABLER_BASE && off < VGIC_GICD_ISENABLER_BASE + bank_bytes) ||
        (off >= VGIC_GICD_ICENABLER_BASE && off < VGIC_GICD_ICENABLER_BASE + bank_bytes) ||
        (off >= VGIC_GICD_ISPENDR_BASE && off < VGIC_GICD_ISPENDR_BASE + bank_bytes) ||
        (off >= VGIC_GICD_ICPENDR_BASE && off < VGIC_GICD_ICPENDR_BASE + bank_bytes))
        return true; /* word 0 (private INTIDs) is documented RAZ/WI */
    if (off >= VGIC_GICD_IPRIORITYR_BASE && off < VGIC_GICD_IPRIORITYR_BASE + spi_count)
        return true;
    if (off >= VGIC_GICD_ISACTIVER_BASE && off < VGIC_GICD_ISACTIVER_BASE + spi_count / 8)
        return !write; /* active-state readback */
    if (off >= VGIC_GICD_ICACTIVER_BASE && off < VGIC_GICD_ICACTIVER_BASE + spi_count / 8)
        return write; /* write-only clear */
    if (off >= VGIC_GICD_ICFGR_BASE && off < VGIC_GICD_ICFGR_BASE + spi_count / 4)
        return true; /* Windows programs trigger polarity here; word 0/1 (private) are WI */
    if (off >= VGIC_GICD_IROUTER_BASE && off < VGIC_GICD_IROUTER_BASE + 8 * spi_count)
        return (off & 3) == 0; /* sub-word offsets of the array are rejected, not RAZed */
    return false;
}

/* The GICR coverage of vgic_gicr_* for the RD frame and the SGI frame of one vCPU (off is inside its frame). */
static bool el2_vgic_gicr_known(u32 off, u8 size, bool write)
{
    if (off & (size - 1))
        return false;
    if (size == 1) { /* byte-addressable SGI-frame IPRIORITYR only */
        u32 o;

        if (off < VGIC_GICR_SGI_FRAME)
            return false;
        o = off - VGIC_GICR_SGI_FRAME;
        return o >= VGIC_GICR_IPRIORITYR0 - VGIC_GICR_SGI_FRAME &&
               o < VGIC_GICR_IPRIORITYR0 - VGIC_GICR_SGI_FRAME + 32;
    }
    if (size == 2) /* no GICR register is halfword-addressable */
        return false;
    if (size == 8) {
        if (write)
            return off == VGIC_GICR_PROPBASER || off == VGIC_GICR_PENDBASER;
        return off == VGIC_GICR_TYPER || off == VGIC_GICR_PROPBASER || off == VGIC_GICR_PENDBASER;
    }
    if (off < VGIC_GICR_SGI_FRAME) { /* RD frame */
        switch (off) {
        case VGIC_GICR_RD_CTLR:
        case VGIC_GICR_WAKER:
            return true;
        case VGIC_GICR_IIDR:
        case VGIC_GICR_TYPER:
        case VGIC_GICR_TYPER + 4:
            return !write;
        default:
            break;
        }
        if (off >= VGIC_GICR_PIDR4 && off <= VGIC_GICR_CIDR0 + 12)
            return !write;
        return false;
    }
    if (off < 2 * VGIC_GICR_SGI_FRAME) { /* SGI frame */
        u32 o = off - VGIC_GICR_SGI_FRAME;

        if (o == VGIC_GICR_CTLR - VGIC_GICR_SGI_FRAME || o == VGIC_GICR_IGROUPR0 - VGIC_GICR_SGI_FRAME ||
            o == VGIC_GICR_ISENABLER0 - VGIC_GICR_SGI_FRAME ||
            o == VGIC_GICR_ICENABLER0 - VGIC_GICR_SGI_FRAME ||
            o == VGIC_GICR_ISPENDR0 - VGIC_GICR_SGI_FRAME || o == VGIC_GICR_ICPENDR0 - VGIC_GICR_SGI_FRAME ||
            o == VGIC_GICR_ICFGR0 - VGIC_GICR_SGI_FRAME || o == VGIC_GICR_ICFGR1 - VGIC_GICR_SGI_FRAME)
            return true;
        if (o == VGIC_GICR_ISACTIVER0 - VGIC_GICR_SGI_FRAME)
            return !write; /* active-state readback */
        if (o == VGIC_GICR_ICACTIVER0 - VGIC_GICR_SGI_FRAME)
            return write; /* write-only clear */
        if (o >= VGIC_GICR_IPRIORITYR0 - VGIC_GICR_SGI_FRAME &&
            o < VGIC_GICR_IPRIORITYR0 - VGIC_GICR_SGI_FRAME + 32)
            return true;
        if (off >= VGIC_GICR_SGI_PIDR4 && off <= VGIC_GICR_SGI_CIDR0 + 12)
            return !write;
        return false;
    }
    return false; /* beyond the redistributor: fail closed */
}

/* =================== the abort =================== */

static bool el2_vgic_window(u64 ipa, bool *gicr, u32 *off)
{
    if (ipa >= EL2_VGIC_GICD_BASE && ipa < EL2_VGIC_GICD_BASE + EL2_VGIC_GICD_SIZE) {
        *gicr = false;
        *off = ipa - EL2_VGIC_GICD_BASE;
        return true;
    }
    if (ipa >= EL2_VGIC_GICR_BASE && ipa < EL2_VGIC_GICR_BASE + el2_vgic_gicr_size()) {
        *gicr = true;
        *off = ipa - EL2_VGIC_GICR_BASE;
        return true;
    }
    return false;
}

/* Append one MMIO record (accepted or rejected) to the bounded ring; values, not just
 * offsets: reads record what was returned, writes what the guest wrote, rejections 0. */
static void vgic_mmio_rec(u32 off, u64 val, u64 elr, u8 size, bool read, bool rejected)
{
    struct el2_status *st = &el2_this_vcpu()->status;
    struct el2_vgic_mmio_rec *r = &st->vgic_mmio_ring[st->vgic_mmio_total & 7];

    r->off = off;
    r->val = val;
    r->elr = elr;
    r->size = size;
    r->read = read;
    r->rejected = rejected;
    st->vgic_mmio_total++;
}

/* The IPA of the stage-2 data abort of the frame: HPFAR when it is valid, else an AT S1E1R of FAR with PAR preserved. False when
 * the AT faulted (PAR.F): that stage-1 fault belongs to the guest. */
bool el2_abort_ipa(const struct el2_frame *f, u64 *ipa)
{
    u64 hpfar = mrs(HPFAR_EL2);

    if (hpfar)
        return el2_mmio_ipa(f->far, hpfar, 0, ipa);
    {
        u64 saved_par = mrs(PAR_EL1), par;

        asm volatile("at s1e1r, %0" : : "r"(f->far));
        sysop("isb");
        par = mrs(PAR_EL1);
        msr_sync(PAR_EL1, saved_par);
        return el2_mmio_ipa(f->far, 0, par, ipa);
    }
}

enum el2_vgic_abort_result el2_vgic_handle_dabort(struct el2_frame *f)
{
    struct el2_vcpu *v = el2_this_vcpu();
    struct el2_status *st = &v->status;
    struct el2_mmio_access acc;
    u64 ipa;
    bool gicr;
    u32 off, woff, fcpu = 0; /* woff is the window offset (what the status records show); for the GICR off becomes the offset in the frame of vCPU fcpu */

    if (!el2_mmio_decode(f->esr, &acc))
        return EL2_VGIC_NOT_MINE;
    if (!el2_abort_ipa(f, &ipa))
        return EL2_VGIC_GUEST_FAULT; /* the stage-1 fault belongs to the guest */
    if (!el2_vgic_window(ipa, &gicr, &off))
        return EL2_VGIC_NOT_MINE;
    woff = off;
    if (gicr && !vgic_gicr_frame(off, el2_vm.cpus, &fcpu, &off))
        return EL2_VGIC_NOT_MINE; /* unreachable: el2_vgic_window bounded it by the same count */
    if (!v->vg.ich_on)
        ich_enable();
    if (acc.size == 2 ||
        (acc.size != 4 && acc.size != 8 && acc.size != 1) ||
        !(gicr ? el2_vgic_gicr_known(off, acc.size, acc.write)
               : el2_vgic_gicd_known(off, acc.size, acc.write, vgic.cfg.spi_count))) {
        st->vgic_mmio_reject++;
        st->vgic_mmio_last = woff;
        vgic_mmio_rec(woff, 0, f->elr, acc.size, !acc.write, true);
        return EL2_VGIC_GUEST_FAULT;
    }
    st->vgic_mmio_last = woff;
    if (acc.write) {
        u64 val = acc.rt == 31 ? 0 : f->x[acc.rt];
        bool ok;

        VGIC_LOCK();
        if (acc.size == 1)
            ok = gicr ? vgic_gicr_ipriority_write8(&vgic, fcpu, off, (u8)val)
                      : vgic_gicd_ipriority_write8(&vgic, off, (u8)val);
        else
            ok = gicr ? (acc.size == 8 ? vgic_gicr_write64(&vgic, fcpu, off, val)
                                       : vgic_gicr_write32(&vgic, fcpu, off, (u32)val))
                      : (acc.size == 8 ? vgic_gicd_write64(&vgic, off, val)
                                       : vgic_gicd_write32(&vgic, off, (u32)val));
        if (ok)
            st->vgic_isenabler0 = vgic_gicr_read32(&vgic, v->idx, VGIC_GICR_ISENABLER0);
        VGIC_UNLOCK();

        if (ok)
            vgic_wake_after_write(v->idx, gicr, fcpu);
        if (!ok) { /* the classifier approved it: the model must accept; fail closed anyway */
            st->vgic_mmio_reject++;
            vgic_mmio_rec(woff, 0, f->elr, acc.size, false, true);
            return EL2_VGIC_GUEST_FAULT;
        }
        vgic_mmio_rec(woff, val, f->elr, acc.size, false, false);
        st->vgic_mmio_write++;
        if (!gicr)
            el2_vxhci_gicd_write(off, acc.size, val); /* after the model took it, VGIC_LOCK released: the hook takes g_vx_lock */
    } else {
        u64 val;

        VGIC_LOCK();
        if (acc.size == 1)
            val = gicr ? vgic_gicr_ipriority_read8(&vgic, fcpu, off)
                       : vgic_gicd_ipriority_read8(&vgic, off);
        else
            val = gicr ? (acc.size == 8 ? vgic_gicr_read64(&vgic, fcpu, off)
                                        : vgic_gicr_read32(&vgic, fcpu, off))
                       : (acc.size == 8 ? vgic_gicd_read64(&vgic, off)
                                        : vgic_gicd_read32(&vgic, off));
        VGIC_UNLOCK();

        vgic_mmio_rec(woff, val, f->elr, acc.size, true, false);
        if (acc.rt != 31)
            f->x[acc.rt] = el2_mmio_extend(val, acc.size, acc.sign_extend, acc.wide);
        st->vgic_mmio_read++;
    }
    f->elr = el2_resume_elr(f->esr, f->elr); /* one load/store emulated: advance past it only now */
    return EL2_VGIC_EMULATED;
}
