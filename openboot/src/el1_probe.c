/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Main-core code, like dbg_sysregs.c. The host tests link only the formatter and the row table. */

#include "el1_probe.h"
#include <stdarg.h>
#include "dbg/dbg_util.h"
#ifndef DBG_HOST
#include "arm_cpu_regs.h"
#include "cpu_regs.h"
#include "dbg/dbg_sysregs.h"
#include "el2_guest.h"
#include "el2_vcpu.h"
#include "memory.h"
#include "utils.h"
#endif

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

#define ROW_NAME(fn, name) name,
const char *const el1_probe_rows[EL1_PROBE_NROWS] = {EL1_PROBE_ROWS(ROW_NAME)};

u32 el1_probe_nrun(bool reset)
{
    return reset ? EL1_PROBE_NROWS : EL1_PROBE_NROWS - 1;
}

u32 el1_probe_format(char *buf, u32 max, const struct el1_probe_row *rows, u32 n)
{
    static const char *const result[] = {"OK", "FAIL", "UNDEF"};
    u32 len = 0;

    buf[0] = 0;
    for (u32 i = 0; i < n && len + 1 < max; i++) {
        len = put(buf, max, len, "%s%s %s", i ? "\n" : "", rows[i].name, result[rows[i].result]);
        if (rows[i].detail[0])
            len = put(buf, max, len, " %s", rows[i].detail);
    }
    return len;
}

static u32 put_value(char *buf, u32 max, u32 len, const char *name, bool ok, u64 v)
{
    return ok ? put(buf, max, len, "%s=0x%lx", name, v) : put(buf, max, len, "%s=UNDEF", name);
}

void el1_probe_sprr_row(struct el1_probe_row *row, bool entry_ok, u64 entry, bool now_ok, u64 now)
{
    u32 len;

    if (!entry_ok && !now_ok) {
        row->result = EL1PROBE_UNDEF;
        return;
    }
    len = put_value(row->detail, sizeof row->detail, 0, "entry", entry_ok, entry);
    put_value(row->detail, sizeof row->detail, len, " now", now_ok, now);
}

void el1_probe_sprr_guest_row(struct el1_probe_row *row, bool before_ok, u64 before, bool after_ok,
                              u64 after, bool el1_ok, u64 el1)
{
    u32 len;

    row->result = el1_ok ? EL1PROBE_OK : EL1PROBE_UNDEF;
    len = put_value(row->detail, sizeof row->detail, 0, "before", before_ok, before);
    len = put_value(row->detail, sizeof row->detail, len, " after", after_ok, after);
    put_value(row->detail, sizeof row->detail, len, " el1", el1_ok, el1);
}

void el1_probe_hacr_map(struct el1_hacr_map *m, bool (*access)(u64 w, u64 *back))
{
    u64 v;

    *m = (struct el1_hacr_map){0};
    for (u32 n = 0; n < 64; n++) {
        u64 bit = 1ULL << n;

        if (!access(bit, &v)) {
            m->undef |= bit;
            continue;
        }
        m->sticky |= v & bit;
        m->stray |= v & ~bit;
    }
    m->ones_ok = access(~0ULL, &m->ones);
    m->sptm41f_ok = access(EL1_HACR_SPTM_41F, &m->sptm41f);
    m->sptm61f_ok = access(EL1_HACR_SPTM_61F, &m->sptm61f);
}

u32 el1_probe_hacr_format_map(char *buf, u32 max, u32 len, const char *ctx,
                              const struct el1_hacr_map *m)
{
    len = put(buf, max, len, "%shacr-bits %s sticky=0x%lx", len ? "\n" : "", ctx, m->sticky);
    len = put_value(buf, max, len, " ones", m->ones_ok, m->ones);
    len = put_value(buf, max, len, " sptm41f", m->sptm41f_ok, m->sptm41f);
    len = put_value(buf, max, len, " sptm61f", m->sptm61f_ok, m->sptm61f);
    if (m->undef)
        len = put(buf, max, len, " undef=0x%lx", m->undef);
    if (m->stray)
        len = put(buf, max, len, " stray=0x%lx", m->stray);
    return len;
}

static u32 put_pmu(char *buf, u32 max, u32 len, const char *reg, const struct el1_hacr_pmu *p)
{
    switch (p->kind) {
    case HACR_PMU_TRAP:
        return put(buf, max, len, "%s trap ec=0x%x iss=0x%x", reg, p->ec, p->iss);
    case HACR_PMU_UNDEF:
        return put(buf, max, len, "%s undef", reg);
    case HACR_PMU_OTHER:
        return put(buf, max, len, "%s other err=0x%lx ec=0x%x iss=0x%x", reg, p->err, p->ec,
                   p->iss);
    default:
        return put(buf, max, len, "%s none", reg);
    }
}

static u32 put_pmu_pair(char *buf, u32 max, u32 len, const struct el1_hacr_pmu *ccntr,
                        const struct el1_hacr_pmu *pmcr)
{
    len = put_pmu(buf, max, len, "ccntr", ccntr);
    len = put(buf, max, len, " / ");
    return put_pmu(buf, max, len, "pmcr", pmcr);
}

u32 el1_probe_hacr_format_pmu(char *buf, u32 max, u32 len, u32 bit, const struct el1_hacr_pmu *ccntr,
                              const struct el1_hacr_pmu *pmcr)
{
    len = put(buf, max, len, "%shacr-pmu bit%u: ", len ? "\n" : "", bit);
    return put_pmu_pair(buf, max, len, ccntr, pmcr);
}

u32 el1_probe_hacr_format_mdcr(char *buf, u32 max, u32 len, const char *ctx,
                               const struct el1_hacr_pmu *ccntr, const struct el1_hacr_pmu *pmcr)
{
    len = put(buf, max, len, "%smdcr-pmu %s: ", len ? "\n" : "", ctx);
    return put_pmu_pair(buf, max, len, ccntr, pmcr);
}

#define HACR_PMU_LINE_ROOM 120 /* more than the longest hacr-pmu or mdcr-pmu line, with its newline */

u32 el1_probe_hacr_report(char *buf, u32 max, const struct el1_hacr_map *host,
                          const struct el1_hacr_map *guest,
                          void (*mdcr)(u64 bits, struct el1_hacr_pmu *ccntr, struct el1_hacr_pmu *pmcr),
                          void (*pmu)(u32 bit, struct el1_hacr_pmu *ccntr, struct el1_hacr_pmu *pmcr))
{
    static const struct {
        const char *ctx;
        u64 bits;
    } mdcr_runs[] = {{"tpm", EL1_MDCR_TPM}, {"tpm+tpmcr", EL1_MDCR_TPM | EL1_MDCR_TPMCR}};
    u64 cand = (host->sticky | guest->sticky) & EL1_HACR_CANDIDATES;
    u32 len = 0;

    buf[0] = 0;
    len = el1_probe_hacr_format_map(buf, max, len, "host", host);
    len = el1_probe_hacr_format_map(buf, max, len, "guest", guest);
    for (u32 i = 0; i < (u32)(sizeof mdcr_runs / sizeof mdcr_runs[0]); i++) {
        struct el1_hacr_pmu ccntr, pmcr;

        mdcr(mdcr_runs[i].bits, &ccntr, &pmcr);
        len = el1_probe_hacr_format_mdcr(buf, max, len, mdcr_runs[i].ctx, &ccntr, &pmcr);
    }
    if (!cand)
        return put(buf, max, len, "\nhacr-pmu none: no bit sticks");
    for (u32 n = 0; n < 64; n++) {
        struct el1_hacr_pmu ccntr, pmcr;

        if (!(cand & (1ULL << n)))
            continue;
        if (len + HACR_PMU_LINE_ROOM + HACR_PMU_LINE_ROOM >= max)
            return put(buf, max, len, "\nhacr-pmu stopped before bit%u (reply full)", n);
        pmu(n, &ccntr, &pmcr);
        len = el1_probe_hacr_format_pmu(buf, max, len, n, &ccntr, &pmcr);
    }
    return len;
}

#ifndef DBG_HOST

#define EL1_CURRENT_EL 0x4 /* CurrentEL of EL1 */
/* The slots of _el1_vectors_start that a synchronous exception and a FIQ at EL1h use. */
#define EL1_VEC_SYNC 4
#define EL1_VEC_FIQ  6

#define BOUND_MS 10 /* a row never runs longer */

static u64 rd_sprr_config(void)
{
    return mrs(SYS_IMP_APL_SPRR_CONFIG_EL1);
}

/* A register read at EL2 that may have faulted. */
struct reg_read {
    bool ok;
    u64 val;
};

/* One guest run: the stub and what the row changes about the guest. */
struct probe_run {
    const char *stub;
    u64 x0; /* a spin in CNTPCT ticks, for the stubs that spin */
    u64 hacr;
    bool mdcr_set;  /* MDCR_EL2 = mdcr for the run (guarded), the host value back after */
    u64 mdcr;
    bool cnthctl_0; /* CNTHCTL_EL2 = 0 instead of the runtime's 0xF03 */
    bool fmo0;      /* HCR_EL2.FMO and PSTATE.F clear: a physical FIQ goes to EL1 */
    bool catch_vec; /* the PMU catch on the guest's vector page is on, as for a launched guest */
    u64 hp_tick;    /* CNTHP period in CNTPCT ticks, 0 for one shot at the bound */
    struct reg_read *sprr_after; /* if set: SPRR_CONFIG_EL1 as EL2 reads it, guest prepared */
};

/* What el1_probe_fiq saw during the run. */
static struct {
    u64 deadline; /* CNTPCT at which the row is over */
    u64 hp_tick;
    u32 cntp, cntv, hp, other;
} seen;

/* The ICH probe replaces the FIQ handler while its rows run; NULL is the stock handler below. */
static void (*fiq_hook)(void);

void el1_probe_set_fiq_handler(void (*fn)(void))
{
    fiq_hook = fn;
}

/* The same for IRQs, which carry ICH maintenance on the M5; NULL drops to counting. */
static void (*irq_hook)(void);

void el1_probe_set_irq_handler(void (*fn)(void))
{
    irq_hook = fn;
}

void el1_probe_irq(void)
{
    if (irq_hook)
        irq_hook();
}

static u64 ms_ticks(u64 ms)
{
    return mrs(CNTFRQ_EL0) * ms / 1000;
}

static struct probe_run run_for(const char *stub)
{
    return (struct probe_run){.stub = stub};
}

/*
 * EL2's CNTHP (CNTP_*_EL0 at EL2 with E2H=1) is the bound of the row and, with hp_tick, the sampler
 * tick of G6. A FIQ is a guest timer firing, CNTHP, or something else; the timers are masked
 * through the _EL02 aliases, which stop the line, and the guest goes on.
 */
void el1_probe_fiq(void)
{
    u64 now = mrs(CNTPCT_EL0);
    u64 p = mrs(CNTP_CTL_EL02), v = mrs(CNTV_CTL_EL02);
    bool hp;

    if (fiq_hook) {
        fiq_hook();
        return;
    }
    hp = el2_timer_firing(mrs(CNTP_CTL_EL0));

    if (el2_timer_firing(p)) {
        seen.cntp++;
        msr(CNTP_CTL_EL02, (p & ~CNTx_CTL_ENABLE) | CNTx_CTL_IMASK);
    }
    if (el2_timer_firing(v)) {
        seen.cntv++;
        msr(CNTV_CTL_EL02, (v & ~CNTx_CTL_ENABLE) | CNTx_CTL_IMASK);
    }
    if (hp) {
        u64 next = now + seen.hp_tick;

        seen.hp++;
        msr(CNTP_CVAL_EL0, !seen.hp_tick || next > seen.deadline ? seen.deadline : next);
    }
    if (!hp && !el2_timer_firing(p) && !el2_timer_firing(v))
        seen.other++;
    if (now >= seen.deadline)
        el2_guest_return(EL2_RUN_ERR_BOUND);
}

/*
 * Loads the guest for the run: its registers through el2_guest_prepare, with the DAIF bits masked
 * (the caller puts DAIF back after el2_guest_restore_host). The guest fetches with its MMU off,
 * which is non-cacheable: the stubs and the EL1 vectors are cleaned to PoC.
 */
static void load_guest(const struct probe_run *run)
{
    struct el2_guest_policy policy = {
        .midr = mrs(MIDR_EL1),
        .mpidr = mrs(MPIDR_EL1),
        .cptr_now = mrs(CPTR_EL2),
    };
    struct el2_guest_regs r;
    struct el1_entry_regs e;

    el2_guest_regs_for(&policy, &r);
    if (run->cnthctl_0)
        r.cnthctl = 0;
    r.hacr = run->hacr;
    el1_entry_regs_for((u64)run->stub, run->x0, 0, (u64)_el1_vectors_start, &e);
    if (run->fmo0) {
        r.hcr &= ~HCR_FMO;
        e.spsr_el2 &= ~SPSR_F;
    }
    dc_cvac_range(el2_selftest_stub, el1_stubs_end - el2_selftest_stub);
    dc_cvac_range(_el1_vectors_start, EL1_VECTORS_SIZE);
    sysop("dsb sy");

    msr(DAIF, 0xf << 6);
    el2_guest_prepare(&r, &e);
}

static u64 rd_mdcr(void)
{
    return mrs(MDCR_EL2);
}

/* EL2's MDCR_EL2, one write and its read back, the same guarded access as the HACR_EL2 writes. */
static u64 mdcr_try_val;

static u64 wr_rd_mdcr(void)
{
    msr_sync(MDCR_EL2, mdcr_try_val);
    return mrs(MDCR_EL2);
}

static bool mdcr_access(u64 w, u64 *back)
{
    mdcr_try_val = w;
    return dbg_sysreg_read_guarded(wr_rd_mdcr, back);
}

/* One guest run of the stub with the DAIF bits masked, then the host's EL2 state back. */
static u64 run_stub(const struct probe_run *run)
{
    u64 daif = mrs(DAIF);
    u64 host_mdcr, back, now, ret;
    bool had_mdcr = false;

    if (run->mdcr_set)
        had_mdcr = dbg_sysreg_read_guarded(rd_mdcr, &host_mdcr);
    load_guest(run);
    if (run->catch_vec)
        el2_guest_catch_vectors();
    if (run->mdcr_set)
        mdcr_access(run->mdcr, &back);
    if (run->sprr_after)
        run->sprr_after->ok = dbg_sysreg_read_guarded(rd_sprr_config, &run->sprr_after->val);
    now = mrs(CNTPCT_EL0);
    seen.deadline = now + ms_ticks(BOUND_MS);
    seen.hp_tick = run->hp_tick;
    seen.cntp = seen.cntv = seen.hp = seen.other = 0;
    msr(CNTP_CVAL_EL0, run->hp_tick ? now + run->hp_tick : seen.deadline);
    msr(CNTP_CTL_EL0, CNTx_CTL_ENABLE);
    ret = el2_guest_run();
    /* the guest's timers off before el2_guest_restore_host takes VM_TMR_FIQ_ENA_EL2 to 0 */
    msr(CNTP_CTL_EL0, 0);
    msr(CNTP_CTL_EL02, CNTx_CTL_IMASK);
    msr(CNTV_CTL_EL02, CNTx_CTL_IMASK);
    el2_guest_restore_host();
    if (had_mdcr)
        mdcr_access(host_mdcr, &back);
    msr(DAIF, daif);
    return ret;
}

static bool ran(u64 ret)
{
    return !EL2_RUN_FAILED(ret);
}

static u64 elr_in_stub(const struct probe_run *run, u64 elr)
{
    return elr - (u64)run->stub;
}

static bool sysreg_trap(u64 ret, struct el2_sysreg_iss *iss)
{
    return ret == EL2_RUN_ERR_UNEXPECTED && el2_iss_decode_sysreg(el2_state.status.last_esr, iss);
}

static void describe_trap(struct el1_probe_row *row, const struct probe_run *run,
                          const struct el2_sysreg_iss *iss)
{
    snprintf(row->detail, sizeof row->detail, "trap s%u_%u_c%u_c%u_%u rt=%u %s elr=+0x%lx",
             (u32)iss->op0, (u32)iss->op1, (u32)iss->crn, (u32)iss->crm, (u32)iss->op2,
             (u32)iss->rt, iss->read ? "read" : "write",
             elr_in_stub(run, el2_state.status.last_elr));
}

/* A run that did not come back through hvc #0xE1. An UNDEF at EL1 is UNDEF, the rest FAIL. */
static void report_failed_run(struct el1_probe_row *row, const struct probe_run *run, u64 ret)
{
    const struct el2_status *s = &el2_state.status;
    struct el2_sysreg_iss iss;

    row->result = EL1PROBE_FAIL;
    if (ret == EL2_RUN_ERR_BOUND) {
        snprintf(row->detail, sizeof row->detail, "past the %d ms bound, elr=+0x%lx", BOUND_MS,
                 elr_in_stub(run, el2_state.frame.elr));
    } else if (sysreg_trap(ret, &iss)) {
        describe_trap(row, run, &iss);
    } else if (ret == EL2_RUN_ERR_UNEXPECTED) {
        snprintf(row->detail, sizeof row->detail, "EL2 esr=0x%lx elr=+0x%lx far=0x%lx", s->last_esr,
                 elr_in_stub(run, s->last_elr), s->last_far);
    } else {
        u64 vec = ret - EL2_RUN_ERR_EL1_EXC(0);

        if (vec == EL1_VEC_SYNC && FIELD_GET(ESR_EC, s->last_esr) == ESR_EC_UNKNOWN)
            row->result = EL1PROBE_UNDEF;
        snprintf(row->detail, sizeof row->detail, "EL1 vec=%lu esr=0x%lx elr=+0x%lx far=0x%lx", vec,
                 s->last_esr, elr_in_stub(run, s->last_elr), s->last_far);
    }
}

/* Whatever the stub met is the answer. */
static void record_run(struct el1_probe_row *row, const struct probe_run *run, u64 ret)
{
    struct el2_sysreg_iss iss;

    if (ran(ret))
        snprintf(row->detail, sizeof row->detail, "no trap, no UNDEF, x0=0x%lx", ret);
    else if (sysreg_trap(ret, &iss))
        describe_trap(row, run, &iss);
    else
        report_failed_run(row, run, ret);
}

/* The stub must trap on s3_3_c<crn>_c<crm>_<op2>. */
static void expect_trap(struct el1_probe_row *row, const struct probe_run *run, u64 ret, u8 crn,
                        u8 crm, u8 op2, bool read)
{
    struct el2_sysreg_iss iss;

    if (ran(ret)) {
        row->result = EL1PROBE_FAIL;
        snprintf(row->detail, sizeof row->detail, "no trap, x0=0x%lx", ret);
    } else if (!sysreg_trap(ret, &iss)) {
        report_failed_run(row, run, ret);
    } else {
        describe_trap(row, run, &iss);
        row->result = iss.op0 == 3 && iss.op1 == 3 && iss.crn == crn && iss.crm == crm &&
                              iss.op2 == op2 && iss.read == read
                          ? EL1PROBE_OK
                          : EL1PROBE_FAIL;
    }
}

static void counts(struct el1_probe_row *row, const char *prefix)
{
    snprintf(row->detail, sizeof row->detail, "%scntp=%u cntv=%u hp=%u other=%u", prefix, seen.cntp,
             seen.cntv, seen.hp, seen.other);
}

static u64 rd_cnthctl(void)
{
    return mrs(CNTHCTL_EL2);
}

static u64 rd_hacr(void)
{
    return mrs(HACR_EL2);
}

static u64 wr_hacr_bit56(void)
{
    msr(HACR_EL2, BIT(56));
    return mrs(HACR_EL2);
}

static u64 rd_wfi_retention(void)
{
    return mrs(s3_4_c15_c10_4);
}

/* A register read at EL2 under the skip guard, as `monitor sysregs` does. */
static void read_row(struct el1_probe_row *row, u64 (*read)(void))
{
    u64 v;

    if (!dbg_sysreg_read_guarded(read, &v)) {
        row->result = EL1PROBE_UNDEF;
        return;
    }
    snprintf(row->detail, sizeof row->detail, "0x%lx", v);
}

static void cnthctl_live(struct el1_probe_row *row)
{
    read_row(row, rd_cnthctl);
}

static void hacr_live(struct el1_probe_row *row)
{
    read_row(row, rd_hacr);
}

/* SPRR_CONFIG_EL1 as OpenBoot was entered: gxf_init rewrites it, so main() reads it before. */
static struct {
    bool ok;
    u64 val;
} sprr_entry;

void el1_probe_capture_entry(void)
{
    sprr_entry.ok = dbg_sysreg_read_guarded(rd_sprr_config, &sprr_entry.val);
}

/* The decisive read: is SPRR on for EL1 in this chain (spec Q3). entry= is the value the chain
 * left, now= what gxf_init made of it, the value el2_guest_prepare finds before it writes 0. */
static void sprr_config_el1(struct el1_probe_row *row)
{
    u64 now = 0;
    bool now_ok = dbg_sysreg_read_guarded(rd_sprr_config, &now);

    el1_probe_sprr_row(row, sprr_entry.ok, sprr_entry.val, now_ok, now);
}

static void selftest_return(struct el1_probe_row *row)
{
    struct probe_run run = run_for(el2_selftest_stub);
    u64 ret = run_stub(&run);

    row->result = ret == EL1_CURRENT_EL ? EL1PROBE_OK : EL1PROBE_FAIL;
    snprintf(row->detail, sizeof row->detail, "CurrentEL=0x%lx last_esr=0x%lx last_elr=0x%lx", ret,
             el2_state.status.last_esr, el2_state.status.last_elr);
}

/*
 * Does the write of 0 that el2_guest_prepare makes at EL2 reach what the guest reads at EL1 (spec
 * Q3)? Different values for after= and el1= show separate copies behind the one encoding; equal
 * ones show nothing alone. An UNDEF at EL1 comes back through the EL1 vectors as an error code.
 */
static void sprr_config_guest(struct el1_probe_row *row)
{
    struct probe_run run = run_for(el1_stub_sprr);
    struct reg_read before = {0}, after = {0};
    u64 ret;

    before.ok = dbg_sysreg_read_guarded(rd_sprr_config, &before.val);
    run.sprr_after = &after;
    ret = run_stub(&run);
    if (ran(ret)) {
        el1_probe_sprr_guest_row(row, before.ok, before.val, after.ok, after.val, true, ret);
        return;
    }
    report_failed_run(row, &run, ret);
    if (row->result == EL1PROBE_UNDEF)
        el1_probe_sprr_guest_row(row, before.ok, before.val, after.ok, after.val, false, 0);
}

/* The guest's registers go through the EL12 aliases only: SCTLR_EL2 must be unchanged. */
static void el2_sctlr_kept(struct el1_probe_row *row)
{
    struct probe_run run = run_for(el2_selftest_stub);
    u64 before = mrs(SCTLR_EL2);
    u64 after;

    run_stub(&run);
    after = mrs(SCTLR_EL2);
    row->result = before == after ? EL1PROBE_OK : EL1PROBE_FAIL;
    snprintf(row->detail, sizeof row->detail, "before=0x%lx after=0x%lx", before, after);
}

/* CNTHCTL 0: CNTPCT_EL0 at EL1 traps (EL1PCTEN is bit 10, spec Q1). */
static void cntpct_trap_0(struct el1_probe_row *row)
{
    struct probe_run run = run_for(el1_stub_counter);

    run.cnthctl_0 = true;
    expect_trap(row, &run, run_stub(&run), 14, 0, 1, true);
}

static void cntpct_0xf03(struct el1_probe_row *row)
{
    struct probe_run run = run_for(el1_stub_counter);
    u64 ret = run_stub(&run);

    if (ran(ret))
        snprintf(row->detail, sizeof row->detail, "no trap, cntpct=0x%lx", ret);
    else
        report_failed_run(row, &run, ret);
}

/* VPIDR_EL2 and VMPIDR_EL2 are what EL1 reads as MIDR_EL1 and MPIDR_EL1. */
static void midr_mpidr(struct el1_probe_row *row)
{
    struct probe_run run = run_for(el1_stub_ids);
    u64 midr = mrs(MIDR_EL1), mpidr = mrs(MPIDR_EL1);
    u64 ret = run_stub(&run);

    if (!ran(ret)) {
        report_failed_run(row, &run, ret);
        return;
    }
    row->result = ret == midr && el2_state.frame.x[1] == mpidr ? EL1PROBE_OK : EL1PROBE_FAIL;
    snprintf(row->detail, sizeof row->detail, "EL1 0x%lx 0x%lx EL2 0x%lx 0x%lx", ret,
             el2_state.frame.x[1], midr, mpidr);
}

/* VM_TMR_FIQ_ENA_EL2 = 0x5 must send the guest virtual timer's FIQ to EL2 (design-s10 Q5). */
static void vmtmr_0x5(struct el1_probe_row *row)
{
    struct probe_run run = run_for(el1_stub_timers);
    u64 ret;

    run.x0 = ms_ticks(2);
    ret = run_stub(&run);
    if (!ran(ret)) {
        report_failed_run(row, &run, ret);
        return;
    }
    row->result = seen.cntv ? EL1PROBE_OK : EL1PROBE_FAIL;
    counts(row, "");
}

/* T3: with FMO=0 the guest timer's FIQ goes to EL1, if VM_TMR_FIQ_ENA_EL2 lets it out at all. */
static void fmo0_cntv(struct el1_probe_row *row)
{
    struct probe_run run = run_for(el1_stub_cntv);
    u64 ret;

    run.x0 = ms_ticks(2);
    run.fmo0 = true;
    ret = run_stub(&run);
    if (ret == EL2_RUN_ERR_EL1_EXC(EL1_VEC_FIQ)) {
        snprintf(row->detail, sizeof row->detail, "FIQ at EL1 elr=+0x%lx",
                 elr_in_stub(&run, el2_state.status.last_elr));
    } else if (ran(ret)) {
        counts(row, "no FIQ at EL1; ");
    } else {
        report_failed_run(row, &run, ret);
    }
}

/* G6: the sampler tick must keep firing at EL2 while the guest has every interrupt masked. */
static void cnthp_under_guest(struct el1_probe_row *row)
{
    struct probe_run run = run_for(el1_stub_spin);
    u64 ret;

    run.x0 = ms_ticks(5);
    run.hp_tick = ms_ticks(1);
    ret = run_stub(&run);
    if (!ran(ret)) {
        report_failed_run(row, &run, ret);
        return;
    }
    row->result = seen.hp >= 4 ? EL1PROBE_OK : EL1PROBE_FAIL;
    counts(row, "");
}

/* With HACR_EL2 0 the PMU registers UNDEF at EL1 (no PMUv3): the EL1 vector reports hvc #0x14. */
static void hacr_0_pmccntr(struct el1_probe_row *row)
{
    struct probe_run run = run_for(el1_stub_pmccntr);

    record_run(row, &run, run_stub(&run));
}

/* HACR_EL2 bit 56 sends the PMU registers to EL2 as EC 0x18 (observation, INFERRED on T6050). */
static void hacr_56_pmccntr(struct el1_probe_row *row)
{
    struct probe_run run = run_for(el1_stub_pmccntr);

    run.hacr = BIT(56);
    expect_trap(row, &run, run_stub(&run), 9, 13, 0, true);
}

static void hacr_56_pmcr_w(struct el1_probe_row *row)
{
    struct probe_run run = run_for(el1_stub_pmcr_w);

    run.hacr = BIT(56);
    expect_trap(row, &run, run_stub(&run), 9, 12, 0, false);
}

/* Bit 57, for the record: SPTM's second guest value sets it. */
static void hacr_57_pmccntr(struct el1_probe_row *row)
{
    struct probe_run run = run_for(el1_stub_pmccntr);

    run.hacr = BIT(57);
    record_run(row, &run, run_stub(&run));
}

/* HACR_EL2 takes an MSR at EL2 and keeps bit 56; the old value goes back. */
static void hacr_msr(struct el1_probe_row *row)
{
    u64 old, back;

    if (!dbg_sysreg_read_guarded(rd_hacr, &old) || !dbg_sysreg_read_guarded(wr_hacr_bit56, &back)) {
        row->result = EL1PROBE_UNDEF;
        return;
    }
    msr(HACR_EL2, old);
    snprintf(row->detail, sizeof row->detail, "wrote 0x%lx, read back 0x%lx", (u64)BIT(56), back);
}

/*
 * The PMU proxy: the guest installs a vector table of its own and reads the PMU registers, which
 * UNDEF at EL1. EL2 must complete each one from the HVC proxy, so the real vector does not run
 * (emulated 4: two PMCCNTR reads, PMCR read and write), and the udf behind them must reach the real
 * vector (passthrough 1, the marker hvc #0xE3 comes back as an unexpected EL2 entry).
 */
#define EL1_HVC_VECTOR_RAN 0xE3
#define PMCR_LC_LP         (BIT(6) | BIT(7))

static void s2_pmu(struct el1_probe_row *row)
{
    struct probe_run run = run_for(el1_stub_s2_pmu);
    const struct el2_status *s = &el2_state.status;
    const u64 *x = el2_state.frame.x;
    u64 ret;

    run.catch_vec = true;
    ret = run_stub(&run);
    if (ret != EL2_RUN_ERR_UNEXPECTED || FIELD_GET(ESR_EC, s->last_esr) != ESR_EC_HVC ||
        (s->last_esr & 0xffff) != EL1_HVC_VECTOR_RAN) {
        if (ran(ret)) {
            row->result = EL1PROBE_FAIL;
            snprintf(row->detail, sizeof row->detail, "the udf did not reach the vector, x0=0x%lx", ret);
        } else {
            report_failed_run(row, &run, ret);
        }
        return;
    }
    row->result = s->pmu_emulated == 4 && s->s2_passthrough == 1 && x[0] && x[1] > x[0] &&
                          (x[2] & PMCR_LC_LP) == PMCR_LC_LP
                      ? EL1PROBE_OK
                      : EL1PROBE_FAIL;
    snprintf(row->detail, sizeof row->detail, "emu=%lu pass=%lu other=%lu ccntr=0x%lx>0x%lx pmcr=0x%lx",
             s->pmu_emulated, s->s2_passthrough, s->s2_other, x[0], x[1], x[2]);
}

/* s3_4_c15_c10_4[1:0] selects the WFI state retention; 0 is the default (documented). */
static void wfi_ret(struct el1_probe_row *row)
{
    read_row(row, rd_wfi_retention);
}

/* G5: PSCI SYSTEM_RESET by hvc #0 from EL1 resets the machine. Only a failure answers. */
static void reset_hvc(struct el1_probe_row *row)
{
    struct probe_run run = run_for(el1_stub_reset);

    report_failed_run(row, &run, run_stub(&run));
}

#define ROW_FN(fn, name) fn,
static void (*const row_fns[EL1_PROBE_NROWS])(struct el1_probe_row *) = {EL1_PROBE_ROWS(ROW_FN)};

int el1_probe_run(char *out, u32 max, bool reset)
{
    struct el1_probe_row rows[EL1_PROBE_NROWS];
    u32 n = el1_probe_nrun(reset);
    int rc = 0;

    for (u32 i = 0; i < n; i++) {
        rows[i] = (struct el1_probe_row){.name = el1_probe_rows[i]};
        row_fns[i](&rows[i]);
        if (rows[i].result == EL1PROBE_FAIL)
            rc = -1;
    }
    el1_probe_format(out, max, rows, n);
    return rc;
}

/* EL2's HACR_EL2, one write and its read back, for el1_probe_hacr_map. */
static u64 hacr_try_val;

static u64 wr_rd_hacr(void)
{
    msr_sync(HACR_EL2, hacr_try_val);
    return mrs(HACR_EL2);
}

static bool hacr_access(u64 w, u64 *back)
{
    hacr_try_val = w;
    return dbg_sysreg_read_guarded(wr_rd_hacr, back);
}

/* The map of HACR_EL2 in whatever HCR_EL2 is loaded now; the value found goes back. */
static void hacr_map_here(struct el1_hacr_map *m)
{
    u64 saved, back;
    bool had = dbg_sysreg_read_guarded(rd_hacr, &saved);

    el1_probe_hacr_map(m, hacr_access);
    if (had)
        hacr_access(saved, &back);
}

/* The same with the guest's registers loaded, the EL1 guest not entered. */
static void hacr_map_guest(struct el1_hacr_map *m)
{
    struct probe_run run = run_for(el2_selftest_stub);
    u64 daif = mrs(DAIF);

    load_guest(&run);
    hacr_map_here(m);
    el2_guest_restore_host();
    msr(DAIF, daif);
}

static struct el1_hacr_pmu pmu_outcome(const struct probe_run *run, u64 ret)
{
    const struct el2_status *s = &el2_state.status;
    struct el1_hacr_pmu p = {.kind = HACR_PMU_NONE};
    struct el1_probe_row row = {0};

    if (ran(ret))
        return p;
    p.ec = FIELD_GET(ESR_EC, s->last_esr);
    p.iss = s->last_esr & ESR_ISS;
    if (ret == EL2_RUN_ERR_UNEXPECTED) {
        p.kind = HACR_PMU_TRAP;
        return p;
    }
    report_failed_run(&row, run, ret);
    p.kind = row.result == EL1PROBE_UNDEF ? HACR_PMU_UNDEF : HACR_PMU_OTHER;
    p.err = ret & 0xffff;
    return p;
}

/* HACR_EL2 = BIT(bit) for an EL1 read of PMCCNTR_EL0 and a write of PMCR_EL0. */
static void hacr_pmu_probe(u32 bit, struct el1_hacr_pmu *ccntr, struct el1_hacr_pmu *pmcr)
{
    struct probe_run run = run_for(el1_stub_pmccntr);

    run.hacr = BIT(bit);
    *ccntr = pmu_outcome(&run, run_stub(&run));
    run.stub = el1_stub_pmcr_w;
    *pmcr = pmu_outcome(&run, run_stub(&run));
}

/* MDCR_EL2 = bits, HACR_EL2 at the value it has now, for the same two EL1 PMU runs. */
static void mdcr_pmu_probe(u64 bits, struct el1_hacr_pmu *ccntr, struct el1_hacr_pmu *pmcr)
{
    struct probe_run run = run_for(el1_stub_pmccntr);
    u64 saved;

    if (!dbg_sysreg_read_guarded(rd_hacr, &saved))
        saved = 0;
    run.hacr = saved;
    run.mdcr_set = true;
    run.mdcr = bits;
    *ccntr = pmu_outcome(&run, run_stub(&run));
    run.stub = el1_stub_pmcr_w;
    *pmcr = pmu_outcome(&run, run_stub(&run));
}

int el1_probe_hacr(char *out, u32 max)
{
    struct el1_hacr_map host, guest;

    hacr_map_here(&host);
    hacr_map_guest(&guest);
    el1_probe_hacr_report(out, max, &host, &guest, mdcr_pmu_probe, hacr_pmu_probe);
    return 0;
}

#endif
