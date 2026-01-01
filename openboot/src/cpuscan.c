/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * "monitor cpuscan <cpu>" and "monitor cpuscan prod <cpu>": what one core reports in its ID registers and which
 * stage-2 shapes its table walker takes, so the guest-SMP map can be chosen from evidence (a secondary rejects the
 * 2 MiB blocks of the production map that the boot core accepts). Main-core code, run in the monitor's MAINLOOP
 * stage only, never while a guest runs. The first command walks G0's six one-descriptor shapes under a bare HCR and
 * reads the core's ID and a few state registers; the second walks the shapes that reproduce the production map's
 * context (neighbour groups, the full map built by the boot core or by the target, bare and guest HCR).
 *
 * Read-only with respect to the machine: every register written is put back (HCR_EL2, VTCR_EL2, VTTBR_EL2,
 * PAR_EL1, DAIF, then the TLB invalidated again), the live stage-2 map is not used (the shapes are built in
 * a private scratch buffer, s2probe.c, or in one heap struct el2_s2 that no VTTBR_EL2 points at outside a row), and
 * no IMPDEF register is written (some are read, guarded). Every read and the whole AT sequence of a shape run under
 * exc_guard, so a fault is a result row (0xdead), never a hang or a reset.
 * A shape whose tables could not be built (s2probe_reject: "shape", "prod", "align" or "ipa"; "alloc" when the
 * production table could not be allocated) runs no AT and is its own row, `s2shape cpu=N shape=<s> nobuild=<reason>`
 * (a prod row also has ctx=), with no r= and w=: never 0xdead, which means the instruction faulted.
 * The scratch buffer is over-sized and aligned at run time (s2probe_align): the image is PIE and its load base is
 * only 16 KiB aligned, so a link-time ALIGNED() above that is not kept.
 * A fault does write machine state (exc_sync clears the IMPDEF L2C_ERR_STS, a "!!! EXC" line goes to the
 * lifeline log even under GUARD_SILENT), like every guarded read. exc_guard and exc_count are global, not per
 * core: while the target holds the guard, a fault on the main core (which only spins in smp_wait) would be
 * skipped silently; the debug core has its own vectors.
 */

#include <stdarg.h>
#include "arm_cpu_regs.h"
#include "dbg/dbg_sysregs.h"
#include "dbg/dbg_util.h"
#include "exception.h"
#include "input_core.h"
#include "input_ring.h"
#include "cpu_regs.h"
#include "cpuperf_boot.h"
#include "dbg/dbg_config.h"
#include "malloc.h"
#include "string.h"
#include "s2probe.h"
#include "smp.h"
#include "utils.h"

#define DEAD        S2PROBE_DEAD /* a read or an AT that faulted */
#define LOOP_ADDS   1000000UL
#define LOOP_ROUNDS 3 /* dependent and independent loops alternate, the minima are reported */
#define SCAN_DAIF   (0xfUL << 6)

enum scan_set { SET_G0, SET_PROD }; /* [0, S2P_FIRST_PROD_SET) in ctx bare, or [S2P_FIRST_PROD_SET, S2P_NSHAPES) in both */

#define CPUSCAN_IDS(X)                                                                                       \
    X(midr, s3_0_c0_c0_0)                                                                                    \
    X(mpidr, s3_0_c0_c0_5)                                                                                   \
    X(pfr0, s3_0_c0_c4_0)                                                                                    \
    X(pfr1, s3_0_c0_c4_1)                                                                                    \
    X(isar0, s3_0_c0_c6_0)                                                                                   \
    X(isar1, s3_0_c0_c6_1)                                                                                   \
    X(isar2, s3_0_c0_c6_2)                                                                                   \
    X(mmfr0, s3_0_c0_c7_0)                                                                                   \
    X(mmfr1, s3_0_c0_c7_1)                                                                                   \
    X(mmfr2, s3_0_c0_c7_2)                                                                                   \
    X(zfr0, s3_0_c0_c4_4)                                                                                    \
    X(smfr0, s3_0_c0_c4_5)                                                                                   \
    X(dfr0, s3_0_c0_c5_0)                                                                                    \
    X(ctr, s3_3_c0_c0_1)                                                                                     \
    X(clidr, s3_1_c0_c0_1)                                                                                   \
    X(dczid, s3_3_c0_c0_7)

#define ID_READER(n, enc)  \
    static u64 rd_##n(void) \
    {                      \
        return mrs(enc);   \
    }
CPUSCAN_IDS(ID_READER)

static u64 rd_sctlr_el12(void)
{
    return mrs(SCTLR_EL12);
}

/* The state registers of the cpuregs line, after SCTLR_EL12 (read for the s2 guard): reads only. */
static u64 rd_tcr_el12(void)
{
    return mrs(TCR_EL12);
}

static u64 rd_hacr(void)
{
    return mrs(HACR_EL2);
}

static u64 rd_sprr(void)
{
    return mrs(SYS_IMP_APL_SPRR_CONFIG_EL1);
}

#define CPUSCAN_REGS(X) \
    X(c15_s6_0_7, s3_6_c15_c0_7) \
    X(c15_s4_10_4, s3_4_c15_c10_4) \
    X(c15_s6_14_6, s3_6_c15_c14_6) \
    X(c15_s5_10_0, s3_5_c15_c10_0) \
    X(c15_s1_7_5, s3_1_c15_c7_5)
CPUSCAN_REGS(ID_READER)
#define REG_PTR(n, enc) rd_##n,
/* tcr12, hacr, sprr, then CPUSCAN_REGS in order */
static u64 (*const reg_read[])(void) = {rd_tcr_el12, rd_hacr, rd_sprr, CPUSCAN_REGS(REG_PTR)};
#define N_REGS (sizeof reg_read / sizeof reg_read[0])
enum { REG_TCR12, REG_HACR, REG_SPRR, REG_C15_S6_0_7, REG_C15_S4_10_4, REG_C15_S6_14_6, REG_C15_S5_10_0, REG_C15_S1_7_5 };

#define ID_PTR(n, enc) rd_##n,
static u64 (*const id_read[])(void) = {CPUSCAN_IDS(ID_PTR)};
#define N_IDS (sizeof id_read / sizeof id_read[0])
enum { ID_MIDR, ID_MPIDR, ID_PFR0, ID_PFR1, ID_ISAR0, ID_ISAR1, ID_ISAR2, ID_MMFR0, ID_MMFR1, ID_MMFR2,
       ID_ZFR0, ID_SMFR0, ID_DFR0, ID_CTR, ID_CLIDR, ID_DCZID };

/* What cpuscan_core leaves for the main core. One scan at a time: the main core waits in smp_wait. */
static struct {
    u64 id[N_IDS];
    u64 reg[N_REGS];
    u64 loop, loop8;
    bool s2_run; /* the shapes ran (stage 1 off on this core) */
    u64 sctlr;
    struct s2probe_row row[S2P_NSHAPES][S2P_NCTX];
} res;

static u64 scratch_raw[S2PROBE_RAW_SIZE / 8];

/*
 * The production map: one heap struct el2_s2 (about 4.3 MiB), taken on the first "cpuscan prod" and kept. The main
 * core builds it before the target runs (4k-prod-boot walks that build); the target rebuilds it for 4k-prod-own and
 * 4k-prod-dev. prod_nobuild is why the main core could not build it (NULL: it did).
 */
static struct el2_s2 *prod_s2;
static struct s2probe_cfg prod_cfg;
static const char *prod_nobuild;

static u64 loop_ticks(void)
{
    u64 n = LOOP_ADDS, a = 0, t0, t1;

    sysop("isb");
    t0 = mrs(CNTPCT_EL0);
    asm volatile("1: add %1, %1, #1\n\tsubs %0, %0, #1\n\tb.ne 1b" : "+r"(n), "+r"(a) : : "cc");
    sysop("isb");
    t1 = mrs(CNTPCT_EL0);
    return t1 - t0;
}

#ifdef CPUPERF_GUARD
/* The convention check of the cpuperf boot sequence (cpuperf_boot.h; design D§5.4.3): the dependent-add loop above on the calling
 * core, *iters = its iteration count, returns its CNTPCT ticks. Only in CPUPERF_GUARD images, so the default image is unchanged. */
u64 cpuscan_loop_ticks(u64 *iters)
{
    if (iters)
        *iters = LOOP_ADDS;
    return loop_ticks();
}
#endif

/*
 * 8 independent add chains of LOOP_ADDS each in the same loop shape. The dependent loop runs at 1 cycle per
 * iteration, this one at 10 instructions (8 adds, subs, b.ne) per iteration: loop8 / loop is about 10 / the issue width.
 */
static u64 loop8_ticks(void)
{
    u64 n = LOOP_ADDS, a0 = 0, a1 = 0, a2 = 0, a3 = 0, a4 = 0, a5 = 0, a6 = 0, a7 = 0, t0, t1;

    sysop("isb");
    t0 = mrs(CNTPCT_EL0);
    asm volatile("1: add %1, %1, #1\n\tadd %2, %2, #1\n\tadd %3, %3, #1\n\tadd %4, %4, #1\n\t"
                 "add %5, %5, #1\n\tadd %6, %6, #1\n\tadd %7, %7, #1\n\tadd %8, %8, #1\n\t"
                 "subs %0, %0, #1\n\tb.ne 1b"
                 : "+r"(n), "+r"(a0), "+r"(a1), "+r"(a2), "+r"(a3), "+r"(a4), "+r"(a5), "+r"(a6), "+r"(a7)
                 :
                 : "cc");
    sysop("isb");
    t1 = mrs(CNTPCT_EL0);
    return t1 - t0;
}

/*
 * Takes a pending SError here, under the guard, so it is a result row and not a reset at the DAIF restore: PSTATE.A
 * is unmasked for an isb and masked again. exc_serr skips ELR + 4, so the instruction an SError is taken at is
 * the isb or a nop of the pad, never a real one. Needs no RAS extension. An Uncontainable SError (ESR.AET 0) is
 * still a reboot in exc_serr, by design: the core cannot continue after one.
 */
static void serror_drain(void)
{
    enum exc_guard_t saved_guard = exc_guard;

    exc_guard = GUARD_SKIP | GUARD_SILENT;
    sysop("dsb sy");
    asm volatile("msr daifclr, #4\n\tisb\n\tnop\n\tnop\n\tmsr daifset, #4" : : : "memory");
    exc_guard = saved_guard;
}

/*
 * AT S12E1R then S12E1W of the shape's IPA under HCR_EL2 = s2probe_hcr(x) and the shape's tables (scratch, or the
 * production map). The stage 1 of this core is off (the caller checked SCTLR_EL12.M), so VA = IPA. Everything
 * written is put back.
 */
static void scan_shape(enum s2probe_shape sh, enum s2probe_ctx x)
{
    u64 *scratch = s2probe_align(scratch_raw); /* run-time address: the load base is not the link-time one */
    u64 ipa = s2probe_ipa(sh, (u64)(uintptr_t)scratch + S2PROBE_FREE_OFF);
    struct s2probe_row *row = &res.row[sh][x];
    enum exc_guard_t saved_guard = exc_guard;
    int before = exc_count;
    struct s2probe_cfg c;
    u64 hcr, vtcr, vttbr, par, r = 0, w = 0;

    row->r = row->w = DEAD;
    row->leaf = 0;
    row->vtcr = row->hcr = DEAD;
    row->nobuild = NULL;
    if (s2probe_is_prod(sh)) {
        if (prod_nobuild)
            row->nobuild = prod_nobuild;
        else if (sh == S2P_4K_PROD_BOOT)
            c = prod_cfg; /* the main core's build: the target only programs and walks */
        else if (!s2probe_build_prod(prod_s2, &c))
            row->nobuild = "align";
    } else {
        row->nobuild = s2probe_reject(sh, scratch, ipa);
        if (!row->nobuild)
            s2probe_build(sh, scratch, ipa, &c); /* cannot fail: reject names every refusal (host-tested) */
    }
    if (row->nobuild)
        return;
    /* No data access to the tables before the AT: a 4k-prod-boot row only programs and walks what the main core wrote */
    sysop("dsb ish"); /* orders this core's own earlier stores (a rebuild by the target) before its walker */

    exc_guard = GUARD_SKIP | GUARD_SILENT;
    hcr = mrs(HCR_EL2);
    vtcr = mrs(VTCR_EL2);
    vttbr = mrs(VTTBR_EL2);
    par = mrs(PAR_EL1);
    msr(VTCR_EL2, c.vtcr);
    msr(VTTBR_EL2, c.vttbr);
    msr(HCR_EL2, s2probe_hcr(x));
    sysop("isb");
    row->vtcr = mrs(VTCR_EL2);
    row->hcr = mrs(HCR_EL2);
    if (exc_count != before) /* an msr, mrs or isb above faulted: the readback says nothing */
        row->vtcr = row->hcr = DEAD;
    sysop("tlbi vmalls12e1");
    sysop("dsb sy");
    sysop("isb");
    asm volatile("at s12e1r, %0" : : "r"(ipa));
    sysop("isb");
    r = mrs(PAR_EL1);
    asm volatile("at s12e1w, %0" : : "r"(ipa));
    sysop("isb");
    w = mrs(PAR_EL1);
    /* flush while the probe's VTTBR (its VMID) and HCR are still live: after the restore the same TLBI would
     * hit the restored VMID and leave the probe's entries (other granule, an identity block over RAM) behind */
    sysop("tlbi vmalls12e1");
    sysop("dsb sy");
    sysop("isb");
    msr(HCR_EL2, hcr); /* stage 2 off first, as el2_guest_restore_host */
    msr(VTTBR_EL2, vttbr);
    msr(VTCR_EL2, vtcr);
    msr(PAR_EL1, par);
    sysop("isb");
    sysop("tlbi vmalls12e1");
    sysop("dsb sy");
    sysop("isb");
    exc_guard = saved_guard;
    serror_drain(); /* before the caller's DAIF restore, so a pending SError marks this row */

    /* the descriptor the walk ended on, read after the AT and the restore (plain memory, no guard needed) */
    row->leaf = s2probe_leaf(sh, &c, ipa);
    if (exc_count == before) {
        row->r = r;
        row->w = w;
    }
}

/* On the core under test (smp_call4 on a secondary, a direct call on the boot core), DAIF masked throughout. a0 is the enum scan_set. */
static void cpuscan_core(u64 set, u64 a1, u64 a2, u64 a3)
{
    u64 daif = mrs(DAIF);
    u32 first = set == SET_PROD ? S2P_FIRST_PROD_SET : 0, last = set == SET_PROD ? S2P_NSHAPES : S2P_FIRST_PROD_SET;
    u32 nctx = set == SET_PROD ? S2P_NCTX : 1;

    UNUSED(a1);
    UNUSED(a2);
    UNUSED(a3);
    msr(DAIF, SCAN_DAIF);
    sysop("isb");

    if (set == SET_G0) {
        u64 loop = ~0UL, loop8 = ~0UL;

        for (u32 i = 0; i < N_IDS; i++)
            if (!dbg_sysreg_read_guarded(id_read[i], &res.id[i]))
                res.id[i] = DEAD;
        for (u32 i = 0; i < LOOP_ROUNDS; i++) { /* alternated on this core, so a clock or frequency step hits both */
            u64 l = loop_ticks(), l8 = loop8_ticks();

            loop = l < loop ? l : loop;
            loop8 = l8 < loop8 ? l8 : loop8;
        }
        res.loop = loop;
        res.loop8 = loop8;
    }

    /* AT with the guest regime needs VA = IPA: SCTLR_EL12.M clear. If it is not, or unreadable, no AT runs. */
    if (!dbg_sysreg_read_guarded(rd_sctlr_el12, &res.sctlr))
        res.sctlr = DEAD;
    res.s2_run = res.sctlr != DEAD && !(res.sctlr & SCTLR_M);
    for (u32 i = first; i < last; i++)
        for (u32 x = 0; x < nctx; x++) {
            if (res.s2_run)
                scan_shape((enum s2probe_shape)i, (enum s2probe_ctx)x);
        }
    /* after the shapes: an UNDEF here (exc_sync clears the IMPDEF L2C_ERR_STS) must not precede G0's six rows */
    if (set == SET_G0)
        for (u32 i = 0; i < N_REGS; i++)
            if (!dbg_sysreg_read_guarded(reg_read[i], &res.reg[i]))
                res.reg[i] = DEAD;

    serror_drain(); /* not tied to a shape: the ID reads, the loop, a skipped scan */
    msr(DAIF, daif);
    sysop("isb");
}

/* No stale scan of another core under this cpu's header, whatever the target leaves unwritten. */
static void res_reset(void)
{
    for (u32 i = 0; i < N_IDS; i++)
        res.id[i] = DEAD;
    for (u32 i = 0; i < N_REGS; i++)
        res.reg[i] = DEAD;
    res.loop = res.loop8 = 0;
    res.s2_run = false;
    res.sctlr = DEAD;
    for (u32 i = 0; i < S2P_NSHAPES; i++)
        for (u32 x = 0; x < S2P_NCTX; x++)
            res.row[i][x] = (struct s2probe_row){.r = DEAD, .w = DEAD, .vtcr = DEAD, .hcr = DEAD};
}

/* The debug core, the input service core, a dead or unknown core; the boot core is allowed. */
static bool cpu_refused(int cpu)
{
    return cpu < 0 || cpu >= MAX_CPUS || !smp_cpu_valid(cpu) || smp_cpu_reserved(cpu) ||
           (cpu != boot_cpu_idx && (!smp_is_alive(cpu) || cpu == input_core_cpu()));
}

/* Refusal, scan on the target and wait for it; 0 when res holds the scan of cpu, else -1 and the refusal text in out. */
static int scan_cpu(int cpu, enum scan_set set, char *out, u32 max)
{
    res_reset();
    if (cpu_refused(cpu)) {
        s2probe_put(out, max, 0, "cpuscan: cpu%d refused", cpu);
        return -1;
    }

    if (cpu == boot_cpu_idx) {
        cpuscan_core(set, 0, 0, 0);
    } else {
        smp_call4(cpu, cpuscan_core, set, 0, 0, 0);
        smp_wait(cpu);
        sysop("dmb ish"); /* smp_wait has no barrier after its last load: order the reads of res after it */
    }
    return 0;
}

int cpuscan_run(int cpu, char *out, u32 max)
{
    u32 len = 0;

    out[0] = 0;
    if (scan_cpu(cpu, SET_G0, out, max))
        return -1;

    len = s2probe_put(out, max, len,
              "cpuscan cpu=%d midr=0x%lx mpidr=0x%lx loop=%lu pfr0=0x%lx pfr1=0x%lx isar0=0x%lx isar1=0x%lx "
              "isar2=0x%lx mmfr0=0x%lx mmfr1=0x%lx mmfr2=0x%lx zfr0=0x%lx smfr0=0x%lx dfr0=0x%lx ctr=0x%lx "
              "clidr=0x%lx dczid=0x%lx loop8=%lu",
              cpu, res.id[ID_MIDR], res.id[ID_MPIDR], res.loop, res.id[ID_PFR0], res.id[ID_PFR1],
              res.id[ID_ISAR0], res.id[ID_ISAR1], res.id[ID_ISAR2], res.id[ID_MMFR0], res.id[ID_MMFR1],
              res.id[ID_MMFR2], res.id[ID_ZFR0], res.id[ID_SMFR0], res.id[ID_DFR0], res.id[ID_CTR],
              res.id[ID_CLIDR], res.id[ID_DCZID], res.loop8);
    if (!res.s2_run) {
        len = s2probe_put(out, max, len, "\ncpuscan cpu=%d s2shapes skipped sctlr_el12=0x%lx", cpu, res.sctlr);
    } else {
        for (u32 i = 0; i < S2P_FIRST_PROD_SET; i++) {
            const struct s2probe_row *row = &res.row[i][S2P_CTX_BARE];

            if (row->nobuild)
                len = s2probe_put(out, max, len, "\ns2shape cpu=%d shape=%s nobuild=%s", cpu,
                          s2probe_name((enum s2probe_shape)i), row->nobuild);
            else
                len = s2probe_put(out, max, len, "\ns2shape cpu=%d shape=%s r=0x%lx w=0x%lx", cpu,
                          s2probe_name((enum s2probe_shape)i), row->r, row->w);
        }
    }
    /* last, so the lines before it keep their place */
    s2probe_put(out, max, len,
        "\ncpuregs cpu=%d sctlr12=0x%lx tcr12=0x%lx hacr=0x%lx sprr=0x%lx c15_s6_0_7=0x%lx c15_s4_10_4=0x%lx "
        "c15_s6_14_6=0x%lx c15_s5_10_0=0x%lx c15_s1_7_5=0x%lx",
        cpu, res.sctlr, res.reg[REG_TCR12], res.reg[REG_HACR], res.reg[REG_SPRR], res.reg[REG_C15_S6_0_7],
        res.reg[REG_C15_S4_10_4], res.reg[REG_C15_S6_14_6], res.reg[REG_C15_S5_10_0], res.reg[REG_C15_S1_7_5]);
    return 0;
}

/* Clean+invalidate [p, p + n) to the point of coherency in every core's cache, line by line; plain cache maintenance. */
static void dc_civac_all(const void *p, size_t n)
{
    size_t line = 4UL << ((mrs(CTR_EL0) >> 16) & 0xf); /* CTR_EL0.DminLine */
    uintptr_t a = (uintptr_t)p & ~(line - 1), end = (uintptr_t)p + n;

    for (; a < end; a += line)
        dc_civac(a);
    sysop("dsb sy");
}

/*
 * The production table, built by the main core for 4k-prod-boot. A build writes the same descriptors to the same
 * memory as the run before, so memory (or a cache) that still held the previous run's table would let a walker that
 * does not see this core's writes translate anyway. So the table is zeroed and cleaned+invalidated first (dc civac,
 * dsb sy): afterwards no cache holds it and the point of coherency holds zeros. Then it is built, and NOT cleaned:
 * the descriptors exist only in this core's caches (dsb sy orders the stores). A target walker that snoops them
 * translates; one that reads memory instead of the main core's cache gets a level-1/2 translation fault (FST 0x05/0x06).
 * That is H6, and a cleaned table would hide it. A dirty line can still be evicted to memory by cache pressure before
 * the target walks, so a pass is strong but not conclusive. If the table is not 16 KiB aligned, the
 * PROD rows say so (nobuild=align). The allocation does not fail soft: dlmalloc and heapblock panic when the heap is
 * out of room (MALLOC_FAILURE_ACTION), so nobuild=alloc is the branch for an allocator that returns NULL and does not
 * occur on this heap.
 */
static void prod_prepare(void)
{
    if (!prod_s2)
        prod_s2 = memalign(SZ_16K, sizeof *prod_s2);
    prod_nobuild = NULL;
    if (!prod_s2) {
        prod_nobuild = "alloc";
        return;
    }
    memset(prod_s2, 0, sizeof *prod_s2);
    dc_civac_all(prod_s2, sizeof *prod_s2);
    if (!s2probe_build_prod(prod_s2, &prod_cfg)) {
        prod_nobuild = "align";
        return;
    }
    sysop("dsb sy");
}

int cpuscan_prod_run(int cpu, char *out, u32 max)
{
    out[0] = 0;
    if (!cpu_refused(cpu)) /* a refused core does not cost the 4.3 MiB allocation; scan_cpu says the refusal */
        prod_prepare();
    if (scan_cpu(cpu, SET_PROD, out, max))
        return -1;
    if (!res.s2_run)
        s2probe_put(out, max, 0, "cpuscan cpu=%d set=prod s2shapes skipped sctlr_el12=0x%lx", cpu, res.sctlr);
    else
        s2probe_format_prod(cpu, res.row, out, max);
    return 0;
}
