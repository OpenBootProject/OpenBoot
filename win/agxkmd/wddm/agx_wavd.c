// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxkmd node 1 = AVD (AVD-WDDM.md B1): WDDM glue of the video decode engine, see agx_wavd.h.
 *
 * Model (B1 part 1):
 *  - Platform: GPU0 _DSM function 4 (B0) names the windows, the three INTIDs and the firmware region; the AVD lines are the last three _CRS interrupts and
 *    the windows follow them (agx_avd_crs_pick). The windows are mapped here (as avdkmd did), plus the PMGR page of AVD_SYS / FAB1_SOC, which is not a
 *    _CRS resource. The firmware region is copied once into nonpaged pool, checked (size, vectors, sha256 allowlist) and never read again (D7).
 *  - One worker thread owns the avdkmd core (struct avd_dev): every register access of the core, every power change and every M3 command runs on it.
 *    Node-1 jobs (SubmitCommandVirtual) and the self-test escape requests are serialised through it. Power: the cold sequence (T3.2) before the first job
 *    that needs the hardware, power-off AGX_AVD_IDLE_MS after the last one (agx_avd_pm).
 *  - Completion: the core's reply wait sleeps in ops.wait_irq; the ISR (AIC 2418 = the outbox line) masks the RX source at the device (level line) and
 *    queues the DPC, the DPC sets the event; the worker re-reads the outbox (polling fallback: 1 ms slices when no interrupt arrives). Counters prove
 *    which path completed each frame (avd_dev irq_replies / poll_replies).
 *  - Node-1 fences are their own sequence (agx_avd_q): DMA_COMPLETED / DMA_PREEMPTED carry NodeOrdinal 1; reset of node 1 never touches node 0.
 *  - B1 part 2: node-1 H.264 decode jobs from user mode (agx_avd_abi.h 1b) on the dart-avd0 MIRROR of the submitting process's GPU VA space
 *    (avd/agx_avd_mirror.c): one t8110 3-level tree per process with a node-1 user context, built from the process's extents (agx_vmap) at its first
 *    node-1 context and kept in step by agx_wddm_pb_update (agx_wavd_proc_sync, mm_mutex held), plus the kernel range (fp + 15 VP FIFOs, the same pages in
 *    every tree). Per-process trees, not one shared tree: isolation is structural (another process's pages are never in the bound tree), an unmap of a
 *    process that is not bound needs no hardware access, and a switch costs 3 TTBR writes + a flush between two jobs (one job in the M3 at a time).
 *    Every hardware access stays on the worker: the TLB of SIDs 0-2 is flushed before every kick (and the tree rebound after a power-on, a self-test or a
 *    process switch); pb_update only edits the tree (leaf tables are never freed while the tree lives, so the DART never walks freed memory).
 *    Per job: layout parse, fp assembled in the kernel fp buffer with the KMD-owned fields, validation against the process's extents under mm_mutex
 *    (avdkmd's safety rule: nothing unchecked reaches the M3), cache maintenance of the bitstream and the BEFORE ranges, kick, reply, AFTER ranges, status
 *    record written through the process's mapping as it is then.
 *    The self-test escape runs avdkmd's kernel-owned decode IOCTLs (A3 / DECODE_SEQ / VP9 / AV1 blobs, unchanged) on the worker. */
#include "agx_wavd.h" /* ntddk.h first: ntstrsafe.h needs its STATUS_* */
#include <ntstrsafe.h>
#include "agx_crumb.h"
#include "core/avd_core.h"
#include "agx_avd_mirror.h"
#include "agx_m2.h" /* struct agx_vmap (the process extents the mirror follows) */

#define WAVD_TAG 'dvAx'
#define WAVD_MAX_ALLOCS 192
#define WAVD_STORM_LIMIT 20000
#define WAVD_HUNG_MS 500

struct wavd_alloc {
    PVOID raw;
    SIZE_T raw_bytes;
    PVOID va;
    SIZE_T bytes;
};

struct wavd_esc {
    ULONG ioctl;
    void *in;
    ULONG in_len;
    void *out;
    ULONG out_cap;
    ULONG out_len;   /* set by the worker */
    ULONG avd_status;
    NTSTATUS st;
};

/* B1 part 2: one per DXGK process with a node-1 user context (AGX_PROCESS.avd). Lifetime: one reference held by the process (dropped at DestroyProcess),
 * one per queued job; the last put hands it to the worker, which unbinds it from dart-avd0 if it is bound and frees the tree (zombie list). After
 * agx_wavd_stop the struct is an orphan (tree freed, no owner): DestroyProcess frees it, a CreateContext of a restarted adapter rebuilds its tree. */
struct wavd_proc {
    LIST_ENTRY link;            /* w->procs, under w->lock */
    struct agx_wavd *owner;     /* NULL = orphan */
    struct agx_avd_mtree t;
    BOOLEAN tree_ok;
    BOOLEAN dead;               /* DestroyProcess ran (set under the adapter's mm_mutex): vm must not be read any more */
    volatile LONG ref;
    const struct agx_vmap *vm;  /* the process's extents (AGX_PROCESS.vm; read only under mm_mutex) */
    struct wavd_proc *zombie_next;
    ULONG jobs, syncs, flush_marks;
};

/* a queued node-1 job: the private data copy, with the process it came from */
struct wavd_job {
    struct wavd_proc *pr;
    UINT len;
    UCHAR data[1];
};

struct agx_wavd {
    const DXGKRNL_INTERFACE *dxgk;
    agx_os *log;
    struct agx_avd_plat plat;
    struct agx_avd_crs crs;
    volatile UCHAR *pmgr, *avd, *dkey;
    UCHAR *fw;
    struct avd_dev core;
    struct avd_result res;
    struct wavd_alloc allocs[WAVD_MAX_ALLOCS];
    volatile LONG unmapped;
    KSPIN_LOCK lock; /* q, pm, preempt / reset state */
    struct agx_avd_q q;
    struct agx_avd_pm pm;
    ULONG gen;       /* bumped by every reset: a job taken before it is not reported */
    BOOLEAN preempt_pending;
    UINT preempt_fence;
    ULONGLONG run_t0_ms;
    BOOLEAN running;
    KEVENT work_ev, irq_ev, done_ev, reset_ev; /* done_ev: escape requests (one at a time, esc_busy); reset_ev: engine resets */
    HANDLE thread_h;
    PKTHREAD thread;
    volatile LONG stop, reset_req, storm_req, off_req, warm_req;
    volatile LONG hw_live;
    volatile LONG irq_pending;
    volatile LONG esc_busy;
    struct wavd_esc *volatile esc;
    /* counters (escape STATUS) */
    volatile LONG isr_calls, isr_out, isr_dart, isr_unclaimed;
    ULONG dart_err, dart_lo, dart_hi;
    ULONG jobs_done, jobs_nop, jobs_refused, preempts, resets;
    /* AVD.md "B2 fix 2": the running job has reached the M3 (under lock). Before that (parse, cold power-on: the ADS wait alone is up to 5 s) a preemption
     * drops it like a queued job and answers DMA_PREEMPTED at once, so dxgkrnl's preemption / TDR clock never waits on a power-on. */
    BOOLEAN run_on_hw;
    ULONG preempt_cancels, warmups;
    ULONG last_why, last_why_fence; /* the last refused job (escape STATUS msg) */
    struct agx_avd_req drop[AGX_AVD_Q_MAX + 1]; /* preempt / reset scratch, under lock */
    /* B1 part 2: the mirror */
    struct agx_wavd_mm mm;
    BOOLEAN mm_ok;
    struct agx_avd_mops mops;
    LIST_ENTRY procs;                  /* under lock */
    struct wavd_proc *zombies;         /* under lock; freed by the worker */
    UCHAR *kfp;                        /* kernel fp buffer (AGX_AVD_KFP_BYTES, write-combined) */
    u64 kfp_pa, kfifo_pa[AGX_AVD_KFIFO_N];
    void *kfifo[AGX_AVD_KFIFO_N];
    BOOLEAN kbuf_ok;
    u32 dirty_head, dirty_wu;
    struct wavd_proc *bound;           /* the tree in dart-avd0's TTBRs (worker only) */
    ULONG pw_gen, bound_gen, tun_gen;  /* power-on generation; the one the binding / the DART tunables were made in */
    BOOLEAN job_hw_lost;               /* the last job's core call restored power itself (timeout): pm_done(hw_lost) */
    ULONG dec_ok, dec_failed, dec_refused, dec_timeout, dec_fatal, binds, switches, mirror_procs, mirror_nomem;
    struct avd_mframe mf;
};

static ULONGLONG wavd_now_ms(void) { return KeQueryInterruptTime() / 10000ull; }

/* ---- register access (the core's allow-list R2 already limits it to these three windows) ---- */

static volatile UCHAR *wavd_resolve(struct agx_wavd *w, ULONGLONG pa)
{
    if (pa >= AGX_AVD_PMGR_PAGE && pa + 4 <= AGX_AVD_PMGR_PAGE + PAGE_SIZE && w->pmgr)
        return w->pmgr + (pa - AGX_AVD_PMGR_PAGE);
    if (pa >= AVD_B && pa + 4 <= AVD_B + AVD_SPAN && w->avd)
        return w->avd + (pa - AVD_B);
    if (pa >= AVD_DKEY && pa + 4 <= AVD_DKEY + AVD_DKEY_SPAN && w->dkey)
        return w->dkey + (pa - AVD_DKEY);
    InterlockedIncrement(&w->unmapped);
    return NULL;
}

static u32 op_rd32(void *ctx, u64 pa)
{
    volatile UCHAR *p = wavd_resolve((struct agx_wavd *)ctx, pa);
    return p ? READ_REGISTER_ULONG((volatile ULONG *)p) : 0;
}

static void op_wr32(void *ctx, u64 pa, u32 v)
{
    volatile UCHAR *p = wavd_resolve((struct agx_wavd *)ctx, pa);
    if (p)
        WRITE_REGISTER_ULONG((volatile ULONG *)p, v);
}

static void op_delay_us(void *ctx, u32 us)
{
    UNREFERENCED_PARAMETER(ctx);
    if (us <= 1000) {
        KeStallExecutionProcessor(us);
    } else {
        LARGE_INTEGER t;
        t.QuadPart = -(LONGLONG)us * 10;
        (void)KeDelayExecutionThread(KernelMode, FALSE, &t);
    }
}

static u64 op_now_us(void *ctx)
{
    LARGE_INTEGER f, t;
    UNREFERENCED_PARAMETER(ctx);
    t = KeQueryPerformanceCounter(&f);
    return (u64)t.QuadPart / (u64)f.QuadPart * 1000000ull + (u64)t.QuadPart % (u64)f.QuadPart * 1000000ull / (u64)f.QuadPart;
}

/* DMA memory exactly as avdkmd (hardware-proven A3..AV1): contiguous, below 2^42, write-combined (no cache maintenance, dsb before the doorbell), PA 16 KiB aligned */
static void *op_dma_alloc(void *ctx, u32 bytes, u64 *pa)
{
    struct agx_wavd *w = ctx;
    PHYSICAL_ADDRESS lo, hi, bnd;
    SIZE_T raw = (SIZE_T)bytes + 0x4000, i;
    PVOID p;
    ULONGLONG pa_raw, pa_al;
    struct wavd_alloc *a = NULL;
    volatile ULONGLONG *z;
    KIRQL irql;
    if (!bytes || (bytes & 0x3fff))
        return NULL;
    KeAcquireSpinLock(&w->lock, &irql); /* B1 part 2: CreateContext (the kernel fp / FIFO buffers) and the worker allocate concurrently: claim the slot under the lock */
    for (i = 0; i < WAVD_MAX_ALLOCS; i++)
        if (!w->allocs[i].raw) {
            a = &w->allocs[i];
            a->raw = (PVOID)(ULONG_PTR)1; /* claimed */
            break;
        }
    KeReleaseSpinLock(&w->lock, irql);
    if (!a)
        return NULL;
    lo.QuadPart = 0;
    hi.QuadPart = (1ll << 42) - 1;
    bnd.QuadPart = 0;
    p = MmAllocateContiguousMemorySpecifyCache(raw, lo, hi, bnd, MmWriteCombined);
    if (!p) {
        a->raw = NULL;
        return NULL;
    }
    pa_raw = (ULONGLONG)MmGetPhysicalAddress(p).QuadPart;
    pa_al = (pa_raw + 0x3fff) & ~0x3fffull;
    if (pa_al + bytes > (1ull << 42)) {
        MmFreeContiguousMemorySpecifyCache(p, raw, MmWriteCombined);
        a->raw = NULL;
        return NULL;
    }
    for (z = (volatile ULONGLONG *)p, i = 0; i < raw / 8; i++)
        z[i] = 0;
    a->raw = p;
    a->raw_bytes = raw;
    a->va = (PUCHAR)p + (pa_al - pa_raw);
    a->bytes = bytes;
    *pa = pa_al;
    return a->va;
}

static void op_dma_free(void *ctx, void *va, u32 bytes)
{
    struct agx_wavd *w = ctx;
    SIZE_T i;
    UNREFERENCED_PARAMETER(bytes);
    for (i = 0; i < WAVD_MAX_ALLOCS; i++)
        if (w->allocs[i].raw && w->allocs[i].va == va) {
            MmFreeContiguousMemorySpecifyCache(w->allocs[i].raw, w->allocs[i].raw_bytes, MmWriteCombined);
            w->allocs[i].va = NULL;
            w->allocs[i].raw_bytes = 0;
            w->allocs[i].bytes = 0;
            KeMemoryBarrier();
            w->allocs[i].raw = NULL; /* the slot is free only now */
            return;
        }
}

static void op_dsb(void *ctx)
{
    UNREFERENCED_PARAMETER(ctx);
    __dsb(0xF);
}

static u32 op_wait_irq(void *ctx, u32 us)
{
    struct agx_wavd *w = ctx;
    LARGE_INTEGER t;
    t.QuadPart = -(LONGLONG)us * 10;
    return KeWaitForSingleObject(&w->irq_ev, Executive, KernelMode, FALSE, &t) == STATUS_SUCCESS ? 1u : 0u;
}

static BOOLEAN wavd_noop_sync(PVOID ctx)
{
    UNREFERENCED_PARAMETER(ctx);
    return TRUE;
}

/* the ISR may read AVD registers only while hw_live; clearing it and passing through the interrupt lock once guarantees no ISR is inside an access */
static void wavd_live_off(struct agx_wavd *w)
{
    BOOLEAN ret = FALSE;
    if (InterlockedExchange(&w->hw_live, 0) == 0)
        return;
    (void)w->dxgk->DxgkCbSynchronizeExecution(w->dxgk->DeviceHandle, wavd_noop_sync, NULL, 0, &ret);
}

static void op_pre_power_off(void *ctx) { wavd_live_off((struct agx_wavd *)ctx); }

/* ---- fences (DIRQL thunk through DxgkCbSynchronizeExecution, as the 3D path) ---- */

struct wavd_note {
    struct agx_wavd *w;
    UINT fence, last;
    BOOLEAN preempted;
};

static BOOLEAN wavd_note_thunk(PVOID ctx)
{
    struct wavd_note *n = ctx;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA d;
    RtlZeroMemory(&d, sizeof(d));
    if (n->preempted) {
        d.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
        d.DmaPreempted.PreemptionFenceId = n->fence;
        d.DmaPreempted.LastCompletedFenceId = n->last;
        d.DmaPreempted.NodeOrdinal = AGX_AVD_NODE;
        d.DmaPreempted.EngineOrdinal = 0;
    } else {
        d.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
        d.DmaCompleted.SubmissionFenceId = n->fence;
        d.DmaCompleted.NodeOrdinal = AGX_AVD_NODE;
        d.DmaCompleted.EngineOrdinal = 0;
    }
    n->w->dxgk->DxgkCbNotifyInterrupt(n->w->dxgk->DeviceHandle, &d);
    n->w->dxgk->DxgkCbQueueDpc(n->w->dxgk->DeviceHandle);
    return TRUE;
}

static void wavd_notify(struct agx_wavd *w, UINT fence, BOOLEAN preempted, UINT last)
{
    struct wavd_note n;
    BOOLEAN ret = FALSE;
    n.w = w;
    n.fence = fence;
    n.last = last;
    n.preempted = preempted;
    (void)w->dxgk->DxgkCbSynchronizeExecution(w->dxgk->DeviceHandle, wavd_note_thunk, &n, 0, &ret);
}

/* ---- power ---- */

static void wavd_power_off(struct agx_wavd *w, const char *why)
{
    KIRQL irql;
    w->bound = NULL;
    wavd_live_off(w);
    if (w->core.state != AVD_S_NEW || w->core.have_ps0 || w->core.have_fab0)
        (void)avd_power_restore(&w->core, &w->res);
    KeAcquireSpinLock(&w->lock, &irql);
    agx_avd_pm_off(&w->pm);
    KeReleaseSpinLock(&w->lock, irql);
    agx_log(w->log, "agxkmd avd: power off (%s): %s\n", why, w->res.msg);
}

/* T3.2 cold sequence (avdctl `all`): power read / on, identity, init, firmware from the nonpaged copy, M3 start, start command */
static BOOLEAN wavd_power_on(struct agx_wavd *w)
{
    struct avd_dev *d = &w->core;
    u32 s;
    const char *step = "power-read";
    KIRQL irql;
    BOOLEAN ok = FALSE;
    if (d->state == AVD_S_STARTED && d->avd_ok)
        return TRUE;
    if (d->state > AVD_S_POWERED)
        (void)avd_power_restore(d, &w->res); /* a half-done sequence (an escape step run): back to the start */
    if ((s = avd_power_read(d, &w->res)) != AVD_ST_OK)
        goto out;
    step = "power-on";
    if ((s = avd_power_on(d, &w->res)) != AVD_ST_OK)
        goto out;
    InterlockedExchange(&w->hw_live, 1); /* AVD_SYS actual == 0xf: the ISR may read the outbox from here (mcpu_start enables the RX source) */
    step = "identity";
    if ((s = avd_identity(d, &w->res)) != AVD_ST_OK)
        goto out;
    step = "init";
    if ((s = avd_init(d, &w->res)) != AVD_ST_OK)
        goto out;
    step = "fw-load";
    if ((s = avd_fw_load(d, w->fw, AGX_AVD_FW_SIZE, &w->res)) != AVD_ST_OK)
        goto out;
    step = "mcpu-start";
    if ((s = avd_mcpu_start(d, &w->res)) != AVD_ST_OK)
        goto out;
    step = "start-cmd";
    if ((s = avd_start_cmd(d, &w->res)) != AVD_ST_OK)
        goto out;
    ok = TRUE;
out:
    if (!ok) {
        agx_log(w->log, "agxkmd avd: cold sequence failed at %s: status %u step %u (%s)\n", step, (unsigned)s, (unsigned)w->res.step, w->res.msg);
        if (!d->avd_ok)
            wavd_live_off(w);
    } else {
        w->pw_gen++; /* a fresh dart-avd0: the next node-1 job binds its tree (and the DART tunables) again */
        agx_log(w->log, "agxkmd avd: powered on, M3 started (start command round trip ok)\n");
    }
    KeAcquireSpinLock(&w->lock, &irql);
    agx_avd_pm_powered(&w->pm, ok, wavd_now_ms());
    KeReleaseSpinLock(&w->lock, irql);
    return ok;
}

/* ---- the self-test IOCTLs (avdkmd's, on kernel-owned buffers) ---- */

static void wavd_pm_sync(struct agx_wavd *w)
{
    KIRQL irql;
    KeAcquireSpinLock(&w->lock, &irql);
    if (w->core.state == AVD_S_STARTED && w->pm.st != AGX_AVD_PW_ON)
        agx_avd_pm_powered(&w->pm, TRUE, wavd_now_ms());
    else if (w->core.state < AVD_S_POWERED && w->pm.st == AGX_AVD_PW_ON)
        agx_avd_pm_off(&w->pm);
    else
        w->pm.last_ms = wavd_now_ms();
    KeReleaseSpinLock(&w->lock, irql);
}

static void wavd_run_esc(struct agx_wavd *w, struct wavd_esc *e)
{
    struct avd_dev *d = &w->core;
    struct avd_result *r = (struct avd_result *)e->out;
    e->st = STATUS_SUCCESS;
    e->avd_status = 0xffffffffu;
    switch (e->ioctl) {
    case 0: /* AGX_AVD_ESC_OP_POWER_ON */
        (void)wavd_power_on(w);
        e->avd_status = w->res.status;
        wavd_pm_sync(w);
        return;
    case IOCTL_AVD_POWER_READ: e->avd_status = avd_power_read(d, r); break;
    case IOCTL_AVD_POWER_ON:
        e->avd_status = avd_power_on(d, r);
        if (d->avd_ok)
            InterlockedExchange(&w->hw_live, 1);
        break;
    case IOCTL_AVD_IDENTITY: e->avd_status = avd_identity(d, r); break;
    case IOCTL_AVD_INIT: e->avd_status = avd_init(d, r); break;
    case IOCTL_AVD_FW_LOAD: e->avd_status = avd_fw_load(d, w->fw, AGX_AVD_FW_SIZE, r); break;
    case IOCTL_AVD_MCPU_START: e->avd_status = avd_mcpu_start(d, r); break;
    case IOCTL_AVD_START_CMD: e->avd_status = avd_start_cmd(d, r); break;
    case IOCTL_AVD_POWER_RESTORE:
        wavd_live_off(w);
        e->avd_status = avd_power_restore(d, r);
        break;
    default: {
        /* decodes: the cold sequence first (the IRQ path is armed by it), then the avdkmd sequence call */
        if (d->state != AVD_S_STARTED && !wavd_power_on(w)) {
            RtlCopyMemory(e->out, &w->res, sizeof(w->res));
            e->avd_status = w->res.status ? w->res.status : AVD_ST_POWER;
            e->out_len = sizeof(struct avd_result);
            return;
        }
        if (e->ioctl == IOCTL_AVD_DECODE) {
            struct avd_dec_job job;
            struct avd_dec_out *o = e->out;
            if (avd_dec_split(e->in, e->in_len, &job) != 0) {
                e->st = STATUS_INVALID_PARAMETER;
                return;
            }
            e->avd_status = avd_decode(d, &job, o, (u8 *)(o + 1));
            e->out_len = (ULONG)(sizeof(*o) + o->nv12_bytes);
        } else {
            struct avd_seq_out *o = e->out;
            if (e->ioctl == IOCTL_AVD_DECODE_SEQ) {
                struct avd_seq_job job;
                if (avd_seq_split(e->in, e->in_len, &job) != 0) {
                    e->st = STATUS_INVALID_PARAMETER;
                    return;
                }
                e->avd_status = avd_decode_seq(d, &job, o, (u8 *)(o + 1));
            } else if (e->ioctl == IOCTL_AVD_DECODE_VP9) {
                struct avd_v9_job job;
                if (avd_v9_split(e->in, e->in_len, &job) != 0) {
                    e->st = STATUS_INVALID_PARAMETER;
                    return;
                }
                e->avd_status = avd_decode_vp9(d, &job, o, (u8 *)(o + 1));
            } else {
                struct avd_a1_job job;
                if (avd_a1_split(e->in, e->in_len, &job) != 0) {
                    e->st = STATUS_INVALID_PARAMETER;
                    return;
                }
                e->avd_status = avd_decode_av1(d, &job, o, (u8 *)(o + 1));
            }
            e->out_len = (ULONG)(sizeof(*o) + (ULONGLONG)o->nframes_done * o->bytes_per_frame);
        }
        if (e->out_len > e->out_cap)
            e->out_len = e->out_cap;
        wavd_pm_sync(w);
        agx_log(w->log, "agxkmd avd: self-test ioctl 0x%lx status %lu; replies by interrupt %u, by poll %u (wakes %u, timeouts %u)\n", e->ioctl, e->avd_status, d->irq_replies,
                d->poll_replies, d->irq_wakes, d->irq_timeouts);
        return;
    }
    }
    if (d->avd_ok && !w->hw_live)
        InterlockedExchange(&w->hw_live, 1); /* a step sequence run by hand (avdctl all): the ISR must be able to claim the outbox once mcpu-start enables RX */
    e->out_len = sizeof(struct avd_result);
    wavd_pm_sync(w);
}

/* ---- the worker ---- */

static void wavd_proc_put(struct agx_wavd *w, struct wavd_proc *pr);
static void wavd_proc_put_locked(struct agx_wavd *w, struct wavd_proc *pr);

/* locked = the caller holds w->lock (preempt / reset / stop drop the queue under it): the last reference must then not take the lock again
 * (AVDDDI-REVIEW: a spin-lock recursion at DISPATCH when DestroyProcess had already dropped the process's own reference) */
static void wavd_free_req(struct agx_wavd *w, struct agx_avd_req *r, BOOLEAN locked)
{
    if (r->payload && r->kind != 0xffffffffu) {
        struct wavd_job *j = r->payload;
        if (j->pr) {
            if (locked)
                wavd_proc_put_locked(w, j->pr);
            else
                wavd_proc_put(w, j->pr);
        }
        ExFreePoolWithTag(r->payload, WAVD_TAG);
    }
    r->payload = NULL;
}

/* ---- B1 part 2: the mirror ---- */

/* table pages: 16 KiB, contiguous, write-combined, below 2^42; a 16 KiB block that may not cross a 16 KiB boundary is 16 KiB aligned */
static u64 *mt_tbl_alloc(void *ctx, u64 *pa)
{
    PHYSICAL_ADDRESS lo, hi, bnd;
    PVOID p;
    UNREFERENCED_PARAMETER(ctx);
    lo.QuadPart = 0;
    hi.QuadPart = (1ll << 42) - 1;
    bnd.QuadPart = 0x4000;
    p = MmAllocateContiguousMemorySpecifyCache(0x4000, lo, hi, bnd, MmWriteCombined);
    if (!p)
        return NULL;
    RtlZeroMemory(p, 0x4000);
    *pa = (u64)MmGetPhysicalAddress(p).QuadPart;
    return (u64 *)p;
}
static void mt_tbl_free(void *ctx, u64 *va, u64 pa)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(pa);
    MmFreeContiguousMemorySpecifyCache(va, 0x4000, MmWriteCombined);
}
static void *mt_mem_alloc(void *ctx, size_t bytes)
{
    UNREFERENCED_PARAMETER(ctx);
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes, WAVD_TAG); /* zeroed */
}
static void mt_mem_free(void *ctx, void *p, size_t bytes)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(bytes);
    ExFreePoolWithTag(p, WAVD_TAG);
}

/* the kernel range's pages (once per adapter start; PASSIVE) */
static BOOLEAN wavd_kbuf(struct agx_wavd *w)
{
    u32 i;
    if (w->kbuf_ok)
        return TRUE;
    if (!w->kfp)
        w->kfp = op_dma_alloc(w, AGX_AVD_KFP_BYTES, &w->kfp_pa);
    for (i = 0; i < AGX_AVD_KFIFO_N && w->kfp; i++)
        if (!w->kfifo[i] && !(w->kfifo[i] = op_dma_alloc(w, AGX_AVD_KFIFO_BYTES, &w->kfifo_pa[i])))
            break;
    w->kbuf_ok = w->kfp && i == AGX_AVD_KFIFO_N;
    w->dirty_head = w->dirty_wu = 0;
    if (!w->kbuf_ok)
        agx_log(w->log, "agxkmd avd: kernel fp / FIFO buffers (16.5 MiB write-combined) could not be allocated: node-1 decode jobs are refused\n");
    return w->kbuf_ok;
}

/* the tree of pr from its extents: kernel range + every extent; mm_mutex held */
static BOOLEAN wavd_tree_build(struct agx_wavd *w, struct wavd_proc *pr)
{
    unsigned i;
    int ch = 0, bad = 0;
    if (agx_avd_mt_init(&pr->t, &w->mops) != 0)
        return FALSE;
    bad |= agx_avd_mt_map_kernel(&pr->t, AGX_AVD_KVA_FP, w->kfp_pa, AGX_AVD_KFP_BYTES);
    for (i = 0; i < AGX_AVD_KFIFO_N; i++)
        bad |= agx_avd_mt_map_kernel(&pr->t, AGX_AVD_KVA_FIFO(i), w->kfifo_pa[i], AGX_AVD_KFIFO_BYTES);
    if (bad) {
        agx_avd_mt_fini(&pr->t);
        return FALSE;
    }
    for (i = 0; i < pr->vm->n; i++)
        if (agx_avd_mt_sync(&pr->t, pr->vm->e[i].va, pr->vm->e[i].bytes, agx_avd_vmap_find, (void *)pr->vm, &ch) != 0)
            w->mirror_nomem++;
    pr->tree_ok = TRUE;
    agx_log(w->log, "agxkmd avd: process mirror %p built: %u extents, %llu pages of 16 KiB, %u table pages (partial pages not mirrored: %llu)\n", (void *)pr, pr->vm->n,
            (unsigned long long)pr->t.npages, pr->t.ntables, (unsigned long long)pr->t.n_part);
    return TRUE;
}

/* worker (or stop, AVD off): the tree goes; dart-avd0 is unbound first when it holds it */
static void wavd_proc_free_tree(struct agx_wavd *w, struct wavd_proc *pr)
{
    if (w && w->bound == pr) {
        avd_mirror_unbind(&w->core);
        w->bound = NULL;
    }
    if (pr->tree_ok)
        agx_avd_mt_fini(&pr->t);
    pr->tree_ok = FALSE;
}

/* the last reference: off w->procs, onto the zombie list (the worker frees the tree); w->lock held by the caller */
static void wavd_proc_zombie_locked(struct agx_wavd *w, struct wavd_proc *pr)
{
    RemoveEntryList(&pr->link);
    InitializeListHead(&pr->link);
    pr->zombie_next = w->zombies;
    w->zombies = pr;
}

static void wavd_proc_put(struct agx_wavd *w, struct wavd_proc *pr)
{
    KIRQL irql;
    if (InterlockedDecrement(&pr->ref) != 0)
        return;
    KeAcquireSpinLock(&w->lock, &irql);
    wavd_proc_zombie_locked(w, pr);
    KeReleaseSpinLock(&w->lock, irql);
    KeSetEvent(&w->work_ev, IO_NO_INCREMENT, FALSE);
}

static void wavd_proc_put_locked(struct agx_wavd *w, struct wavd_proc *pr)
{
    if (InterlockedDecrement(&pr->ref) != 0)
        return;
    wavd_proc_zombie_locked(w, pr);
    KeSetEvent(&w->work_ev, IO_NO_INCREMENT, FALSE); /* allowed at DISPATCH under a spin lock (Wait FALSE) */
}

static void wavd_zombies(struct agx_wavd *w)
{
    struct wavd_proc *z;
    KIRQL irql;
    KeAcquireSpinLock(&w->lock, &irql);
    z = w->zombies;
    w->zombies = NULL;
    KeReleaseSpinLock(&w->lock, irql);
    while (z) {
        struct wavd_proc *n = z->zombie_next;
        wavd_proc_free_tree(w, z);
        ExFreePoolWithTag(z, WAVD_TAG);
        z = n;
    }
}

void agx_wavd_set_mm(struct agx_wavd *w, const struct agx_wavd_mm *mm)
{
    if (!w)
        return;
    w->mm = *mm;
    w->mm_ok = mm->lock && mm->unlock && mm->cmo && mm->pa_write;
}

void agx_wavd_proc_sync(struct agx_wavd *w, void *proc, uint64_t va, uint64_t bytes)
{
    struct wavd_proc *pr = proc;
    int ch = 0;
    if (!w || !pr || pr->owner != w || !pr->tree_ok || pr->dead)
        return;
    pr->syncs++;
    if (agx_avd_mt_sync(&pr->t, va, bytes, agx_avd_vmap_find, (void *)pr->vm, &ch) != 0 && InterlockedIncrement((volatile LONG *)&w->mirror_nomem) <= 8)
        agx_log(w->log, "agxkmd avd: mirror %p: no table memory for va 0x%llx +0x%llx (those pages stay unmapped in dart-avd0)\n", (void *)pr, (unsigned long long)va,
                (unsigned long long)bytes);
    if (ch)
        pr->flush_marks++; /* the worker flushes dart-avd0's TLB before every kick */
}

void agx_wavd_proc_destroy(struct agx_wavd *w, void **slot)
{
    struct wavd_proc *pr = *slot;
    if (!pr)
        return;
    *slot = NULL;
    if (!w || pr->owner != w) { /* an orphan (the adapter stopped first): its tree is gone, no job can hold it */
        if (pr->tree_ok)
            agx_avd_mt_fini(&pr->t);
        ExFreePoolWithTag(pr, WAVD_TAG);
        return;
    }
    if (w->mm_ok)
        w->mm.lock(w->mm.ctx);
    pr->dead = TRUE;
    if (w->mm_ok)
        w->mm.unlock(w->mm.ctx);
    agx_log(w->log, "agxkmd avd: process mirror %p destroyed after %lu jobs, %lu syncs (%lu with unmaps / replacements), %llu pages\n", (void *)pr, pr->jobs, pr->syncs,
            pr->flush_marks, (unsigned long long)pr->t.npages);
    wavd_proc_put(w, pr);
}

/* clean + invalidate (before) or invalidate (after; dc civac either way) of [va, va + bytes) through the process's extents; mm_mutex held */
static void wavd_cmo_va(struct agx_wavd *w, const struct agx_vmap *vm, u64 va, u64 bytes)
{
    u64 end = va + bytes;
    while (va < end) {
        struct agx_avd_ext e;
        u64 next = 0, n;
        if (!agx_avd_vmap_find((void *)vm, va, &e, &next))
            return;
        n = (e.va + e.bytes < end ? e.va + e.bytes : end) - va;
        w->mm.cmo(w->mm.ctx, e.pa + (va - e.va), n);
        va += n;
    }
}

/* the PA of the status record (one page), 0 = none; mm_mutex held */
static u64 wavd_status_pa(const struct agx_vmap *vm, u64 va)
{
    struct agx_avd_ext e;
    u64 next = 0;
    if (!va || !agx_avd_vmap_find((void *)vm, va, &e, &next) || va + sizeof(struct agx_avd_status) > e.va + e.bytes)
        return 0;
    return e.pa + (va - e.va);
}

static void wavd_status_write(struct agx_wavd *w, struct wavd_proc *pr, u64 status_va, u64 pa_then, const struct agx_avd_status *st)
{
    u64 pa;
    if (!status_va || !pr || !w->mm_ok)
        return;
    w->mm.lock(w->mm.ctx);
    pa = pr->dead ? 0 : wavd_status_pa(pr->vm, status_va);
    if (pa && (!pa_then || pa == pa_then)) /* still the page the job was validated with */
        (void)w->mm.pa_write(w->mm.ctx, pa, st, sizeof(*st));
    w->mm.unlock(w->mm.ctx);
}

/* one node-1 H.264 job (worker, PASSIVE) */
static void wavd_run_decode(struct agx_wavd *w, UINT fence, ULONG gen, struct wavd_job *j)
{
    struct wavd_proc *pr = j->pr;
    struct agx_avd_h264_view *v;
    struct agx_avd_status st;
    struct avd_mframe *mf = &w->mf;
    struct avd_dev *d = &w->core;
    const char *msg = NULL;
    u32 why, s = AVD_ST_OK, i;
    u64 spa = 0;
    v = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*v), WAVD_TAG);
    if (!v) {
        why = AGX_AVD_JOB_E_LAYOUT;
        goto refused;
    }
    why = agx_avd_h264_parse(j->data, j->len, v);
    if (!why && (!pr || pr->owner != w || !pr->tree_ok || !w->mm_ok || !w->kbuf_ok))
        why = AGX_AVD_JOB_E_NO_MIRROR;
    if (!why && d->state != AVD_S_STARTED) {
        KIRQL irql;
        enum agx_avd_pm_act act;
        KeAcquireSpinLock(&w->lock, &irql);
        act = agx_avd_pm_work(&w->pm);
        KeReleaseSpinLock(&w->lock, irql);
        if (act == AGX_AVD_ACT_REFUSE || !wavd_power_on(w))
            why = AGX_AVD_JOB_E_POWER;
    }
    if (why)
        goto refused;
    /* assemble + validate under the process's mapping, then cache maintenance of the inputs */
    w->mm.lock(w->mm.ctx);
    if (pr->dead) {
        why = AGX_AVD_JOB_E_PROCESS;
    } else {
        struct agx_avd_mapctx mc = {agx_avd_vmap_find, (void *)pr->vm};
        why = agx_avd_h264_build(v, w->kfp, &w->dirty_head, &w->dirty_wu, d->seq, agx_avd_mapped, &mc, &msg);
        if (!why && v->h.status_va && !(spa = wavd_status_pa(pr->vm, v->h.status_va)))
            why = AGX_AVD_JOB_E_STATUS_VA;
        for (i = 0; !why && i < v->h.n_ranges; i++)
            if (!agx_avd_mapped(&mc, v->r[i].va, v->r[i].bytes))
                why = AGX_AVD_JOB_E_RANGE;
        if (!why) {
            wavd_cmo_va(w, pr->vm, v->h.bs_va, v->h.bs_bytes);
            for (i = 0; i < v->h.n_ranges; i++)
                if (v->r[i].flags & AGX_AVD_RANGE_BEFORE)
                    wavd_cmo_va(w, pr->vm, v->r[i].va, v->r[i].bytes);
        }
    }
    w->mm.unlock(w->mm.ctx);
    if (why)
        goto refused;
    {
        /* the last point before the M3: a preemption (or reset) that came during the parse / power-on dropped this job (gen moved); dxgkrnl resubmits it */
        KIRQL irql;
        BOOLEAN dropped;
        KeAcquireSpinLock(&w->lock, &irql);
        dropped = gen != w->gen;
        if (!dropped) {
            w->run_on_hw = TRUE;
            w->run_t0_ms = wavd_now_ms();
        }
        KeReleaseSpinLock(&w->lock, irql);
        if (dropped) {
            ExFreePoolWithTag(v, WAVD_TAG);
            return;
        }
    }
    RtlZeroMemory(mf, sizeof(*mf));
    mf->ttbr = agx_avd_mt_ttbr(&pr->t);
    mf->bind = (w->bound != pr || w->bound_gen != w->pw_gen) ? 1u : 0u;
    mf->tunables = (mf->bind && w->tun_gen != w->pw_gen) ? 1u : 0u;
    mf->fp = w->kfp;
    mf->fp_dva = AGX_AVD_KVA_FP;
    mf->timeout_ms = WAVD_HUNG_MS;
    if (mf->bind && w->bound && w->bound != pr)
        w->switches++;
    s = avd_mirror_frame(d, mf);
    if (mf->bound) {
        w->binds++;
        w->bound = pr;
        w->bound_gen = w->pw_gen;
        if (mf->tunables)
            w->tun_gen = w->pw_gen;
    }
    pr->jobs++;
    if (d->state != AVD_S_STARTED) { /* avd_fail: M3 halted and power restored by the core (timeout, inbox full, TTBR mismatch) */
        w->job_hw_lost = TRUE;
        w->bound = NULL;
    }
    agx_avd_status_fill(&st, fence, v->h.cookie, 0, s, mf->ack, mf->reply_valid ? mf->reply : NULL, mf->seq, mf->poll_us);
    if (st.status <= AGX_AVD_ST_OK_INFO)
        w->dec_ok++;
    else if (st.status == AGX_AVD_ST_TIMEOUT)
        w->dec_timeout++;
    else
        w->dec_failed++;
    if (st.status != AGX_AVD_ST_OK && (w->dec_failed + w->dec_timeout) <= 16)
        agx_log(w->log, "agxkmd avd: node-1 decode fence %u: status %u (core %u, ack %u, errStatus 0x%x, seq %u): %s\n", fence, st.status, s, mf->ack, st.err_status, mf->seq,
                mf->res.msg);
    if (st.status == AGX_AVD_ST_FATAL && d->state == AVD_S_STARTED) {
        w->dec_fatal++;
        wavd_power_off(w, "fatal frame-done ack (the engine is re-initialised before the next job)");
        w->bound = NULL;
    }
    if (v->h.n_ranges && w->mm_ok) {
        w->mm.lock(w->mm.ctx);
        for (i = 0; !pr->dead && i < v->h.n_ranges; i++)
            if (v->r[i].flags & AGX_AVD_RANGE_AFTER)
                wavd_cmo_va(w, pr->vm, v->r[i].va, v->r[i].bytes);
        w->mm.unlock(w->mm.ctx);
    }
    wavd_status_write(w, pr, v->h.status_va, spa, &st);
    ExFreePoolWithTag(v, WAVD_TAG);
    return;
refused:
    w->dec_refused++;
    w->jobs_refused++;
    w->last_why = why;
    w->last_why_fence = fence;
    if (w->dec_refused <= 16)
        agx_log(w->log, "agxkmd avd: node-1 decode fence %u refused (%s%s%s): completed, nothing reached the M3\n", fence, agx_avd_job_why_str(why), msg ? ": " : "", msg ? msg : "");
    if (v && v->h.status_va && why != AGX_AVD_JOB_E_STATUS_VA && why != AGX_AVD_JOB_E_LAYOUT && why != AGX_AVD_JOB_E_SIZE && why != AGX_AVD_JOB_E_SHORT) {
        agx_avd_status_fill(&st, fence, v->h.cookie, why, 0, 0, NULL, 0, 0);
        wavd_status_write(w, pr, v->h.status_va, 0, &st);
    }
    if (v)
        ExFreePoolWithTag(v, WAVD_TAG);
}

static void wavd_run_job(struct agx_wavd *w, struct agx_avd_req *r, ULONG gen)
{
    uint32_t why = 0;
    struct wavd_job *j = r->payload;
    int kind = agx_avd_job_kind(j ? j->data : NULL, j ? j->len : 0, &why);
    w->job_hw_lost = FALSE;
    if (kind == AGX_AVD_K_NOP) {
        w->jobs_nop++;
        return;
    }
    if (kind == AGX_AVD_K_DECODE) {
        wavd_run_decode(w, r->fence, gen, j);
        return;
    }
    w->jobs_refused++;
    w->last_why = why;
    w->last_why_fence = r->fence;
    if (w->jobs_refused <= 8)
        agx_log(w->log, "agxkmd avd: node-1 job fence %u refused (%s): completed, nothing reached the M3\n", r->fence, agx_avd_job_why_str(why));
}

static VOID wavd_thread(PVOID ctx)
{
    struct agx_wavd *w = ctx;
    for (;;) {
        KIRQL irql;
        uint32_t sleep_ms;
        LARGE_INTEGER t;
        struct agx_avd_req r;
        BOOLEAN took;
        ULONG gen;

        KeAcquireSpinLock(&w->lock, &irql);
        sleep_ms = agx_avd_pm_sleep_ms(&w->pm, wavd_now_ms(), w->q.n == 0);
        KeReleaseSpinLock(&w->lock, irql);
        if (w->esc || w->reset_req || w->storm_req || w->off_req || w->warm_req || w->stop)
            sleep_ms = 0;
        if (sleep_ms != 0) {
            t.QuadPart = -(LONGLONG)sleep_ms * 10000;
            (void)KeWaitForSingleObject(&w->work_ev, Executive, KernelMode, FALSE, sleep_ms == 0xffffffffu ? NULL : &t);
        }
        if (w->stop)
            break;
        if (w->zombies)
            wavd_zombies(w);
        if (InterlockedExchange(&w->reset_req, 0)) {
            wavd_power_off(w, "engine reset");
            KeSetEvent(&w->reset_ev, IO_NO_INCREMENT, FALSE);
            continue;
        }
        if (InterlockedExchange(&w->storm_req, 0)) {
            wavd_power_off(w, "interrupt storm guard");
            KeAcquireSpinLock(&w->lock, &irql);
            w->pm.st = AGX_AVD_PW_FAILED;
            KeReleaseSpinLock(&w->lock, irql);
            continue;
        }
        if (w->esc) {
            w->bound = NULL; /* the self-test decodes program dart-avd0 with their own tables: the next node-1 job rebinds its tree */
            w->pw_gen++;     /* ... and its tunables (a step run may have power-cycled AVD) */
            wavd_run_esc(w, w->esc);
            w->esc = NULL;
            KeSetEvent(&w->done_ev, IO_NO_INCREMENT, FALSE);
            continue;
        }
        if (InterlockedExchange(&w->off_req, 0)) {
            wavd_power_off(w, "escape");
            KeSetEvent(&w->done_ev, IO_NO_INCREMENT, FALSE);
            continue;
        }
        if (InterlockedExchange(&w->warm_req, 0)) {
            /* a node-1 user context was created: power AVD on now (cold sequence, seconds), not inside its first job */
            KeAcquireSpinLock(&w->lock, &irql);
            took = agx_avd_pm_work(&w->pm) == AGX_AVD_ACT_POWER_ON;
            KeReleaseSpinLock(&w->lock, irql);
            if (took && wavd_power_on(w))
                w->warmups++;
            continue;
        }
        KeAcquireSpinLock(&w->lock, &irql);
        took = agx_avd_q_take(&w->q, &r);
        gen = w->gen;
        if (took) {
            w->run_t0_ms = wavd_now_ms();
            w->running = TRUE;
            w->run_on_hw = FALSE;
        }
        KeReleaseSpinLock(&w->lock, irql);
        if (took) {
            wavd_run_job(w, &r, gen);
            KeAcquireSpinLock(&w->lock, &irql);
            w->running = FALSE;
            w->run_on_hw = FALSE;
            if (gen == w->gen) {
                agx_avd_q_done(&w->q);
                agx_avd_pm_done(&w->pm, wavd_now_ms(), w->job_hw_lost ? 1 : 0);
                w->jobs_done++;
                wavd_notify(w, r.fence, FALSE, 0);
                if (w->preempt_pending) {
                    w->preempt_pending = FALSE;
                    wavd_notify(w, w->preempt_fence, TRUE, w->q.completed);
                }
            }
            KeReleaseSpinLock(&w->lock, irql);
            wavd_free_req(w, &r, FALSE);
            continue;
        }
        KeAcquireSpinLock(&w->lock, &irql);
        took = agx_avd_pm_tick(&w->pm, wavd_now_ms(), w->q.n == 0) == AGX_AVD_ACT_POWER_OFF;
        KeReleaseSpinLock(&w->lock, irql);
        if (took)
            wavd_power_off(w, "idle");
    }
    if (w->core.state != AVD_S_NEW || w->core.have_ps0 || w->core.have_fab0)
        wavd_power_off(w, "stop");
    if (w->esc) { /* a stop during an escape: the escape returns (not run) instead of waiting forever */
        w->esc->st = STATUS_DEVICE_NOT_READY;
        w->esc = NULL;
        KeSetEvent(&w->done_ev, IO_NO_INCREMENT, FALSE);
    }
    KeSetEvent(&w->reset_ev, IO_NO_INCREMENT, FALSE);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- start / stop ---- */

static volatile UCHAR *wavd_map(ULONGLONG pa, SIZE_T len)
{
    PHYSICAL_ADDRESS p;
    p.QuadPart = (LONGLONG)pa;
    return (volatile UCHAR *)MmMapIoSpaceEx(p, len, PAGE_READWRITE | PAGE_NOCACHE);
}

static void wavd_unmap_all(struct agx_wavd *w)
{
    if (w->pmgr) { MmUnmapIoSpace((PVOID)w->pmgr, PAGE_SIZE); w->pmgr = NULL; }
    if (w->avd) { MmUnmapIoSpace((PVOID)w->avd, (SIZE_T)AVD_SPAN); w->avd = NULL; }
    if (w->dkey) { MmUnmapIoSpace((PVOID)w->dkey, (SIZE_T)AVD_DKEY_SPAN); w->dkey = NULL; }
}

static void wavd_free(struct agx_wavd *w)
{
    SIZE_T i;
    for (i = 0; i < WAVD_MAX_ALLOCS; i++)
        if (w->allocs[i].raw)
            op_dma_free(w, w->allocs[i].va, (u32)w->allocs[i].bytes);
    wavd_unmap_all(w);
    if (w->fw)
        ExFreePoolWithTag(w->fw, WAVD_TAG);
    ExFreePoolWithTag(w, WAVD_TAG);
}

/* ---- the node-1 probe's OS half (agx_avd_probe in avd/agx_avd.c holds the decisions) ---- */

struct wavd_probe_ctx {
    agx_dsm_eval_fn eval;
    void *ectx;
    agx_os *log;
};

/* every step is announced BEFORE it runs: crumb line + the ring flushed to \SystemRoot\Temp\agxkmd-crumbs.bin, so a crash inside the step leaves its name on disk */
static void wavd_crumb_step(agx_os *log, const char *name)
{
    agx_crumb("avd: step %s", name);
    if (KeGetCurrentIrql() == PASSIVE_LEVEL)
        agx_crumb_pcr_flush(name);
    (void)log;
}

static void wavd_probe_step(void *ctx, const char *name)
{
    wavd_crumb_step(((struct wavd_probe_ctx *)ctx)->log, name);
}

/* _DSM(4) through the adapter's evaluator: the 4-argument form first, then the 3-argument form (as agx_dsm_fetch). The input is a stack image of its own size; the output
 * buffer is the probe's (>= the 136-byte reply), so an evaluator cannot write past it */
static int32_t wavd_probe_dsm(void *ctx, unsigned nargs, uint8_t *out, uint32_t cap)
{
    struct wavd_probe_ctx *pc = ctx;
    uint64_t in[8];
    size_t n = agx_dsm_build_input((uint8_t *)in, sizeof(in), AGX_AVD_DSM_FN, nargs);
    if (n == 0)
        return (int32_t)STATUS_INVALID_PARAMETER;
    return pc->eval(pc->ectx, (uint8_t *)in, (uint32_t)n, out, cap);
}

/* the firmware region: B0 open item Q2 (reserved pages inside the RAM span). The mapping is uncached = Device memory on ARM64, where a plain RtlCopyMemory (ldp q / overlapping
 * unaligned tail accesses; the blob is 61432 = 16 * 3839 + 8 bytes) raises an alignment fault: the copy is 32-bit aligned register reads only (base is 16 KiB aligned, size a
 * multiple of 4: both checked here again). */
static const char *wavd_probe_fw_fetch(void *ctx, uint64_t pa, uint32_t size, void **buf)
{
    PHYSICAL_ADDRESS p;
    volatile UCHAR *m;
    PVOID dst;
    UNREFERENCED_PARAMETER(ctx);
    if ((pa & 0x3) || (size & 0x3) || size != AGX_AVD_FW_SIZE)
        return "firmware region is not 32-bit aligned";
    p.QuadPart = (LONGLONG)pa;
    m = (volatile UCHAR *)MmMapIoSpaceEx(p, size, PAGE_READONLY | PAGE_NOCACHE);
    if (!m)
        m = (volatile UCHAR *)MmMapIoSpaceEx(p, size, PAGE_READONLY);
    if (!m)
        return "MmMapIoSpaceEx refused the firmware region";
    dst = ExAllocatePool2(POOL_FLAG_NON_PAGED, size, WAVD_TAG);
    if (!dst) {
        MmUnmapIoSpace((PVOID)m, size);
        return "no pool for the firmware copy";
    }
    READ_REGISTER_BUFFER_ULONG((PULONG)m, (PULONG)dst, size / 4);
    MmUnmapIoSpace((PVOID)m, size);
    *buf = dst;
    return NULL;
}

static void wavd_probe_fw_free(void *ctx, void *buf)
{
    UNREFERENCED_PARAMETER(ctx);
    ExFreePoolWithTag(buf, WAVD_TAG);
}

void agx_wavd_start(struct agx_wavd **pw, const DXGKRNL_INTERFACE *dxgk, agx_os *log, PCM_RESOURCE_LIST xlat, agx_dsm_eval_fn eval, void *eval_ctx, unsigned long avd_node)
{
    struct agx_wavd *w;
    struct agx_avd_crs_item items[32];
    struct agx_avd_probe pr;
    struct wavd_probe_ctx pc;
    struct agx_avd_probe_ops pops;
    unsigned n = 0;
    struct avd_ops ops;
    OBJECT_ATTRIBUTES oa;
    NTSTATUS st;

    *pw = NULL;
    if (avd_node == 0) { /* the first thing, before any AVD resource, the evaluator or a mapping is touched */
        agx_crumb("avd: AvdNode 0: node 1 not reported, no AVD resource touched");
        agx_log(log, "agxkmd avd: AvdNode 0: node 1 (video decode) not reported\n");
        return;
    }
    if (!dxgk || !eval) {
        agx_crumb("avd: no evaluator / interface: node 1 not reported");
        return;
    }
    wavd_crumb_step(log, "start");
    /* the translated resource list, bounds-checked: only the first list, at most 32 descriptors, other types stay type 0 */
    if (xlat && xlat->Count) {
        PCM_PARTIAL_RESOURCE_LIST prl = &xlat->List[0].PartialResourceList;
        ULONG i;
        for (i = 0; i < prl->Count && n < 32; i++) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &prl->PartialDescriptors[i];
            RtlZeroMemory(&items[n], sizeof(items[n]));
            if (d->Type == CmResourceTypeMemory) {
                items[n].type = AGX_AVD_CRS_MEMORY;
                items[n].start = (uint64_t)d->u.Memory.Start.QuadPart;
                items[n].len = d->u.Memory.Length;
            } else if (d->Type == CmResourceTypeInterrupt) {
                items[n].type = AGX_AVD_CRS_INTERRUPT;
                items[n].vector = d->u.Interrupt.Vector;
            }
            n++;
        }
    }
    pc.eval = eval;
    pc.ectx = eval_ctx;
    pc.log = log;
    pops.ctx = &pc;
    pops.step = wavd_probe_step;
    pops.dsm = wavd_probe_dsm;
    pops.fw_fetch = wavd_probe_fw_fetch;
    pops.fw_free = wavd_probe_fw_free;
    if (!agx_avd_probe(&pops, items, n, &pr)) {
        agx_crumb("avd: node 1 not reported: step %s status 0x%08lx: %s", pr.step ? pr.step : "?", (unsigned long)pr.status, pr.why ? pr.why : "?");
        agx_log(log, "agxkmd avd: step %s (_DSM status 0x%x): %s: node 1 not reported\n", pr.step ? pr.step : "?", (unsigned)pr.status, pr.why ? pr.why : "?");
        return;
    }
    wavd_crumb_step(log, "alloc");
    w = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*w), WAVD_TAG);
    if (!w) {
        wavd_probe_fw_free(NULL, pr.fw);
        agx_log(log, "agxkmd avd: no pool for the node-1 state: node 1 not reported\n");
        return;
    }
    w->dxgk = dxgk;
    w->log = log;
    w->plat = pr.plat;
    w->crs = pr.crs;
    w->fw = pr.fw;
    agx_log(log, "agxkmd avd: _CRS: AVD lines at interrupt index %u/%u/%u vectors %lu/%lu/%lu (%s the _DSM INTIDs %lu/%lu/%lu), AVD window %s\n", w->crs.irq_index[0], w->crs.irq_index[1],
            w->crs.irq_index[2], (unsigned long)w->crs.vector[0], (unsigned long)w->crs.vector[1], (unsigned long)w->crs.vector[2], w->crs.vectors_match ? "equal to" : "NOT equal to",
            (unsigned long)w->plat.intid[0], (unsigned long)w->plat.intid[1], (unsigned long)w->plat.intid[2], w->crs.split ? "split around dart-avd0" : "whole");
    wavd_crumb_step(log, "map");
    w->pmgr = wavd_map(AGX_AVD_PMGR_PAGE, PAGE_SIZE);
    w->avd = wavd_map(AVD_B, (SIZE_T)AVD_SPAN);
    w->dkey = wavd_map(AVD_DKEY, (SIZE_T)AVD_DKEY_SPAN);
    if (!w->pmgr || !w->avd || !w->dkey) {
        agx_crumb("avd: node 1 not reported: step map: MmMapIoSpaceEx failed (pmgr %p avd %p dkey %p)", (PVOID)w->pmgr, (PVOID)w->avd, (PVOID)w->dkey);
        agx_log(log, "agxkmd avd: MmMapIoSpaceEx failed (pmgr %p avd %p dkey %p): node 1 not reported\n", (PVOID)w->pmgr, (PVOID)w->avd, (PVOID)w->dkey);
        wavd_free(w);
        return;
    }
    wavd_crumb_step(log, "core-init");
    RtlZeroMemory(&ops, sizeof(ops));
    ops.ctx = w;
    ops.rd32 = op_rd32;
    ops.wr32 = op_wr32;
    ops.delay_us = op_delay_us;
    ops.dma_alloc = op_dma_alloc;
    ops.dma_free = op_dma_free;
    ops.dsb = op_dsb;
    ops.now_us = op_now_us;
    ops.wait_irq = op_wait_irq;
    ops.pre_power_off = op_pre_power_off;
    avd_dev_init(&w->core, &ops);
    KeInitializeSpinLock(&w->lock);
    InitializeListHead(&w->procs);
    w->mops.ctx = w;
    w->mops.tbl_alloc = mt_tbl_alloc;
    w->mops.tbl_free = mt_tbl_free;
    w->mops.mem_alloc = mt_mem_alloc;
    w->mops.mem_free = mt_mem_free;
    agx_avd_q_init(&w->q);
    agx_avd_pm_init(&w->pm, AGX_AVD_IDLE_MS);
    KeInitializeEvent(&w->work_ev, SynchronizationEvent, FALSE);
    KeInitializeEvent(&w->irq_ev, SynchronizationEvent, FALSE);
    KeInitializeEvent(&w->done_ev, SynchronizationEvent, FALSE);
    KeInitializeEvent(&w->reset_ev, SynchronizationEvent, FALSE);
    wavd_crumb_step(log, "thread");
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    st = PsCreateSystemThread(&w->thread_h, THREAD_ALL_ACCESS, &oa, NULL, NULL, wavd_thread, w);
    if (NT_SUCCESS(st))
        st = ObReferenceObjectByHandle(w->thread_h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&w->thread, NULL);
    if (!NT_SUCCESS(st)) {
        agx_log(log, "agxkmd avd: worker thread 0x%08lx: node 1 not reported\n", (unsigned long)st);
        if (w->thread_h) {
            w->stop = 1;
            KeSetEvent(&w->work_ev, IO_NO_INCREMENT, FALSE);
            ZwClose(w->thread_h);
            return; /* the thread frees nothing; leak the block rather than free it under a running thread */
        }
        wavd_free(w);
        return;
    }
    *pw = w;
    agx_log(log, "agxkmd avd: node 1 (VIDEO_DECODE) reported: firmware 0x%lx accepted, AVD stays off until the first job (idle power-off %u ms)\n", (unsigned long)w->plat.fw_version,
            (unsigned)AGX_AVD_IDLE_MS);
}

void agx_wavd_stop(struct agx_wavd **pw)
{
    struct agx_wavd *w = *pw;
    unsigned n = 0, i;
    KIRQL irql;
    if (!w)
        return;
    *pw = NULL;
    KeAcquireSpinLock(&w->lock, &irql);
    w->gen++;
    (void)agx_avd_q_reset(&w->q, w->drop, AGX_AVD_Q_MAX + 1, &n);
    for (i = 0; i < n && i < AGX_AVD_Q_MAX + 1; i++)
        wavd_free_req(w, &w->drop[i], TRUE);
    KeReleaseSpinLock(&w->lock, irql);
    InterlockedExchange(&w->stop, 1);
    KeSetEvent(&w->work_ev, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&w->irq_ev, IO_NO_INCREMENT, FALSE);
    (void)KeWaitForSingleObject(w->thread, Executive, KernelMode, FALSE, NULL); /* the thread powers AVD off before it ends */
    ObDereferenceObject(w->thread);
    ZwClose(w->thread_h);
    wavd_zombies(w); /* AVD is off: no unbind needed (bound was cleared by the power-off) */
    while (!IsListEmpty(&w->procs)) { /* processes still alive: their trees go, the structs stay with their AGX_PROCESS as orphans (DestroyProcess frees them) */
        struct wavd_proc *pr = CONTAINING_RECORD(w->procs.Flink, struct wavd_proc, link);
        RemoveEntryList(&pr->link);
        InitializeListHead(&pr->link);
        w->bound = NULL;
        wavd_proc_free_tree(NULL, pr);
        pr->owner = NULL;
    }
    agx_log(w->log, "agxkmd avd: stopped: jobs %lu (nop %lu, refused %lu), preempts %lu, resets %lu, isr %ld (outbox %ld, dart %ld), replies irq %u poll %u, power on %u off %u fail %u\n",
            w->jobs_done, w->jobs_nop, w->jobs_refused, w->preempts, w->resets, (long)w->isr_calls, (long)w->isr_out, (long)w->isr_dart, w->core.irq_replies, w->core.poll_replies,
            w->pm.on_n, w->pm.off_n, w->pm.fail_n);
    agx_log(w->log, "agxkmd avd: node-1 decode jobs: ok %lu, failed %lu, timeout %lu, fatal %lu, refused %lu; dart-avd0 binds %lu (process switches %lu); mirrors %lu, table-memory misses %lu\n",
            w->dec_ok, w->dec_failed, w->dec_timeout, w->dec_fatal, w->dec_refused, w->binds, w->switches, w->mirror_procs, w->mirror_nomem);
    {   /* an ISR that loaded the adapter's pointer before *pw = NULL has finished once the interrupt lock was taken once more */
        BOOLEAN ret = FALSE;
        KeMemoryBarrier();
        (void)w->dxgk->DxgkCbSynchronizeExecution(w->dxgk->DeviceHandle, wavd_noop_sync, NULL, 0, &ret);
    }
    wavd_free(w);
}

/* ---- DDI halves ---- */

unsigned agx_wavd_node_count(const struct agx_wavd *w) { return w ? 2u : 1u; }

BOOLEAN agx_wavd_node_metadata(const struct agx_wavd *w, UINT node, BOOLEAN gpummu, DXGK_NODEMETADATA *md)
{
    static const WCHAR name[] = L"Apple AVD";
    size_t i;
    if (!w || node != AGX_AVD_NODE)
        return FALSE;
    RtlZeroMemory(md, sizeof(*md));
    md->EngineType = DXGK_ENGINE_TYPE_VIDEO_DECODE;
    md->GpuMmuSupported = gpummu;
    md->IoMmuSupported = FALSE;
    for (i = 0; i < DXGK_MAX_METADATA_NAME_LENGTH; i++) {
        md->FriendlyName[i] = name[i];
        if (name[i] == L'\0')
            break;
    }
    return TRUE;
}

NTSTATUS agx_wavd_ctx_create(struct agx_wavd *w, INOUT_PDXGKARG_CREATECONTEXT cc, void **proc_slot, const struct agx_vmap *vm)
{
    struct wavd_proc *pr;
    KIRQL irql;
    if (!w)
        return STATUS_INVALID_PARAMETER;
    cc->ContextInfo.DmaBufferSize = 0x1000; /* unused: the job rides in the private data */
    cc->ContextInfo.DmaBufferSegmentSet = 0;
    cc->ContextInfo.DmaBufferPrivateDataSize = cc->Flags.SystemContext ? 0 : AGX_AVD_JOB_PRIV_MAX;
    cc->ContextInfo.AllocationListSize = 0;
    cc->ContextInfo.PatchLocationListSize = 0;
    cc->ContextInfo.Caps.NoPatchingRequired = 1;
    cc->ContextInfo.Caps.DriverManagesResidency = 0;
    cc->ContextInfo.PagingCompanionNodeId = 0;
    agx_log(w->log, "agxkmd avd: node-1 context (system %u): no render slot, private data %u bytes\n", (unsigned)cc->Flags.SystemContext, cc->ContextInfo.DmaBufferPrivateDataSize);
    /* B1 part 2: the first node-1 user context of a process builds its dart-avd0 mirror. A failure is logged and does not fail the context: its decode jobs
     * are then refused (AGX_AVD_JOB_E_NO_MIRROR) and complete; NOP jobs still run. */
    if (!cc->Flags.SystemContext) {
        InterlockedExchange(&w->warm_req, 1); /* B2 fix 2: the cold sequence runs now, not inside this context's first job */
        KeSetEvent(&w->work_ev, IO_NO_INCREMENT, FALSE);
    }
    if (cc->Flags.SystemContext || !proc_slot || !vm || !w->mm_ok)
        return STATUS_SUCCESS;
    w->mm.lock(w->mm.ctx);
    if (!wavd_kbuf(w)) { /* once per adapter start, under mm_mutex (two CreateContexts at once) */
        w->mm.unlock(w->mm.ctx);
        return STATUS_SUCCESS;
    }
    pr = *proc_slot;
    if (pr && pr->owner != w) { /* an orphan of an earlier adapter start */
        if (pr->tree_ok)
            agx_avd_mt_fini(&pr->t);
        RtlZeroMemory(pr, sizeof(*pr));
    } else if (!pr) {
        pr = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*pr), WAVD_TAG);
    } else {
        pr = NULL; /* already built */
    }
    if (pr) {
        pr->owner = w;
        pr->vm = vm;
        pr->ref = 1;
        InitializeListHead(&pr->link);
        if (wavd_tree_build(w, pr)) {
            KeAcquireSpinLock(&w->lock, &irql);
            InsertTailList(&w->procs, &pr->link);
            KeReleaseSpinLock(&w->lock, irql);
            w->mirror_procs++;
        } else {
            agx_log(w->log, "agxkmd avd: process mirror could not be built (table memory): this process's decode jobs are refused\n");
        }
        *proc_slot = pr;
    }
    w->mm.unlock(w->mm.ctx);
    return STATUS_SUCCESS;
}

NTSTATUS agx_wavd_submit(struct agx_wavd *w, UINT fence, UINT node, UINT engine, const void *priv, UINT priv_len, void *proc)
{
    struct wavd_job *copy = NULL;
    struct wavd_proc *pr = proc;
    KIRQL irql;
    int rc;
    UNREFERENCED_PARAMETER(node);
    UNREFERENCED_PARAMETER(engine);
    if (!w)
        return STATUS_SUCCESS;
    if (priv_len > AGX_AVD_JOB_PRIV_MAX)
        priv_len = AGX_AVD_JOB_PRIV_MAX + 1; /* agx_avd_job_kind refuses it by size; only the header is copied */
    if (priv && priv_len) {
        UINT cp = priv_len > AGX_AVD_JOB_PRIV_MAX ? (UINT)sizeof(struct agx_avd_job) : priv_len;
        copy = ExAllocatePool2(POOL_FLAG_NON_PAGED, FIELD_OFFSET(struct wavd_job, data) + cp, WAVD_TAG);
        if (copy) {
            RtlCopyMemory(copy->data, priv, cp);
            copy->len = priv_len;
            copy->pr = NULL;
            if (pr && pr->owner == w && pr->tree_ok && !pr->dead) {
                InterlockedIncrement(&pr->ref); /* the job holds the process's mirror until it is freed */
                copy->pr = pr;
            }
        }
    }
    KeAcquireSpinLock(&w->lock, &irql);
    rc = agx_avd_q_push(&w->q, fence, AGX_AVD_K_DECODE, copy, copy ? priv_len : 0);
    if (rc != 0) {
        /* full, or out of order: never a failing return (that is a device removal). With nothing in flight the fence is completed at once; otherwise it is
         * logged and dxgkrnl's TDR of node 1 (QueryEngineStatus / ResetEngine node 1) cleans up. Nothing ran. */
        if (w->q.n == 0 && !w->q.run_valid && (w->q.completed == 0 || (int32_t)(fence - w->q.completed) > 0)) {
            w->q.submitted = w->q.completed = fence;
            wavd_notify(w, fence, FALSE, 0);
        }
        w->jobs_refused++;
    }
    KeReleaseSpinLock(&w->lock, irql);
    if (rc != 0) {
        if (copy) {
            if (copy->pr)
                wavd_proc_put(w, copy->pr);
            ExFreePoolWithTag(copy, WAVD_TAG);
        }
        agx_log(w->log, "agxkmd avd: node-1 submit fence %u not queued (%s)\n", fence, rc == -1 ? "queue full" : "fence order");
        return STATUS_SUCCESS;
    }
    KeSetEvent(&w->work_ev, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

void agx_wavd_preempt(struct agx_wavd *w, UINT preempt_fence, UINT node, UINT engine)
{
    unsigned n, i;
    _Bool wait = 0;
    KIRQL irql;
    UNREFERENCED_PARAMETER(node);
    UNREFERENCED_PARAMETER(engine);
    if (!w)
        return;
    KeAcquireSpinLock(&w->lock, &irql);
    n = agx_avd_q_preempt(&w->q, w->drop, AGX_AVD_Q_MAX + 1, &wait);
    for (i = 0; i < n && i < AGX_AVD_Q_MAX + 1; i++)
        wavd_free_req(w, &w->drop[i], TRUE); /* nonpaged: freeing at DISPATCH is allowed */
    w->preempts++;
    if (wait && !w->run_on_hw && agx_avd_q_drop_running(&w->q)) {
        /* AVD.md "B2 fix 2": the running job is still before the M3 (parse / cold power-on). 131: dxgkrnl preempted fence 2 at once, the worker sat
         * in the cold sequence, no DMA_PREEMPTED came, TDR + ResetEngine node 1 after 2 + 5 s. Now it is dropped like a queued job (the worker sees gen
         * moved and does not run it) and preemption completes at once; dxgkrnl resubmits it, by then AVD is on. */
        w->gen++;
        w->preempt_cancels++;
        wait = 0;
    }
    if (wait) {
        w->preempt_pending = TRUE; /* the worker reports DMA_PREEMPTED right after the running job's DMA_COMPLETED */
        w->preempt_fence = preempt_fence;
    } else {
        wavd_notify(w, preempt_fence, TRUE, w->q.completed);
    }
    KeReleaseSpinLock(&w->lock, irql);
}

static UINT wavd_abort_all(struct agx_wavd *w)
{
    unsigned n = 0, i;
    UINT ab;
    KIRQL irql;
    LARGE_INTEGER t;
    KeAcquireSpinLock(&w->lock, &irql);
    w->gen++;
    w->preempt_pending = FALSE;
    ab = agx_avd_q_reset(&w->q, w->drop, AGX_AVD_Q_MAX + 1, &n);
    for (i = 0; i < n && i < AGX_AVD_Q_MAX + 1; i++)
        wavd_free_req(w, &w->drop[i], TRUE);
    w->resets++;
    KeReleaseSpinLock(&w->lock, irql);
    KeClearEvent(&w->reset_ev);
    InterlockedExchange(&w->reset_req, 1);
    KeSetEvent(&w->work_ev, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&w->irq_ev, IO_NO_INCREMENT, FALSE);
    t.QuadPart = -50000000ll; /* 5 s: a self-test in the worker finishes first (each frame wait is bounded by the job) */
    if (KeWaitForSingleObject(&w->reset_ev, Executive, KernelMode, FALSE, &t) != STATUS_SUCCESS)
        agx_log(w->log, "agxkmd avd: reset: the worker did not confirm the power-off within 5 s (busy in a self-test or a cold power-on); fences aborted anyway\n");
    return ab;
}

NTSTATUS agx_wavd_reset_engine(struct agx_wavd *w, UINT *last_aborted)
{
    if (!w)
        return STATUS_INVALID_PARAMETER;
    *last_aborted = wavd_abort_all(w);
    agx_log(w->log, "agxkmd avd: ResetEngine node 1: LastAbortedFenceId %u, AVD powered off (the next job runs the cold sequence); node 0 untouched\n", *last_aborted);
    return STATUS_SUCCESS;
}

void agx_wavd_reset_all(struct agx_wavd *w)
{
    if (w)
        (void)wavd_abort_all(w);
}

BOOLEAN agx_wavd_engine_status(struct agx_wavd *w)
{
    BOOLEAN ok;
    KIRQL irql;
    if (!w)
        return TRUE;
    KeAcquireSpinLock(&w->lock, &irql);
    ok = !(w->running && w->run_on_hw && wavd_now_ms() - w->run_t0_ms > WAVD_HUNG_MS); /* a cold power-on is not a hang (B2 fix 2) */
    KeReleaseSpinLock(&w->lock, irql);
    return ok;
}

UINT agx_wavd_current_fence(struct agx_wavd *w) { return w ? w->q.completed : 0; }

BOOLEAN agx_wavd_isr(struct agx_wavd *w)
{
    BOOLEAN claimed = FALSE;
    volatile ULONG *outbox, *intb, *derr;
    ULONG v;
    if (!w || !w->hw_live)
        return FALSE;
    InterlockedIncrement(&w->isr_calls);
    outbox = (volatile ULONG *)(w->avd + (R_OUTBOX - AVD_B));
    intb = (volatile ULONG *)(w->avd + (R_INT_B - AVD_B));
    if (!(READ_REGISTER_ULONG(outbox) & 0x20000u)) {
        v = READ_REGISTER_ULONG(intb);
        if (v & 0x8u) {
            WRITE_REGISTER_ULONG(intb, v & ~0x8u); /* RX source off until the worker has read the record (reply_wait turns it back on) */
            InterlockedIncrement(&w->isr_out);
            claimed = TRUE;
        }
    }
    /* dart-avd0 error: t8110 ERROR (+0x100, bit 31 = valid, write-1-to-clear) and the address at +0x170/+0x174 [EST: the Linux apple-dart t8110 layout, not
     * read in Apple's driver in this pass; HW-STEPS checks it]. Cleared so a level line cannot storm; the record is kept for the escape. */
    derr = (volatile ULONG *)(w->avd + (R_DART - AVD_B) + 0x100);
    v = READ_REGISTER_ULONG(derr);
    if (v & 0x80000000u) {
        w->dart_err = v;
        w->dart_lo = READ_REGISTER_ULONG((volatile ULONG *)(w->avd + (R_DART - AVD_B) + 0x170));
        w->dart_hi = READ_REGISTER_ULONG((volatile ULONG *)(w->avd + (R_DART - AVD_B) + 0x174));
        WRITE_REGISTER_ULONG(derr, v);
        InterlockedIncrement(&w->isr_dart);
        claimed = TRUE;
    }
    if (claimed) {
        InterlockedExchange(&w->irq_pending, 1);
        w->dxgk->DxgkCbQueueDpc(w->dxgk->DeviceHandle);
    }
    return claimed;
}

void agx_wavd_isr_unclaimed(struct agx_wavd *w)
{
    if (!w || !w->hw_live)
        return;
    if (InterlockedIncrement(&w->isr_unclaimed) == WAVD_STORM_LIMIT) {
        InterlockedExchange(&w->storm_req, 1);
        InterlockedExchange(&w->irq_pending, 1);
        w->dxgk->DxgkCbQueueDpc(w->dxgk->DeviceHandle);
    }
}

void agx_wavd_dpc(struct agx_wavd *w)
{
    if (!w)
        return;
    if (InterlockedExchange(&w->irq_pending, 0)) {
        KeSetEvent(&w->irq_ev, IO_NO_INCREMENT, FALSE);
        if (w->storm_req)
            KeSetEvent(&w->work_ev, IO_NO_INCREMENT, FALSE);
    }
}

/* ---- escape ---- */

static NTSTATUS wavd_open(const uint16_t *path, BOOLEAN write, HANDLE *h)
{
    WCHAR full[AGX_AVD_ESC_PATH + 8];
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK io;
    unsigned i;
    full[0] = L'\\'; full[1] = L'?'; full[2] = L'?'; full[3] = L'\\';
    for (i = 0; i < AGX_AVD_ESC_PATH - 1 && path[i]; i++)
        full[4 + i] = (WCHAR)path[i];
    full[4 + i] = 0;
    RtlInitUnicodeString(&us, full);
    /* the caller's own access rights decide (OBJ_FORCE_ACCESS_CHECK), on top of the administrator check */
    InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE | OBJ_FORCE_ACCESS_CHECK, NULL, NULL);
    return ZwCreateFile(h, write ? (GENERIC_WRITE | SYNCHRONIZE) : (GENERIC_READ | SYNCHRONIZE), &oa, &io, NULL, FILE_ATTRIBUTE_NORMAL, write ? 0 : FILE_SHARE_READ,
                        write ? FILE_OVERWRITE_IF : FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
}

static NTSTATUS wavd_read_file(const uint16_t *path, ULONG want, void **buf)
{
    HANDLE h;
    IO_STATUS_BLOCK io;
    FILE_STANDARD_INFORMATION fsi;
    LARGE_INTEGER pos;
    NTSTATUS st = wavd_open(path, FALSE, &h);
    *buf = NULL;
    if (!NT_SUCCESS(st))
        return st;
    st = ZwQueryInformationFile(h, &io, &fsi, sizeof(fsi), FileStandardInformation);
    if (NT_SUCCESS(st) && fsi.EndOfFile.QuadPart != (LONGLONG)want)
        st = STATUS_INVALID_PARAMETER;
    if (NT_SUCCESS(st)) {
        *buf = ExAllocatePool2(POOL_FLAG_PAGED, want, WAVD_TAG);
        if (!*buf) {
            st = STATUS_INSUFFICIENT_RESOURCES;
        } else {
            pos.QuadPart = 0;
            st = ZwReadFile(h, NULL, NULL, NULL, &io, *buf, want, &pos, NULL);
            if (NT_SUCCESS(st) && io.Information != want)
                st = STATUS_END_OF_FILE;
        }
    }
    ZwClose(h);
    if (!NT_SUCCESS(st) && *buf) {
        ExFreePoolWithTag(*buf, WAVD_TAG);
        *buf = NULL;
    }
    return st;
}

static NTSTATUS wavd_write_file(const uint16_t *path, const void *buf, ULONG len)
{
    HANDLE h;
    IO_STATUS_BLOCK io;
    LARGE_INTEGER pos;
    NTSTATUS st = wavd_open(path, TRUE, &h);
    if (!NT_SUCCESS(st))
        return st;
    pos.QuadPart = 0;
    st = ZwWriteFile(h, NULL, NULL, NULL, &io, (PVOID)buf, len, &pos, NULL);
    ZwClose(h);
    return st;
}

static void wavd_fill_status(struct agx_wavd *w, struct agx_avd_esc *e)
{
    e->node_on = w ? 1u : 0u;
    if (!w)
        return;
    e->pw_state = (uint32_t)w->pm.st;
    e->pw_on_n = w->pm.on_n;
    e->pw_off_n = w->pm.off_n;
    e->pw_fail_n = w->pm.fail_n;
    e->core_state = (uint32_t)w->core.state;
    e->jobs_done = w->jobs_done;
    e->jobs_nop = w->jobs_nop;
    e->jobs_refused = w->jobs_refused;
    e->preempts = w->preempts;
    e->resets = w->resets;
    e->isr_calls = (uint32_t)w->isr_calls;
    e->isr_claimed_outbox = (uint32_t)w->isr_out;
    e->isr_claimed_dart = (uint32_t)w->isr_dart;
    e->isr_unclaimed = (uint32_t)w->isr_unclaimed;
    e->irq_replies = w->core.irq_replies;
    e->poll_replies = w->core.poll_replies;
    e->irq_wakes = w->core.irq_wakes;
    e->irq_timeouts = w->core.irq_timeouts;
    e->dart_err = w->dart_err;
    e->dart_err_addr_lo = w->dart_lo;
    e->dart_err_addr_hi = w->dart_hi;
    e->crs_vector[0] = w->crs.vector[0];
    e->crs_vector[1] = w->crs.vector[1];
    e->crs_vector[2] = w->crs.vector[2];
    e->crs_vectors_match = w->crs.vectors_match;
    e->crs_split = w->crs.split;
    e->q_submitted = w->q.submitted;
    e->q_completed = w->q.completed;
}

static void wavd_msg(struct agx_avd_esc *e, const char *m)
{
    unsigned i;
    for (i = 0; i + 1 < sizeof(e->msg) && m[i]; i++)
        e->msg[i] = m[i];
    e->msg[i] = 0;
}

/* hand one request to the worker and wait for it (the worker serialises it with node-1 jobs) */
static void wavd_esc_run(struct agx_wavd *w, struct wavd_esc *r)
{
    KeClearEvent(&w->done_ev);
    w->esc = r;
    KeSetEvent(&w->work_ev, IO_NO_INCREMENT, FALSE);
    (void)KeWaitForSingleObject(&w->done_ev, Executive, KernelMode, FALSE, NULL);
}

BOOLEAN agx_wavd_escape(struct agx_wavd *w, const DXGKARG_ESCAPE *esc, NTSTATUS *st)
{
    struct agx_avd_esc *e = (struct agx_avd_esc *)esc->pPrivateDriverData;
    const char *why;
    struct wavd_esc r;
    uint64_t need;
    if (!e || esc->PrivateDriverDataSize < 4 || e->magic != AGX_AVD_ESC_MAGIC)
        return FALSE;
    *st = STATUS_SUCCESS;
    why = agx_avd_esc_check(e, esc->PrivateDriverDataSize);
    if (why) {
        if (esc->PrivateDriverDataSize >= sizeof(*e)) {
            e->nt_status = (int32_t)STATUS_INVALID_PARAMETER;
            wavd_msg(e, why);
        }
        return TRUE;
    }
    e->nt_status = 0;
    e->avd_status = 0xffffffffu;
    e->out_bytes = 0;
    e->nframes = 0;
    e->msg[0] = 0;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !SeSinglePrivilegeCheck(RtlConvertLongToLuid(SE_LOAD_DRIVER_PRIVILEGE), UserMode)) {
        e->nt_status = (int32_t)STATUS_ACCESS_DENIED;
        wavd_msg(e, "administrator (SeLoadDriverPrivilege, elevated) only");
        return TRUE;
    }
    if (!w) {
        wavd_fill_status(w, e);
        wavd_msg(e, "node 1 is not up (see the agxkmd avd log lines of StartDevice)");
        if (e->op != AGX_AVD_ESC_OP_STATUS)
            e->nt_status = (int32_t)STATUS_DEVICE_NOT_READY;
        return TRUE;
    }
    if (InterlockedCompareExchange(&w->esc_busy, 1, 0) != 0) {
        e->nt_status = (int32_t)STATUS_DEVICE_BUSY;
        wavd_msg(e, "another AVD escape is running");
        return TRUE;
    }
    RtlZeroMemory(&r, sizeof(r));
    switch (e->op) {
    case AGX_AVD_ESC_OP_STATUS:
        if (w->last_why) { /* B2 fix 2: why the last node-1 job was refused, also when the caller's wait failed */
            char m[96];
            RtlStringCbPrintfA(m, sizeof(m), "last refusal: fence %lu why %lu (%s); preempt drops %lu, warm-ups %lu", w->last_why_fence, w->last_why,
                               agx_avd_job_why_str(w->last_why), w->preempt_cancels, w->warmups);
            wavd_msg(e, m);
        }
        break;
    case AGX_AVD_ESC_OP_POWER_OFF:
        KeClearEvent(&w->done_ev);
        InterlockedExchange(&w->off_req, 1);
        KeSetEvent(&w->work_ev, IO_NO_INCREMENT, FALSE);
        (void)KeWaitForSingleObject(&w->done_ev, Executive, KernelMode, FALSE, NULL);
        wavd_msg(e, "powered off");
        break;
    case AGX_AVD_ESC_OP_POWER_ON:
        /* the cold sequence a node-1 job runs when AVD is off (avdctl `all`), on the worker; the log of the last step is in the driver log */
        r.ioctl = 0;
        wavd_esc_run(w, &r);
        e->avd_status = r.avd_status;
        wavd_msg(e, w->res.msg);
        break;
    case AGX_AVD_ESC_OP_IOCTL: {
        NTSTATUS fst = STATUS_SUCCESS;
        r.ioctl = e->ioctl;
        if (e->in_path[0]) {
            fst = wavd_read_file(e->in_path, e->in_bytes, &r.in);
            r.in_len = e->in_bytes;
        }
        need = NT_SUCCESS(fst) ? agx_avd_esc_out_bytes(e->ioctl, r.in, r.in_len) : 0;
        if (!NT_SUCCESS(fst)) {
            e->nt_status = (int32_t)fst;
            wavd_msg(e, "cannot read in_path (size must equal in_bytes)");
            break;
        }
        if (need == 0 || need > 0x7fffffffull) {
            e->nt_status = (int32_t)STATUS_INVALID_PARAMETER;
            wavd_msg(e, "input header does not give a sane output size");
            break;
        }
        r.out = ExAllocatePool2(POOL_FLAG_PAGED, (SIZE_T)need, WAVD_TAG);
        if (!r.out) {
            e->nt_status = (int32_t)STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        r.out_cap = (ULONG)need;
        wavd_esc_run(w, &r);
        e->avd_status = r.avd_status;
        if (!NT_SUCCESS(r.st)) {
            e->nt_status = (int32_t)r.st;
            wavd_msg(e, "the input blob failed the avdkmd layout check (split)");
            break;
        }
        /* per-frame md5 of the raw frames (the tool crops and compares itself) */
        if (e->ioctl == IOCTL_AVD_DECODE_SEQ || e->ioctl == IOCTL_AVD_DECODE_VP9 || e->ioctl == IOCTL_AVD_DECODE_AV1) {
            const struct avd_seq_out *o = r.out;
            uint32_t k;
            if (r.out_len >= sizeof(*o)) {
                e->bytes_per_frame = o->bytes_per_frame;
                for (k = 0; k < o->nframes_done && k < AGX_AVD_ESC_MD5_MAX; k++)
                    if (sizeof(*o) + (uint64_t)(k + 1) * o->bytes_per_frame <= r.out_len)
                        agx_avd_md5((const uint8_t *)(o + 1) + (size_t)k * o->bytes_per_frame, o->bytes_per_frame, e->md5[k]);
                e->nframes = k;
            }
        } else if (e->ioctl == IOCTL_AVD_DECODE && r.out_len >= sizeof(struct avd_dec_out)) {
            const struct avd_dec_out *o = r.out;
            e->bytes_per_frame = o->nv12_bytes;
            agx_avd_md5((const uint8_t *)(o + 1), r.out_len - sizeof(*o), e->md5[0]);
            e->nframes = 1;
        }
        fst = wavd_write_file(e->out_path, r.out, r.out_len);
        if (!NT_SUCCESS(fst)) {
            e->nt_status = (int32_t)fst;
            wavd_msg(e, "cannot write out_path");
        } else {
            e->out_bytes = r.out_len;
        }
        break;
    }
    default:
        break;
    }
    if (r.in)
        ExFreePoolWithTag(r.in, WAVD_TAG);
    if (r.out)
        ExFreePoolWithTag(r.out, WAVD_TAG);
    wavd_fill_status(w, e);
    InterlockedExchange(&w->esc_busy, 0);
    return TRUE;
}
