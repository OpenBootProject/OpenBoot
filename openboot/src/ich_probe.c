/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Main-core code, like el1_probe.c. The host tests link only the pure register model, the
 * formatter and the SMP verdict predicates; the EL2 harness and the row functions are below the
 * DBG_HOST line. */

#include "ich_probe.h"
#include <stdarg.h>
#include "arm_cpu_regs.h"
#include "dbg/dbg_util.h"
#include "el2_guest.h" /* EL2_RUN_ERR_BOUND/EL2_RUN_FAILED/ICH_PROBE_WFI_MARKER for the verdicts */

static u32 __attribute__((format(printf, 4, 5)))
put(char *buf, u32 max, u32 len, const char *fmt, ...)
{
    u32 left = max - len;
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = dbg_vsnprintf(buf + len, left, fmt, ap);
    va_end(ap);
    return len + ((u32)n < left ? (u32)n : left - 1);
}

u64 ich_probe_lr_pending(u32 intid, u8 priority, bool eoi)
{
    return ICH_LR_STATE_PENDING | ICH_LR_GROUP | (eoi ? ICH_LR_EOI : 0) |
           ((u64)priority << ICH_LR_PRIORITY_SHIFT) | intid;
}

u32 ich_probe_lr_state(u64 lr)
{
    return (u32)(lr >> ICH_LR_STATE_SHIFT);
}

u64 ich_probe_vmcr(u8 pmr)
{
    return ICH_VMCR_VENG1 | ((u64)pmr << ICH_VMCR_VPMR_SHIFT);
}

u32 ich_probe_vmcr_vpmr(u64 vmcr)
{
    return (u32)FIELD_GET(ICH_VMCR_VPMR, vmcr);
}

u64 ich_probe_initial_vmcr(void)
{
    return ich_probe_vmcr(0xf0);
}

bool ich_probe_sgi1r(u64 mpidr, u32 intid, u64 *out)
{
    u64 aff0 = mpidr & MASK(8), aff1 = (mpidr >> 8) & MASK(8), aff2 = (mpidr >> 16) & MASK(8),
        aff3 = (mpidr >> 32) & MASK(8);

    if (intid > 15 || aff0 > 15 || aff3 != 0)
        return false;
    *out = FIELD_PREP(ICC_SGI1R_AFF3, aff3) | FIELD_PREP(ICC_SGI1R_AFF2, aff2) |
           FIELD_PREP(ICC_SGI1R_AFF1, aff1) | FIELD_PREP(ICC_SGI1R_INTID, intid) | BIT(aff0);
    return true;
}

#define ROW_NAME(fn, name) name,
const char *const ich_probe_rows[ICH_PROBE_NROWS] = {ICH_PROBE_ROWS(ROW_NAME)};

u32 ich_probe_format(char *buf, u32 max, const struct ich_probe_row *rows, u32 n)
{
    static const char *const result[] = {"OK", "FAIL", "UNDEF"};
    u32 len = 0;

    if (max)
        buf[0] = 0;
    for (u32 i = 0; i < n && len + 1 < max; i++) {
        len = put(buf, max, len, "%s%s %s", i ? "\n" : "", rows[i].name, result[rows[i].result]);
        if (rows[i].detail[0])
            len = put(buf, max, len, " %s", rows[i].detail);
    }
    return len;
}

bool ich_probe_bound_ok(const struct ich_probe_seen *s)
{
    return s->ret == EL2_RUN_ERR_BOUND && s->cnthp == 1 && s->ipi == 0 && !s->maint && !s->other;
}

bool ich_probe_doorbell_ok(bool ready, const struct ich_probe_seen *s)
{
    return ready && !EL2_RUN_FAILED(s->ret) && s->ret == ICH_PROBE_WFI_MARKER && s->ipi == 1 &&
           !s->maint && !s->cntp && !s->cntv && !s->other;
}

int ich_probe_smp_pick(int request, int boot, const struct ich_probe_smp_cpu *cpus, u32 n, char *why, u32 why_max)
{
    if (request >= 0) {
        const struct ich_probe_smp_cpu *c = (u32)request < n ? &cpus[request] : NULL;
        const char *reason = !c || !c->valid ? "does not exist"
                             : request == boot ? "is the main core"
                             : c->held         ? "is held (debug or service core)"
                             : !c->alive       ? "is not alive"
                                               : NULL;

        if (!reason)
            return request;
        put(why, why_max, 0, "cpu%d %s", request, reason);
        return -1;
    }
    for (u32 i = 0; i < n; i++)
        if ((int)i != boot && cpus[i].valid && !cpus[i].held && cpus[i].alive)
            return (int)i;
    put(why, why_max, 0, "no alive valid non-boot non-held CPU");
    return -1;
}

u32 ich_probe_smp_refusal(char *buf, u32 max, const char *why)
{
    const struct ich_probe_row rows[2] = {
        {.name = "ich-ipi-bound", .result = EL1PROBE_UNDEF},
        {.name = "ich-ipi-doorbell", .result = EL1PROBE_UNDEF},
    };
    struct ich_probe_row t[2];

    for (u32 i = 0; i < 2; i++) {
        t[i] = rows[i];
        put(t[i].detail, sizeof t[i].detail, 0, "%s", why);
    }
    return ich_probe_format(buf, max, t, 2);
}

u32 ich_probe_smp_tail(char *buf, u32 max, u32 len, u64 splits, u64 retry, u64 vsplits, u64 ipa, u64 esr)
{
    len = put(buf, max, len, " splits=%lu retry=%lu", splits, retry);
    return put(buf, max, len, " vsplits=%lu ipa=0x%lx esr=0x%lx", vsplits, ipa, esr);
}

#ifdef DBG_HOST
int ich_probe_run(char *out, u32 max)
{
    (void)out;
    (void)max;
    return -1; /* the EL2 harness is not linked on the host */
}

int ich_probe_smp(int cpu, char *out, u32 max)
{
    (void)cpu;
    (void)out;
    (void)max;
    return -1; /* no EL2 harness and no SMP on the host */
}
#else

#include "cpu_regs.h"
#include "el2_vcpu.h"
#include "dbg/dbg_sysregs.h"
#include "el1_probe.h"
#include "ich_probe_hw.h"
#include "input_core.h"
#include "memory.h"
#include "smp.h"
#include "utils.h"

/* XNU treats bit 1 of IPI_SR_EL1 as a second IPI class; the doorbell contract drains both
 * implemented bits, never an unknown FIQ source (spec 6.4). */
#define IPI_SR_PENDING2 BIT(1)
#define IPI_SR_IMPLEMENTED (IPI_SR_PENDING | IPI_SR_PENDING2)

/* The EL12 aliases: under E2H the plain ICC_EL1 names reach the EL2 copy from EL2, so the host's
 * EL1 state goes through these, the same way el2_guest_load_el1 writes the guest's. */
#define SYS_ICC_SRE_EL12     sys_reg(3, 4, 12, 12, 5)
#define SYS_ICC_IGRPEN1_EL12 sys_reg(3, 4, 12, 12, 7)
/* s3_1_c15_c0_5: XNU's sleh_fiq reads bit 2 as the timer/PMI FIQ class (spec 7 item 8). */
#define SYS_APL_FIQ_CLASS    sys_reg(3, 1, 15, 0, 5)

#define ICH_BOUND_MS 10         /* a row never runs longer, like el1probe */
#define ICH_READY_ACQUIRE_MS 100 /* the doorbell's ready wait, then the IPI is not sent */

/* What the host had before a row ran; ich_probe_hw_run puts it back on every exit. */
static struct {
    u64 hcr, vmcr, ap0r0, ap1r0, lr[8], sre, ig;
} host_ich;

/* The running row, what ich_probe_hw_fiq works on. hw.seen != NULL says a row owns el2_state. */
static struct {
    struct ich_probe_seen *seen;
    u64 deadline;
    volatile u32 *ready;
    bool timer_fiq;
} hw;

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

static u64 ms_ticks(u64 ms)
{
    return mrs(CNTFRQ_EL0) * ms / 1000;
}

static u64 rd_fiq_class(void)
{
    return mrs(SYS_APL_FIQ_CLASS);
}

/*
 * The row's FIQ handler, in the spec's dispatch order (6.4): IPI status, then ICH_MISR when the
 * virtual interface is enabled (an EOI cause is folded by dropping LR0, nothing to resample in a
 * probe), then the guest CNTP/CNTV timers, then the CNTHP bound. Only the identified source is
 * acknowledged or masked; anything else is counted, never silently dropped. Past the bound the row
 * returns EL2_RUN_ERR_BOUND.
 */
void ich_probe_hw_fiq(void)
{
    struct ich_probe_seen *s = hw.seen;
    u64 now = mrs(CNTPCT_EL0);
    u64 p = mrs(CNTP_CTL_EL02), v = mrs(CNTV_CTL_EL02), ipi;
    bool hp, known = false;

    if (!s)
        return;
    hp = el2_timer_firing(mrs(SYS_CNTHP_CTL_EL2));
    ipi = mrs(SYS_IMP_APL_IPI_SR_EL1);
    if (ipi & IPI_SR_IMPLEMENTED) {
        s->ipi++;
        msr(SYS_IMP_APL_IPI_SR_EL1, ipi & IPI_SR_IMPLEMENTED); /* both classes, raw */
        known = true;
    }
    if ((mrs(SYS_ICH_HCR_EL2) & ICH_HCR_EN) && mrs(SYS_ICH_MISR_EL2)) {
        s->maint++;
        if (mrs(SYS_ICH_MISR_EL2) & ICH_MISR_EOI) {
            ich_lr_wr(0, 0);
            sysop("isb");
        }
        if (mrs(SYS_ICH_MISR_EL2))
            el2_guest_return(EL2_RUN_ERR_BOUND); /* not cleared: never re-enter a live line */
        known = true;
    }
    if (el2_timer_firing(p)) {
        s->cntp++;
        msr(CNTP_CTL_EL02, (p & ~CNTx_CTL_ENABLE) | CNTx_CTL_IMASK);
        hw.timer_fiq = true;
        known = true;
    }
    if (el2_timer_firing(v)) {
        s->cntv++;
        msr(CNTV_CTL_EL02, (v & ~CNTx_CTL_ENABLE) | CNTx_CTL_IMASK);
        hw.timer_fiq = true;
        known = true;
    }
    if (hp)
        s->cnthp++;
    else if (!known)
        s->other++;
    if (hp || now >= hw.deadline)
        el2_guest_return(EL2_RUN_ERR_BOUND);
}

/* The IRQ twin of ich_probe_hw_fiq, for the maintenance delivery of this core (see the header). */
void ich_probe_hw_irq(void)
{
    struct ich_probe_seen *s = hw.seen;
    u64 misr;

    if (!s)
        return;
    if (!(mrs(SYS_ICH_HCR_EL2) & ICH_HCR_EN) || !(misr = mrs(SYS_ICH_MISR_EL2))) {
        s->other++; /* unidentified: counted, and the row ends rather than spinning on it */
        el2_guest_return(EL2_RUN_ERR_BOUND);
    }
    s->maint++;
    if (misr & ICH_MISR_EOI) {
        ich_lr_wr(0, 0);
        sysop("isb");
    }
    if (mrs(SYS_ICH_MISR_EL2))
        el2_guest_return(EL2_RUN_ERR_BOUND); /* the fold did not clear the line */
}

/* Plan (SMP): the ready HVC target, published while the guest runs. */
void ich_probe_hw_ready(void)
{
    sysop("dmb ish");
    if (hw.ready)
        __atomic_store_n(hw.ready, 1, __ATOMIC_RELEASE);
}

void ich_probe_hw_run(const struct ich_probe_run *run, struct ich_probe_seen *seen)
{
    struct el2_guest_policy policy = {
        .midr = mrs(MIDR_EL1),
        .mpidr = mrs(MPIDR_EL1),
        .cptr_now = mrs(CPTR_EL2),
    };
    struct el2_guest_regs r;
    struct el1_entry_regs e;
    u64 daif = mrs(DAIF), now, ret;

    if (hw.seen) { /* non-reentrant: the rows and el1probe run serialized on the main core */
        *seen = (struct ich_probe_seen){.ret = EL2_RUN_ERR_UNEXPECTED};
        return;
    }
    host_ich.hcr = mrs(SYS_ICH_HCR_EL2);
    host_ich.vmcr = mrs(SYS_ICH_VMCR_EL2);
    host_ich.ap0r0 = mrs(SYS_ICH_AP0R0_EL2);
    host_ich.ap1r0 = mrs(SYS_ICH_AP1R0_EL2);
    for (u32 i = 0; i < 8; i++)
        host_ich.lr[i] = ich_lr_rd(i);
    host_ich.sre = mrs(SYS_ICC_SRE_EL12);
    host_ich.ig = mrs(SYS_ICC_IGRPEN1_EL12);

    *seen = (struct ich_probe_seen){0};
    msr(DAIF, 0xf << 6);

    /* the normal selftest guest (el1_probe's load_guest): the stubs fetch with the MMU off */
    el2_guest_regs_for(&policy, &r);
    r.hcr &= ~HCR_TWI; /* the smp rows measure the native WFI wake of the doorbell */
    r.vm_tmr_fiq_ena = run->vm_tmr;
    el1_entry_regs_for((u64)run->stub, run->x0, 0, (u64)_el1_vectors_start, &e);
    dc_cvac_range(el2_selftest_stub, el1_stubs_end - el2_selftest_stub);
    dc_cvac_range(_el1_vectors_start, EL1_VECTORS_SIZE);
    sysop("dsb sy");
    el2_guest_prepare(&r, &e);

    /* The virtual interface around the guest, in our probe order — validated by the rows
     * below, not borrowed from XNU: everything clear, VMCR before En, LR0 after En so a Pending
     * latch is never missed. (XNU's own order is HCR first, then AP0R0/AP1R0/LR0-7, VMCR last;
     * M2 must switch to that order, see uefi/notes/vgic.md §7.) */
    for (u32 i = 0; i < 8; i++)
        ich_lr_wr(i, 0);
    msr(SYS_ICH_AP0R0_EL2, 0);
    msr(SYS_ICH_AP1R0_EL2, 0);
    msr(SYS_ICH_VMCR_EL2, ich_probe_initial_vmcr());
    msr(SYS_ICC_SRE_EL12, host_ich.sre | ICC_SRE_SRE);
    msr(SYS_ICC_IGRPEN1_EL12, ICC_IGRPEN1_EN);
    msr(SYS_ICH_HCR_EL2, run->ich_hcr);
    sysop("isb");
    seen->lr0_pre = run->lr0;
    ich_lr_wr(0, run->lr0);
    sysop("isb");

    now = mrs(CNTPCT_EL0);
    hw.seen = seen;
    hw.deadline = now + ms_ticks(ICH_BOUND_MS);
    hw.ready = run->ready;
    hw.timer_fiq = false;
    msr(SYS_CNTHP_CVAL_EL2, hw.deadline);
    msr(SYS_CNTHP_CTL_EL2, CNTx_CTL_ENABLE);
    el1_probe_set_fiq_handler(ich_probe_hw_fiq);
    el1_probe_set_irq_handler(ich_probe_hw_irq);
    ret = el2_guest_run();

    /* raw state while En is still on (the fold of spec 6.3), then everything back */
    seen->ret = ret;
    seen->esr = el2_state.status.last_esr;
    seen->elr = el2_state.status.last_elr;
    seen->lr0_post = ich_lr_rd(0);
    seen->hcr = mrs(SYS_ICH_HCR_EL2);
    seen->misr = mrs(SYS_ICH_MISR_EL2);
    seen->elrsr = mrs(SYS_ICH_ELRSR_EL2);
    seen->vmcr = mrs(SYS_ICH_VMCR_EL2);
    seen->ipi_sr = mrs(SYS_IMP_APL_IPI_SR_EL1);

    el1_probe_set_fiq_handler(NULL);
    el1_probe_set_irq_handler(NULL);
    hw.seen = NULL;
    hw.ready = NULL;
    if (hw.timer_fiq) /* after a timer FIQ, in the host context where the guard works */
        seen->fiq_class_ok = dbg_sysreg_read_guarded(rd_fiq_class, &seen->fiq_class);

    /* the guest's timers off before el2_guest_restore_host takes VM_TMR_FIQ_ENA_EL2 to 0 */
    msr(CNTP_CTL_EL0, 0);
    msr(CNTP_CTL_EL02, CNTx_CTL_IMASK);
    msr(CNTV_CTL_EL02, CNTx_CTL_IMASK);
    msr(SYS_CNTHP_CTL_EL2, 0);

    msr(SYS_ICH_HCR_EL2, host_ich.hcr & ~ICH_HCR_EN);
    for (u32 i = 0; i < 8; i++)
        ich_lr_wr(i, host_ich.lr[i]);
    msr(SYS_ICH_AP0R0_EL2, host_ich.ap0r0);
    msr(SYS_ICH_AP1R0_EL2, host_ich.ap1r0);
    msr(SYS_ICH_VMCR_EL2, host_ich.vmcr); /* VMCR after the AP/LRs: our restore order (XNU exits the same way, En already dropped above) */
    msr(SYS_ICH_HCR_EL2, host_ich.hcr);
    msr(SYS_ICC_SRE_EL12, host_ich.sre);
    msr(SYS_ICC_IGRPEN1_EL12, host_ich.ig);
    sysop("isb");
    el2_guest_restore_host();
    msr(DAIF, daif);
}

static bool ran(u64 ret)
{
    return !EL2_RUN_FAILED(ret);
}

static void run_row(struct ich_probe_seen *s, const char *stub, u64 x0, u64 hcr, u64 lr0, u64 vm_tmr)
{
    struct ich_probe_run run = {
        .stub = stub, .x0 = x0, .ich_hcr = hcr, .lr0 = lr0, .vm_tmr = vm_tmr,
    };

    ich_probe_hw_run(&run, s);
}

/* A run that did not come back through hvc #0xE1, in el1probe's shape: UNDEF where the EL1 vector
 * reported the guest's own unknown-instruction ESR, the bound named, the raw syndrome either way. */
static void report_failed(struct ich_probe_row *row, const struct ich_probe_seen *s)
{
    if (s->ret == EL2_RUN_ERR_BOUND) {
        row->result = EL1PROBE_FAIL;
        put(row->detail, sizeof row->detail, 0, "past the %d ms bound, esr=0x%lx cntp=%u cntv=%u "
                                                  "cnthp=%u maint=%u ipi=%u other=%u",
            ICH_BOUND_MS, s->esr, s->cntp, s->cntv, s->cnthp, s->maint, s->ipi, s->other);
        return;
    }
    if (EL2_RUN_FAILED(s->ret) && (s->ret & 0xff) <= 0x0f) {
        row->result = EL1PROBE_FAIL;
        put(row->detail, sizeof row->detail, 0, "EL1 vec=%lu esr=0x%lx lr_post=0x%lx", s->ret & 0xff,
            s->esr, s->lr0_post);
        return;
    }
    row->result = FIELD_GET(ESR_EC, s->esr) == ESR_EC_UNKNOWN ? EL1PROBE_UNDEF : EL1PROBE_FAIL;
    put(row->detail, sizeof row->detail, 0, "esr=0x%lx elr=0x%lx ret=0x%lx", s->esr, s->elr, s->ret);
}

static bool iss_is(const struct el2_sysreg_iss *iss, u8 crn, u8 crm, u8 op2, bool read)
{
    return iss->op0 == 3 && iss->op1 == 0 && iss->crn == crn && iss->crm == crm && iss->op2 == op2 &&
           iss->read == read;
}

/* XNU's mask plus En: what the 5.2 fallback keeps trapped while the interface is on. */
#define ICH_HCR_0X3C01 (ICH_HCR_TC | ICH_HCR_TALL0 | ICH_HCR_TALL1 | ICH_HCR_TSEI | ICH_HCR_EN)

/* Row 1: ICH_HCR_EL2 takes 0x3c01 and gives it back; TDIR is exercised on its own. The LRs are
 * cleared around the En=1 write, the same discipline as the harness, and restored after. */
static void ich_hcr_rw(struct ich_probe_row *row)
{
    u64 saved = mrs(SYS_ICH_HCR_EL2), lr[8], rw, tdir;

    for (u32 i = 0; i < 8; i++)
        lr[i] = ich_lr_rd(i);
    for (u32 i = 0; i < 8; i++)
        ich_lr_wr(i, 0);
    msr(SYS_ICH_HCR_EL2, ICH_HCR_0X3C01);
    rw = mrs(SYS_ICH_HCR_EL2);
    msr(SYS_ICH_HCR_EL2, ICH_HCR_TDIR);
    tdir = mrs(SYS_ICH_HCR_EL2);
    msr(SYS_ICH_HCR_EL2, saved);
    for (u32 i = 0; i < 8; i++)
        ich_lr_wr(i, lr[i]);
    row->result = rw == ICH_HCR_0X3C01 ? EL1PROBE_OK : EL1PROBE_FAIL;
    put(row->detail, sizeof row->detail, 0, "hcr=0x%lx tdir=0x%lx", rw, tdir);
}

/* Row 2: one pending Group-1 LR, EL1 reads ICC_IAR1: no EL2 trap, INTID 30, Pending to Active.
 * The stub reads IAR1 with interrupts masked first: an eligible virtual interrupt that the M5
 * delivers as an EL1 exception (measured: vec=5 in run 6) would otherwise preempt the read; the
 * daifclr #3 after the read is the delivery experiment for what the IAR did not acknowledge. The
 * installed VMCR and its VPMR are printed so a masked-by-configuration result cannot masquerade as
 * hardware behavior again. */
static void ich_lr_iar(struct ich_probe_row *row)
{
    struct ich_probe_seen s;

    run_row(&s, el1_stub_ich_iar, 0, ICH_HCR_EN, ich_probe_lr_pending(30, 0x80, false), 0);
    if (!ran(s.ret)) {
        report_failed(row, &s);
        return;
    }
    row->result = s.ret == 30 && ich_probe_lr_state(s.lr0_post) == 2 ? EL1PROBE_OK : EL1PROBE_FAIL;
    put(row->detail, sizeof row->detail, 0,
        "iar=%lu lr_pre=0x%lx lr_post=0x%lx elrsr=0x%lx vmcr=0x%lx vpmr=0x%x", s.ret, s.lr0_pre,
        s.lr0_post, s.elrsr, s.vmcr, ich_probe_vmcr_vpmr(s.vmcr));
}

/*
 * Row 3: IAR then ICC_EOIR1 of the same INTID. IAR=30 is the requirement; the EOI evidence (the LR
 * transition, HCR.EOIcount, MISR.EOI and any maintenance FIQs) is printed raw either way: absence
 * alone is not a FAIL here and never selects the 5.1 route (spec 7, 12.3).
 */
static void ich_eoi_maint(struct ich_probe_row *row)
{
    struct ich_probe_seen s;
    u32 eoi_count;

    run_row(&s, el1_stub_ich_eoi, 0, ICH_HCR_EN, ich_probe_lr_pending(30, 0x80, true), 0);
    if (!ran(s.ret)) {
        report_failed(row, &s);
        return;
    }
    eoi_count = (u32)((s.hcr & ICH_HCR_EOICOUNT) >> ICH_HCR_EOICOUNT_SHIFT);
    row->result = s.ret == 30 ? EL1PROBE_OK : EL1PROBE_FAIL;
    put(row->detail, sizeof row->detail, 0,
        "maint=%u misr=0x%lx eoi=%u lr_pre=0x%lx lr_post=0x%lx hcr=0x%lx vmcr=0x%lx vpmr=0x%x",
        s.maint, s.misr, eoi_count, s.lr0_pre, s.lr0_post, s.hcr, s.vmcr,
        ich_probe_vmcr_vpmr(s.vmcr));
}

/* Row 4: EL1 writes ICC_PMR=0xf0, reads it back, and ICH_VMCR_EL2.VPMR follows. */
static void ich_pmr_vmcr(struct ich_probe_row *row)
{
    struct ich_probe_seen s;
    u32 vpmr;

    run_row(&s, el1_stub_ich_pmr, 0, ICH_HCR_EN, ich_probe_lr_pending(30, 0x80, false), 0);
    if (!ran(s.ret)) {
        report_failed(row, &s);
        return;
    }
    vpmr = ich_probe_vmcr_vpmr(s.vmcr);
    row->result = s.ret == 0xf0 && vpmr == 0xf0 ? EL1PROBE_OK : EL1PROBE_FAIL;
    put(row->detail, sizeof row->detail, 0, "pmr=0x%lx vpmr=0x%x", s.ret, vpmr);
}

/*
 * Row 5: a self-targeted ICC_SGI1R from EL1. With the guest HCR_EL2.IMO=1 the write must trap to
 * EL2 with EC 0x18; the raw ESR and LR state are the record. No cross-CPU delivery is inferred.
 */
static void ich_sgi_self(struct ich_probe_row *row)
{
    struct ich_probe_seen s;
    struct el2_sysreg_iss iss;
    u64 sgi = 0;

    ich_probe_sgi1r(mrs(MPIDR_EL1), 1, &sgi);
    run_row(&s, el1_stub_ich_sgi, sgi, 0, 0, 0);
    if (ran(s.ret)) {
        row->result = EL1PROBE_FAIL;
        put(row->detail, sizeof row->detail, 0, "no trap, x0=0x%lx", s.ret);
        return;
    }
    if (s.ret != EL2_RUN_ERR_UNEXPECTED || !el2_iss_decode_sysreg(s.esr, &iss) ||
        !iss_is(&iss, 12, 11, 5, false)) {
        report_failed(row, &s);
        return;
    }
    row->result = EL1PROBE_OK;
    put(row->detail, sizeof row->detail, 0, "esr=0x%lx lr=0x%lx", s.esr, s.lr0_post);
}

/*
 * Row 6: the 5.2 model working — HCR 0x3c01, a pending LR, and EL1's ICC_IAR1 read traps with
 * EC 0x18 and the exact ICC_IAR1 ISS while the interrupt stays Pending. The stub reads IAR1
 * directly: under TC the ICC_SRE/IGRPEN1 writes of the other stubs would trap first (measured on
 * the M5), and the harness has already enabled SRE and IGRPEN1 through the EL12 aliases.
 */
static void ich_tall1_iar(struct ich_probe_row *row)
{
    struct ich_probe_seen s;
    struct el2_sysreg_iss iss;

    run_row(&s, el1_stub_ich_tall1, 0, ICH_HCR_0X3C01, ich_probe_lr_pending(30, 0x80, false), 0);
    if (ran(s.ret)) {
        row->result = EL1PROBE_FAIL;
        put(row->detail, sizeof row->detail, 0, "no trap, iar=%lu", s.ret);
        return;
    }
    if (s.ret != EL2_RUN_ERR_UNEXPECTED || !el2_iss_decode_sysreg(s.esr, &iss) ||
        !iss_is(&iss, 12, 12, 0, true)) {
        report_failed(row, &s);
        return;
    }
    row->result = ich_probe_lr_state(s.lr0_post) == 1 ? EL1PROBE_OK : EL1PROBE_FAIL;
    put(row->detail, sizeof row->detail, 0, "ec=0x18 iss=0x%lx esr=0x%lx lr_post=0x%lx",
        s.esr & ESR_ISS, s.esr, s.lr0_post);
}

/*
 * Row 7: EL1's physical timer reaches EL2 as a FIQ through VM_TMR_FIQ_ENA_EL2 bit 1 (PPI 30's
 * source). The class register and every source count are printed; a class-register UNDEF is raw
 * evidence and no substitute for the CNTP count.
 */
static void ich_cntp_fiq(struct ich_probe_row *row)
{
    struct ich_probe_seen s;

    run_row(&s, el1_stub_ich_cntp, ms_ticks(2), 0, 0, VM_TMR_FIQ_ENA_ENA_P);
    if (!ran(s.ret)) {
        report_failed(row, &s);
        return;
    }
    row->result = s.cntp ? EL1PROBE_OK : EL1PROBE_FAIL;
    put(row->detail, sizeof row->detail, 0,
        "class_ok=%u class=0x%lx cntp=%u cntv=%u cnthp=%u maint=%u ipi=%u other=%u", s.fiq_class_ok,
        s.fiq_class, s.cntp, s.cntv, s.cnthp, s.maint, s.ipi, s.other);
}

#define ROW_FN(fn, name) fn,
static void (*const row_fns[ICH_PROBE_NROWS])(struct ich_probe_row *) = {ICH_PROBE_ROWS(ROW_FN)};

int ich_probe_run(char *out, u32 max)
{
    struct ich_probe_row rows[ICH_PROBE_NROWS];
    int rc = 0;

    for (u32 i = 0; i < ICH_PROBE_NROWS; i++) {
        rows[i] = (struct ich_probe_row){.name = ich_probe_rows[i]};
        /* a progress line per row: a hang leaves the guilty row in the console */
        printf("ichprobe: %s\n", rows[i].name);
        row_fns[i](&rows[i]);
        if (rows[i].result == EL1PROBE_FAIL)
            rc = -1;
    }
    ich_probe_format(out, max, rows, ICH_PROBE_NROWS);
    return rc;
}

/* =================== the two-core fast-IPI rows ("monitor ichprobe smp") =================== */

/*
 * The handoff between the main core and the secondary, one row at a time. The serialization is
 * what makes the single global el2_state safe: the main core waits in smp_wait, never in a guest,
 * while the secondary owns the harness and publishes ready/seen/class here.
 */
static struct {
    volatile u32 ready;
    bool ready_seen;
    struct ich_probe_seen seen;
    u64 class;
    bool class_ok;
    u64 hpfar; /* the last stage-2 abort's table address, raw evidence when a row fetch-faults */
    u64 splits, retry; /* the VM's stage-2 splits and translation-fault retries at the end of the row */
    u64 vsplits, split_ipa, split_esr; /* the target vCPU's own splits and the IPA and ESR of the last one */
} smp_row;

/* The secondary side (smp_call4): the WFI guest with the ready pointer under the harness of
 * ich_probe_hw.h; the ICH stays off so the row isolates the fast-IPI doorbell. The FIQ-class
 * register of this core is read here, after the run, as raw evidence. */
static void ich_probe_smp_guest(u64 a0, u64 a1, u64 a2, u64 a3)
{
    struct ich_probe_run run = {
        .stub = el1_stub_ich_wfi,
        .ich_hcr = 0,
        .lr0 = 0,
        .vm_tmr = 0,
        .ready = &smp_row.ready,
    };

    UNUSED(a0);
    UNUSED(a1);
    UNUSED(a2);
    UNUSED(a3);
    ich_probe_hw_run(&run, &smp_row.seen);
    smp_row.class_ok = dbg_sysreg_read_guarded(rd_fiq_class, &smp_row.class);
    smp_row.hpfar = mrs(HPFAR_EL2); /* not part of the harness save/restore: the row's own abort */
    smp_row.splits = el2_state.status.s2_splits;
    smp_row.retry = el2_state.status.s2_split_retry;
    smp_row.vsplits = el2_state.vsplits;
    smp_row.split_ipa = el2_state.split_ipa;
    smp_row.split_esr = el2_state.split_esr;
}

/* The target among the cores as the SMP layer knows them: the debug core and the input service core are held. */
static int ich_probe_smp_target(int request, char *why, u32 why_max)
{
    struct ich_probe_smp_cpu cpus[MAX_CPUS];
    int service = input_core_cpu();

    for (int i = 0; i < MAX_CPUS; i++)
        cpus[i] = (struct ich_probe_smp_cpu){
            .valid = smp_cpu_valid(i),
            .held = smp_cpu_reserved(i) || i == service,
            .alive = smp_is_alive(i),
        };
    return ich_probe_smp_pick(request, boot_cpu_idx, cpus, MAX_CPUS, why, why_max);
}

static void ich_probe_smp_report(struct ich_probe_row *row)
{
    const struct ich_probe_seen *s = &smp_row.seen;

    u32 len = put(row->detail, sizeof row->detail, 0,
                  "ret=0x%lx esr=0x%lx elr=0x%lx hpfar=0x%lx ipi_sr=0x%lx misr=0x%lx class_ok=%u "
                  "class=0x%lx ready=%u cntp=%u cntv=%u cnthp=%u maint=%u ipi=%u other=%u",
                  s->ret, s->esr, s->elr, smp_row.hpfar, s->ipi_sr, s->misr, smp_row.class_ok, smp_row.class,
                  smp_row.ready_seen, s->cntp, s->cntv, s->cnthp, s->maint, s->ipi, s->other);

    ich_probe_smp_tail(row->detail, sizeof row->detail, len, smp_row.splits, smp_row.retry, smp_row.vsplits,
                       smp_row.split_ipa, smp_row.split_esr);
}

/*
 * One row on the secondary. The main core starts the remote WFI guest, then — for the doorbell
 * only — waits for the ready the guest published from inside (hvc #0xE4, before its WFI) and sends
 * the doorbell exactly once. The ready wait is bounded: on a timeout the IPI is not sent and the
 * row reports it, so a stalled guest can never deadlock the main core. The harness's own CNTHP
 * bound terminates the guest either way, and smp_wait re-serializes the two cores.
 */
static void ich_probe_smp_remote(struct ich_probe_row *row, int target, bool doorbell)
{
    smp_row.ready = 0;
    smp_row.ready_seen = false;
    sysop("dsb sy");
    smp_call4(target, ich_probe_smp_guest, 0, 0, 0, 0);
    if (doorbell) {
        u64 deadline = mrs(CNTPCT_EL0) + ms_ticks(ICH_READY_ACQUIRE_MS);

        while (!__atomic_load_n(&smp_row.ready, __ATOMIC_ACQUIRE)) {
            if (mrs(CNTPCT_EL0) >= deadline)
                break;
            sysop("dmb sy");
        }
        smp_row.ready_seen = __atomic_load_n(&smp_row.ready, __ATOMIC_ACQUIRE) != 0;
        if (smp_row.ready_seen)
            smp_send_ipi(target);
    }
    smp_wait(target);

    if (!doorbell) {
        /* no IPI was sent: the WFI guest must terminate at the CNTHP bound rather than hang,
         * with the bound the only source */
        row->result = ich_probe_bound_ok(&smp_row.seen) ? EL1PROBE_OK : EL1PROBE_FAIL;
    } else {
        /* the doorbell must have resumed the WFI guest: the return marker is the forward
         * progress, exactly one acknowledged IPI behind it, no other source */
        row->result = ich_probe_doorbell_ok(smp_row.ready_seen, &smp_row.seen) ? EL1PROBE_OK
                                                                              : EL1PROBE_FAIL;
    }
    ich_probe_smp_report(row);
}

int ich_probe_smp(int cpu, char *out, u32 max)
{
    static const char *const names[2] = {"ich-ipi-bound", "ich-ipi-doorbell"};
    struct ich_probe_row rows[2];
    char why[96];
    int target, rc = 0;

    for (u32 i = 0; i < 2; i++)
        rows[i] = (struct ich_probe_row){.name = names[i]};

    target = ich_probe_smp_target(cpu, why, sizeof why);
    if (target < 0) {
        ich_probe_smp_refusal(out, max, why);
        return -1;
    }

    printf("ichprobe: ich-ipi-bound on cpu%d\n", target);
    ich_probe_smp_remote(&rows[0], target, false);
    printf("ichprobe: ich-ipi-doorbell on cpu%d\n", target);
    ich_probe_smp_remote(&rows[1], target, true);
    for (u32 i = 0; i < 2; i++)
        if (rows[i].result == EL1PROBE_FAIL)
            rc = -1;
    ich_probe_format(out, max, rows, 2);
    return rc;
}

#endif
