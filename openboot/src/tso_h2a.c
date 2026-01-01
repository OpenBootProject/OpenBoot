/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * "monitor tsoh2a" (TSO_GUEST=1 builds), the main-core side. The row reads run on the core they describe
 * (a direct call on the boot core, smp_call4 + smp_wait on the secondaries, like mitigations_perform), so
 * every value is what that physical core's MRS returned — never a debug-core guess. Every read is guarded
 * (exc_guard), so an encoding this core does not implement is an "undef" field, never a hang; DAIF is masked
 * like cpuscan. Every core here went through exception_initialize, so HCR_EL2.E2H=1: actlr_el1 is the EL2
 * bank and actlr_el12 the EL1 bank on these 17 cores. Read-only: no MSR, no persistent write, no sleep.
 */

#include <stdarg.h>
#include "arm_cpu_regs.h"
#include "dbg/dbg_sysregs.h"
#include "exception.h"
#include "smp.h"
#include "string.h"
#include "tso_h2a.h"
#include "utils.h"
#include "vsprintf.h"

#define TSO_H2A_BOUND_MS 1000 /* per-core bound of the smp call, like input_handover's */

static struct tso_h2a_row tso_h2a_rows[MAX_CPUS];

/*
 * Takes a pending SError here, under the guard, so it is a skipped instruction and not a reset at the DAIF
 * restore (the cpuscan.c original, kept local: this file is the only other user).
 */
static void serror_drain(void)
{
    enum exc_guard_t saved_guard = exc_guard;

    exc_guard = GUARD_SKIP | GUARD_SILENT;
    sysop("dsb sy");
    asm volatile("msr daifclr, #4\n\tisb\n\tnop\n\tnop\n\tmsr daifset, #4" : : : "memory");
    exc_guard = saved_guard;
}

static u64 rd_hcr(void)
{
    return mrs(HCR_EL2);
}

static u64 rd_midr(void)
{
    return mrs(MIDR_EL1);
}

static u64 rd_mpidr(void)
{
    return mrs(MPIDR_EL1);
}

static u64 rd_aidr(void)
{
    return mrs(SYS_AIDR_EL1);
}

static u64 rd_actlr_el2(void)
{
    return mrs(SYS_ACTLR_EL2);
}

static u64 rd_actlr_el1(void)
{
    return mrs(SYS_ACTLR_EL1);
}

static u64 rd_actlr_el12(void)
{
    return mrs(SYS_ACTLR_EL12);
}

/* On the core under test (smp_call4 on a secondary, a direct call on the boot core), DAIF masked throughout.
 * a0 is the cpu index. */
static void tso_h2a_core(u64 cpu, u64 a1, u64 a2, u64 a3)
{
    static u64 (*const rd[TSO_H2A_NREGS])(void) = {rd_hcr, rd_midr, rd_mpidr, rd_aidr, rd_actlr_el2, rd_actlr_el1,
                                                   rd_actlr_el12};
    struct tso_h2a_row *row = &tso_h2a_rows[cpu];
    u64 daif = mrs(DAIF);

    UNUSED(a1);
    UNUSED(a2);
    UNUSED(a3);
    msr(DAIF, 0xfUL << 6);
    sysop("isb");
    memset(row, 0, sizeof *row);
    for (u32 i = 0; i < TSO_H2A_NREGS; i++) {
        u64 v;

        if (dbg_sysreg_read_guarded(rd[i], &v)) {
            row->val[i] = v;
            row->valid |= BIT(i); /* the enum order is the val[] order */
        }
    }
    serror_drain(); /* before the caller's DAIF restore, so a pending SError marks this core's row */
    msr(DAIF, daif);
    sysop("isb");
    __atomic_store_n(&row->state, TSO_H2A_DONE, __ATOMIC_RELEASE);
}

static u32 fmt(char *out, u32 max, const char *f, ...)
{
    va_list ap;
    int n;

    va_start(ap, f);
    n = vsnprintf(out, max, f, ap);
    va_end(ap);
    return n < 0 ? 0 : (u32)n;
}

u64 tso_h2a_rows_addr(void)
{
    return (u64)(uintptr_t)&tso_h2a_rows[0];
}

int tso_h2a_run(char *out, u32 max)
{
    u32 expected = 0, done = 0;

    memset(tso_h2a_rows, 0, sizeof tso_h2a_rows);
    for (int cpu = 0; cpu < MAX_CPUS; cpu++) {
        if (!smp_cpu_valid(cpu) || smp_cpu_reserved(cpu))
            continue; /* the reserved debug core reads its own row on the debug side */
        expected++;
        __atomic_store_n(&tso_h2a_rows[cpu].state, TSO_H2A_EXPECTED, __ATOMIC_RELAXED);
        if (cpu == boot_cpu_idx) {
            tso_h2a_core(cpu, 0, 0, 0);
        } else if (smp_is_alive(cpu)) {
            if (smp_call4_bounded(cpu, tso_h2a_core, cpu, 0, 0, 0, TSO_H2A_BOUND_MS)) {
                smp_wait(cpu);
                sysop("dmb ish"); /* smp_wait has no barrier after its last load (scan_cpu, cpuscan.c) */
            }
            /* a bounded call that did not start stays EXPECTED: the line prints "absent" */
        }
        if (__atomic_load_n(&tso_h2a_rows[cpu].state, __ATOMIC_ACQUIRE) == TSO_H2A_DONE)
            done++;
    }
    sysop("dmb ish"); /* the rows are read by the debug core once the mbox answer's release arrives */
    fmt(out, max, "tsoh2a: done=%u of %u (the TSO-H2A lines follow)", done, expected);
    return 0;
}
