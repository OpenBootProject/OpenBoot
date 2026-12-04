/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The EL2 side of the guest's CPPC registers; see el2_cppc.h. Shim reason: Windows has no Apple DVFS driver; exit path: a native Windows
 * driver. Lock-free: cppc_model.c keeps every shared field atomic, cppc_ctr.c has its own per-vCPU lock and seqlock. */

#include "el2_cppc.h"
#include <stdio.h>
#include "adt.h"
#include "arm_cpu_regs.h"
#include "cpu_regs.h"
#include "cppc_ctr.h"
#include "cppc_model.h"
#include "cpuperf_psc.h"
#include "cpuperf_status.h"
#include "soc/t6050/cpuperf_t6050.h"
#include "el2_guest_cfg.h" /* el2_resume_elr */
#include "el2_mmio.h"
#include "el2_vcpu.h"
#include "string.h"
#include "utils.h"

static struct cppc_model g_model;
static struct cppc_ctrs g_ctrs;
static struct cpuperf_cppc_src g_src;
static bool g_ready;
static u32 g_reads, g_writes, g_retry;
static u32 g_ncpu;
static u8 g_cl_of[CPPC_MAX_CPUS];
_Static_assert(CPPC_MAX_CPUS == CPUPERF_STATUS_CPUS, "the status page holds one CPPC row per CPU of the window");
_Static_assert(CPPC_ACCT_N == 10 && CPPC_OSC_WORDS == 4, "the status page v6 arrays (cpuperf_status.h) hold 10 register slots and 4 _OSC words");

/* ---- clock: CNTPCT in ns (cppc_ctr.h ordering recipe) ---- */

static u64 ticks_to_ns(u64 ticks)
{
    u64 f = mrs(CNTFRQ_EL0);

    if (!f)
        return 0;
    return (ticks / f) * 1000000000ULL + (ticks % f) * 1000000000ULL / f;
}

/* writers' clock, called inside their critical section after seq went odd: dsb ish; isb; mrs */
static u64 ctr_clock_ns(void)
{
    sysop("dsb ish");
    sysop("isb");
    return ticks_to_ns(mrs(CNTPCT_EL0));
}

/* a reader's sample, taken before the seq loads: isb; mrs; isb */
static u64 sample_ns(void)
{
    u64 t;

    sysop("isb");
    t = mrs(CNTPCT_EL0);
    sysop("isb");
    return ticks_to_ns(t);
}

/* ---- the policy source ---- */

static u8 src_target(void *ctx, u32 cl, u8 guard_cap)
{
    (void)ctx;
    if (cl >= g_model.ncl)
        return CPUPERF_IDX_UNKNOWN;
    return cppc_cluster_target(&g_model, (u8)cl, guard_cap); /* CPPC_NO_TARGET == CPUPERF_IDX_UNKNOWN == 0xff */
}

static void src_applied(void *ctx, u32 cl, u8 idx, u64 now_ms)
{
    u32 mhz;

    (void)ctx;
    (void)now_ms;
    if (cl >= g_model.ncl)
        return;
    mhz = g_model.cl[cl].khz[idx < g_model.cl[cl].nstates ? idx : 0] / 1000u;
    for (u32 i = 0; i < g_ncpu; i++)
        if (g_cl_of[i] == cl)
            cppc_ctr_set_freq(&g_ctrs, (u8)i, mhz, 0); /* the installed clock supplies the time */
}

/* The vCPUs of cluster cl that are running guest code (EL2_VCPU_ON: not held in a WFI, not off), the way memdvfs counts them; the applier lifts a hw-limited cap when it drops. */
static u32 src_active(void *ctx, u32 cl)
{
    u32 n = 0;

    (void)ctx;
    for (u32 i = 0; i < g_ncpu && i < CPPC_MAX_CPUS; i++) {
        const struct el2_vcpu *v = el2_vcpu_ptr[i];

        if (g_cl_of[i] == cl && v && __atomic_load_n(&v->run, __ATOMIC_RELAXED) == EL2_VCPU_ON)
            n++;
    }
    return n;
}

static void src_guard(void *ctx, enum guard_mode mode, const u8 caps[4], s32 t_eff_mc, u64 now_ms)
{
    (void)ctx;
    cppc_guard_update(&g_model, (u32)mode, caps, t_eff_mc, now_ms);
}

static void src_snap(void *ctx, struct cpuperf_status *page)
{
    (void)ctx;
    page->cppc_present = 1;
    page->cppc_ncpu = g_ncpu;
    page->cppc_reads = __atomic_load_n(&g_reads, __ATOMIC_RELAXED);
    page->cppc_writes = __atomic_load_n(&g_writes, __ATOMIC_RELAXED);
    page->cppc_retry = __atomic_load_n(&g_retry, __ATOMIC_RELAXED);
    page->cppc_bad_access = __atomic_load_n(&g_model.ctr.bad_access, __ATOMIC_RELAXED);
    page->cppc_ro_writes = __atomic_load_n(&g_model.ctr.ro_writes, __ATOMIC_RELAXED);
    page->cppc_osc_n = __atomic_load_n(&g_model.acct.osc_n, __ATOMIC_RELAXED);
    for (u32 i = 0; i < 4; i++)
        page->cppc_osc_w[i] = __atomic_load_n(&g_model.acct.osc_w[i], __ATOMIC_RELAXED);
    for (u32 i = 0; i < CPPC_ACCT_N; i++) {
        page->cppc_reg_rd[i] = __atomic_load_n(&g_model.acct.rd[i], __ATOMIC_RELAXED);
        page->cppc_reg_wr[i] = __atomic_load_n(&g_model.acct.wr[i], __ATOMIC_RELAXED);
    }
    for (u32 c = 0; c < 4; c++)
        page->cppc_guaranteed[c] = c < g_model.ncl ? __atomic_load_n(&g_model.guaranteed_mhz[c], __ATOMIC_RELAXED) : 0;
    for (u32 i = 0; i < CPPC_MAX_CPUS; i++) {
        const struct cppc_cpu *u = &g_model.cpu[i];
        u32 pl = __atomic_load_n(&u->perf_limited, __ATOMIC_ACQUIRE);

        if (i >= g_ncpu) {
            page->cppc_cluster[i] = 0xff;
            page->cppc_desired[i] = page->cppc_min[i] = page->cppc_max[i] = page->cppc_flags[i] = 0;
            continue;
        }
        page->cppc_cluster[i] = u->cluster;
        page->cppc_desired[i] = __atomic_load_n(&u->desired, __ATOMIC_RELAXED);
        page->cppc_min[i] = __atomic_load_n(&u->minimum, __ATOMIC_RELAXED);
        page->cppc_max[i] = __atomic_load_n(&u->maximum, __ATOMIC_RELAXED);
        page->cppc_flags[i] = (__atomic_load_n(&u->enable, __ATOMIC_RELAXED) & 1u) | ((pl & CPPC_PL_DESIRED) ? 2u : 0u) |
                              ((pl & CPPC_PL_MINIMUM) ? 4u : 0u);
    }
}

const struct cpuperf_cppc_src *el2_cppc_src(void)
{
    return g_ready ? &g_src : NULL;
}

/* ---- prepare ---- */

static bool cpu_cluster_of(u32 cpu, u8 *out)
{
    char path[24];
    u32 id = 0;
    int node;

    if (!adt)
        return false;
    snprintf(path, sizeof path, "/cpus/cpu%u", cpu);
    node = adt_path_offset(adt, path);
    if (node < 0 || ADT_GETPROP(adt, node, "cluster-id", &id) < 0 || id >= CPUPERF_NCLUSTERS)
        return false;
    *out = (u8)id;
    return true;
}

void el2_cppc_prepare(u32 guest_cpus)
{
    struct cppc_cluster cl[CPUPERF_NCLUSTERS];
    u32 nominal[CPPC_MAX_CPUS], f[CPPC_MAX_CPUS];

    g_ready = false;
    g_ncpu = guest_cpus > CPPC_MAX_CPUS ? CPPC_MAX_CPUS : guest_cpus;
    memset(cl, 0, sizeof cl);
    for (u32 c = 0; c < CPUPERF_NCLUSTERS; c++) {
        const struct cpuperf_cluster_desc *d = &cpuperf_t6050[c];
        u8 top = d->is_p ? EL2_CPPC_MAX_IDX_P : EL2_CPPC_MAX_IDX_M;

        cl[c].nstates = (u8)(top + 1u);
        cl[c].ceil_idx = cl[c].max_idx = top; /* Nominal = Highest, as the SSDT builder advertises (CeilingIndex) */
        cl[c].guar_idx = EL2_CPPC_GUARANTEED_IDX;
        memcpy(cl[c].khz, d->khz, (top + 1u) * sizeof(u32));
    }
    for (u32 i = 0; i < g_ncpu; i++) {
        if (!cpu_cluster_of(i, &g_cl_of[i])) {
            printf("cppc: cpu%u has no cluster-id in the ADT: window not served\n", i);
            return;
        }
    }
    cppc_model_init(&g_model, cl, CPUPERF_NCLUSTERS, g_cl_of, (u8)g_ncpu);
    for (u32 i = 0; i < g_ncpu; i++) {
        const struct cpuperf_cluster_desc *d = &cpuperf_t6050[g_cl_of[i]];
        u64 psc = read64(d->psc_pa);
        u64 low = psc & PSC_IDX;
        u32 idx = low >= 2 && low <= (u64)d->nstates + 1u ? (u32)(low - 2u) : 0;

        nominal[i] = cppc_nominal(&g_model.cl[g_cl_of[i]]);
        f[i] = d->khz[idx] / 1000u;
    }
    cppc_ctr_init(&g_ctrs, (u8)g_ncpu, nominal, f, ctr_clock_ns());
    cppc_ctr_set_clock(&g_ctrs, ctr_clock_ns);
    g_src = (struct cpuperf_cppc_src){NULL, src_target, src_applied, src_guard, src_snap, src_active};
    __atomic_thread_fence(__ATOMIC_RELEASE);
    g_ready = true;
    printf("cppc: window 0x%lx size 0x%lx, %u cpus, highest M %u P %u MHz, guaranteed M %u P %u MHz\n", (u64)CPPC_WIN_BASE,
           (u64)CPPC_WIN_SIZE, g_ncpu, cppc_highest(&g_model.cl[0]), cppc_highest(&g_model.cl[2]), g_model.guaranteed_mhz[0],
           g_model.guaranteed_mhz[2]);
}

/* ---- the trap ---- */

enum el2_vgic_abort_result el2_cppc_handle_dabort(struct el2_frame *f)
{
    struct el2_mmio_access acc;
    u64 ipa, val = 0;
    int rc = CPPC_OK;

    if (!el2_mmio_decode(f->esr, &acc))
        return EL2_VGIC_NOT_MINE;
    if (!el2_abort_ipa(f, &ipa))
        return EL2_VGIC_GUEST_FAULT; /* the stage-1 fault belongs to the guest */
    if (ipa < CPPC_WIN_BASE || ipa >= CPPC_WIN_BASE + CPPC_WIN_SIZE)
        return EL2_VGIC_NOT_MINE;
    if (!g_ready) { /* the record declared the window but the model could not be built: read as zero, writes ignored */
        if (!acc.write && acc.rt != 31)
            f->x[acc.rt] = 0;
        f->elr = el2_resume_elr(f->esr, f->elr);
        return EL2_VGIC_EMULATED;
    }
    if (acc.write) {
        val = acc.rt == 31 ? 0 : f->x[acc.rt] & (acc.size >= 8 ? ~0ULL : (1ULL << (8 * acc.size)) - 1);
        if (cppc_reg_write(&g_model, (u32)(ipa - CPPC_WIN_BASE), acc.size, val) == CPPC_OK)
            cppc_acct_note(&g_model, (u32)(ipa - CPPC_WIN_BASE), acc.size, true);
        __atomic_fetch_add(&g_writes, 1u, __ATOMIC_RELAXED);
    } else {
        u64 now = sample_ns(); /* before the counter block's seq is loaded */

        rc = cppc_reg_read(&g_model, &g_ctrs, now, (u32)(ipa - CPPC_WIN_BASE), acc.size, &val);
        if (rc == CPPC_RETRY) {
            __atomic_fetch_add(&g_retry, 1u, __ATOMIC_RELAXED);
            return EL2_VGIC_EMULATED; /* ELR stays: the guest re-executes the load */
        }
        __atomic_fetch_add(&g_reads, 1u, __ATOMIC_RELAXED);
        if (rc == CPPC_OK)
            cppc_acct_note(&g_model, (u32)(ipa - CPPC_WIN_BASE), acc.size, false);
        else
            val = 0; /* a width or alignment the model refuses reads as zero; the guest is not faulted */
        if (acc.rt != 31)
            f->x[acc.rt] = el2_mmio_extend(val, acc.size, acc.sign_extend, acc.wide);
    }
    f->elr = el2_resume_elr(f->esr, f->elr); /* the one load/store is done: step past it */
    return EL2_VGIC_EMULATED;
}

void el2_cppc_wfi_enter(u32 cpu)
{
    if (g_ready)
        cppc_ctr_wfi_enter(&g_ctrs, (u8)cpu, 0);
}

void el2_cppc_wfi_exit(u32 cpu)
{
    if (g_ready)
        cppc_ctr_wfi_exit(&g_ctrs, (u8)cpu, 0);
}
