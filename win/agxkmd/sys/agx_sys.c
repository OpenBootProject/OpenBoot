// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxsys: a plain WDM function driver that hosts the agxkmd core (core/agx_bringup.h) with no dxgkrnl and no display class
 * (milestone M2). Loading any Display-class driver blanks the panel on this machine (dxgkrnl takes the adapter over), so the same
 * core runs here behind a System-class device on the same ACPI node (ACPI\OBG0001) instead. Compiled with the EWDK
 * (tools/win/build-agxkmd.sh agxsys target), never run against hardware.
 *
 * The agx_os implementation is wddm/agx_os_wdm.c unchanged (MMIO windows, coherent memory, log, the guest-RAM P-LOG mirror,
 * map_phys); this file provides what the WDDM glue gets from dxgkrnl, in plain WDM form:
 *   - agx_os.sync_isr   a KSPIN_LOCK gate (the callback runs at DISPATCH_LEVEL) and, while interrupts are connected, KeSynchronizeExecution on
 *                       a connected interrupt object inside the gate (the ISR and the callback never overlap). Poll mode (the default): the
 *                       mailbox is polled (dev.asc_outbox_late = 1, Ruling D-14) and the gate only serialises the poll DPC, the queue DPC and
 *                       the PASSIVE_LEVEL bring-up against each other.
 *   - interrupt mode    (task H, run B5; registry value IrqMask, default 0 = poll): IoConnectInterruptEx on the translated _CRS vectors named by
 *                       the mask, one ISR (the WDDM glue's: mailbox pull + status ack, then queue the DPC), the DPC of the poll path, the poll
 *                       timer kept as a watchdog at WatchdogMs, per-vector counters and a storm guard (core/agx_irqg.h) that disconnects a
 *                       vector that interrupts without work (IoDisconnectInterruptEx from a work item) and goes back to the 1 ms poll.
 *   - agx_os.queue_dpc  KeInsertQueueDpc on a driver DPC whose body is the drain AgxDdiDpcRoutine runs.
 *   - the _DSM          IOCTL_ACPI_EVAL_METHOD sent to the lower device (the ACPI PDO) with the byte image core/agx_dsm.c builds
 *                       instead of the dxgkrnl ACPI callback. The core's agx_dsm_fetch interface (the evaluator callback) is unchanged.
 * START_DEVICE: forward down, arm the log mirror (before anything else logs, so the resource list is in the P-LOG), take the translated memory resources exactly like agx_wddm_take_resources, fill the
 * hardware-proven bring-up inputs (the same ones openboot/src/agx_fwboot*.c passes at EL2), fetch the handoff and shared-L2 regions from
 * the _DSM, run agx_bringup_run, and on success start the 1 ms poll timer. User-mode interface: agxsys_ioctl.h (log page read, first-light rerun). */
#include <ntddk.h>
#include <initguid.h>
#include <acpiioct.h>
#include <ntstrsafe.h>

#include "agx.h"
#include "agx_attach.h"
#include "agx_bringup.h"
#include "agx_chan.h"
#include "agx_crs.h"
#include "agx_dsm.h"
#include "agx_regq.h"
#include "agx_fwinit.h"
#include "agx_fwring.h"
#include "agx_gpu.h"
#include "agx_gpu_light.h"
#include "agx_handoff.h"
#include "agx_irq.h"
#include "agx_irqg.h"
#include "agx_mm.h"
#include "agx_os_wdm.h"
#include "agx_regs.h"
#include "agx_rndjob.h"
#include "agx_rtkit.h"
#include "agx_submit.h"
#include "agx_uat.h"
#include "agxsys_ioctl.h"

#define AGXSYS_POOL_TAG 'sxgA'

/* Period of the outbox poll timer in ms (the WDDM glue's AGX_WDDM_POLL_PERIOD_MS). */
#define AGXSYS_POLL_PERIOD_MS 1

/* the last records of the P-LOG kept for lines that start with "agxsys:" (agx_logbuf keep): B2 filled the 68 free records with the bring-up and left 12; interrupt mode and the render job write about 20 */
#define AGXSYS_LOG_KEEP 48

/* The build tag every start logs ("agxsys: version ..."): a second build with a different tag is how a replaced binary is told from the first one (R3). Set with /DAGXSYS_BUILD_TAG=\"...\" at build time. */
#ifndef AGXSYS_BUILD_TAG
#define AGXSYS_BUILD_TAG "attach-v1"
#endif

/* S13a: the hardware-proven bring-up inputs (interface magic 3514.60, RTKit buffer class 0x3, role 1 power control, the generated KSM layout ...) are the shared core's
 * agx_gpu_light_inputs, the same values the EL2 monitor passes; this file no longer carries its own copy. */

/* ---- parameters (task H, runs C0..C4) ---------------------------------------------------------------------------------------------------------------------------------------
 * Read once at StartDevice from the service key's Parameters subkey (REG_DWORD unless noted); a missing key or value = the compile-time default (the /D name overrides it at build time).
 * The INF writes the defaults (AddReg), the guest command file of a run changes them with `reg add` between drvload and the PnP rescan (WinPE's registry is in RAM). Values are clamped; the effective set is
 * logged as one "agxsys: params" record.
 *   IrqMask          bit i = connect the i-th _CRS interrupt (translated order: 0 = gfx-asc outbox INTID 140, 1 = sgx MCW DS-ID 141, 2 = sgx SAPT 142; 3..6 = the gfx1-asc lines 144..147 of an
 *                    AGX_GUEST_FW1_IRQ image, roles unknown: they find no work and the storm guard stops them). 0 = poll mode (default).
 *   IrqStormLimit    interrupts without work in one window that count as a storm (default 256)
 *   IrqStormWindowMs the window (default 100 ms)
 *   WatchdogMs       poll period while at least one vector is connected (default 20 ms; poll mode keeps 1 ms; after a storm the poll goes back to 1 ms)
 *   SummaryMs        period of the counter summaries in the P-LOG (default 3000; the first is the vectors + total, the 20th the last: total only)
 *   RenderJob        1 = run the render job of a bridge container after the compute job (default 0: the old "no source" line)
 *   RenderMs         the wait per render job (default 10000)
 *   RenderBase (SZ)  the container's path without extension, NT form (default \??\C:\agx\render\ub_tri0): <base>.rpl .crc .exp .rgba .mask are read at PASSIVE_LEVEL */
#ifndef AGXSYS_DEF_IRQ_MASK
#define AGXSYS_DEF_IRQ_MASK 0u
#endif
#ifndef AGXSYS_DEF_STORM_LIMIT
#define AGXSYS_DEF_STORM_LIMIT 256u
#endif
#ifndef AGXSYS_DEF_STORM_WINDOW_MS
#define AGXSYS_DEF_STORM_WINDOW_MS 100u
#endif
#ifndef AGXSYS_DEF_WATCHDOG_MS
#define AGXSYS_DEF_WATCHDOG_MS 20u
#endif
#ifndef AGXSYS_DEF_SUMMARY_MS
#define AGXSYS_DEF_SUMMARY_MS 3000u
#endif
#ifndef AGXSYS_DEF_RENDER_JOB
#define AGXSYS_DEF_RENDER_JOB 0u
#endif
#ifndef AGXSYS_DEF_RENDER_MS
#define AGXSYS_DEF_RENDER_MS 10000u
#endif
#define AGXSYS_DEF_RENDER_BASE L"\\??\\C:\\agx\\render\\ub_tri0"
#define AGXSYS_RENDER_BASE_CCH 200u
#define AGXSYS_MAX_CRS 16u

struct agxsys_params {
    ULONG irq_mask, storm_limit, storm_window_ms, watchdog_ms, summary_ms, render_job, render_ms;
};

typedef struct agxsys_dev AGXSYS_DEV;

/* one interrupt of the _CRS list that may be connected: ServiceContext of its ISR */
typedef struct agxsys_vec {
    AGXSYS_DEV *a;
    unsigned idx;                  /* position among the _CRS interrupts = index in agx_irqg */
    PKINTERRUPT obj;
    volatile LONG active;          /* the ISR works only while set (cleared by the storm guard under the interrupt lock, and at disconnect) */
    BOOLEAN wanted, connected;
    ULONG vector, level, group;
    KAFFINITY affinity;
    USHORT flags;
    UCHAR share;
} AGXSYS_VEC;

struct agxsys_dev {
    struct agx_gpu g; /* first. S13a: the device state of the shared core (core/agx_gpu.h, the struct the EL2 monitor runs): dev, uat, rtkit, fw, chans, handoff, bu, mm, the rings of both
                       * roles (fwr, fwr1), the devctl request and fence (sub), the KSM queues (ksm), the role-1 instance (fw1) and the render context */
    agx_os_wdm os;
    struct agx_regions regions;
    KSPIN_LOCK sync_lock; /* agx_os.sync_isr */
    KDPC queue_dpc;       /* agx_os.queue_dpc */
    KTIMER poll_timer;
    KDPC poll_dpc;
    volatile LONG poll_on;
    volatile LONG poll_last_st;
    volatile LONG poll_events;
    volatile LONG drain_busy;
    volatile LONG fwr_stop_logged;
    volatile LONG fwr_consumed;
    volatile LONG submit_err_logged;
    volatile LONG hw_up; /* resources are taken: StopDevice / RemoveDevice run the teardown once */
    struct agx_irq_logmemo irq_log;
    IO_REMOVE_LOCK remove_lock;
    PDEVICE_OBJECT fdo;
    PDEVICE_OBJECT lower;
    PDEVICE_OBJECT pdo;
    /* task H run B5: interrupt mode */
    struct agxsys_params prm;
    WCHAR render_base_buf[AGXSYS_RENDER_BASE_CCH];
    UNICODE_STRING render_base;
    struct agx_irqg irqg;
    AGXSYS_VEC vec[AGX_IRQG_MAXV];
    unsigned nvec;                 /* _CRS interrupts seen (<= AGX_IRQG_MAXV) */
    KSPIN_LOCK isr_lock;           /* the interrupt spin lock all connected vectors share */
    PKINTERRUPT volatile sync_intr;/* the object agx_os.sync_isr runs callbacks on; NULL = no vector connected, the gate lock alone */
    KIRQL sync_irql;
    volatile LONG irq_live;        /* vectors connected and not stopped */
    volatile LONG svc_on;          /* the DPC may run the ring service (after the first-light jobs, which drain the rings themselves) */
    volatile LONG storm_mask;      /* vectors the guard stopped and the work item has not disconnected yet */
    volatile LONG pending_irq;
    volatile LONG sapt_logged;
    volatile LONG wd_ticks;
    volatile LONG poll_fast;       /* the poll timer runs at 1 ms (poll mode, or after a storm) */
    PIO_WORKITEM storm_wi;
    volatile LONG storm_wi_busy;
    KTIMER sum_timer;
    KDPC sum_dpc;
    ULONG stop_step; /* h-r2: step counter of the stop path (AGXSYS_STEP) */
    /* user-mode interface (agxsys_ioctl.h) */
    KMUTEX job_mutex;              /* held for the whole of a rerun and for the whole of a stop: a stop waits for the job, a rerun never waits (try-acquire, STATUS_DEVICE_BUSY) */
    volatile LONG rerun_busy;      /* a rerun is in flight (QUERY_REMOVE refuses meanwhile) */
    ULONG rerun_n;
    _Bool rr_pass;                 /* the last render job ran to a verdict and passed */
    UNICODE_STRING ifname;         /* the device interface symbolic link, Buffer NULL = not registered */
    _Bool if_on;                   /* the interface is enabled */
    volatile LONG sum_on, sum_tick;
    struct agx_crs_pair crs[AGXSYS_MAX_CRS];
    unsigned ncrs;
    /* detach / attach */
    _Bool pers;                    /* the reserved range is mapped and the allocator takes its blocks from it */
    _Bool attached;                /* this start attached to the running firmware (queue setup is not sent again) */
    _Bool detached;                /* the detach ran: StartDevice of the next instance attaches */
    uint32_t cycle;                /* detach count of the descriptor this instance attached to (0 = booted) */
    uint64_t t_start_us;
    const struct agx_desc *desc_for_attach;
    _Bool desc_alive_for_attach;
    size_t pool_high_start;        /* the pool's high-water mark when this instance began: what it leaves behind is the difference at the detach */
};

static WCHAR g_reg_path[256]; /* the service key (DriverEntry's RegistryPath), for the Parameters subkey */

/* inst-002: every step of DriverEntry / AddDevice leaves its NTSTATUS in DbgPrintEx and in the service key (LastStep, REG_SZ), and a failing step also in LastStartFail (REG_SZ): the P-LOG page does not exist yet
 * at that point and a failed AddDevice leaves no other trace. PASSIVE_LEVEL only. */
static void agxsys_trace(const char *step, NTSTATUS st, _Bool fail)
{
    WCHAR wstep[64];
    WCHAR val[128];
    size_t i = 0;

    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "agxsys: %s: 0x%08lx%s\n", step, (unsigned long)st, fail ? " FAILED" : "");
    if (g_reg_path[0] == 0 || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    for (; step[i] != 0 && i < 63; i++)
        wstep[i] = (WCHAR)(unsigned char)step[i];
    wstep[i] = 0;
    if (!NT_SUCCESS(RtlStringCbPrintfW(val, sizeof val, L"%ws status 0x%08lx", wstep, (unsigned long)st)))
        return;
    (void)RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, g_reg_path, L"LastStep", REG_SZ, val, (ULONG)((wcslen(val) + 1) * sizeof(WCHAR)));
    if (fail)
        (void)RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, g_reg_path, L"LastStartFail", REG_SZ, val, (ULONG)((wcslen(val) + 1) * sizeof(WCHAR)));
}

/* ---- agx_os: lock and DPC ------------------------------------------------------------------ */

static AGXSYS_DEV *agxsys_of_os(agx_os *os)
{
    return CONTAINING_RECORD((agx_os_wdm *)os, AGXSYS_DEV, os);
}

/* agx_os.sync_isr: runs fn with the ISR excluded. Poll mode: under sync_lock at DISPATCH_LEVEL (the gate every caller shares). Interrupt mode: the same gate, and inside it KeSynchronizeExecution on a connected
 * interrupt object, which takes the interrupt spin lock all the connected vectors share (isr_lock), so the callback and any ISR never overlap. sync_intr changes only under the gate (agxsys_irq_drop_sync), and
 * a vector's object is disconnected only after sync_intr stopped naming it, so no caller can reach a freed object. The core's callbacks are a few register accesses and ring stores, never a wait or a log.
 * Callable at <= DISPATCH_LEVEL, as agx_rtkit_poll's callers are. */
struct agxsys_sync {
    void (*fn)(void *ctx);
    void *ctx;
};

static BOOLEAN agxsys_sync_thunk(PVOID Context)
{
    struct agxsys_sync *s = Context;

    s->fn(s->ctx);
    return TRUE;
}

static _Bool agxsys_sync_isr(agx_os *os, void (*fn)(void *ctx), void *ctx)
{
    AGXSYS_DEV *d = agxsys_of_os(os);
    KIRQL irql;

    KeAcquireSpinLock(&d->sync_lock, &irql);
    if (d->sync_intr != NULL) {
        struct agxsys_sync s = {fn, ctx};

        (void)KeSynchronizeExecution(d->sync_intr, agxsys_sync_thunk, &s);
    } else {
        fn(ctx);
    }
    KeReleaseSpinLock(&d->sync_lock, irql);
    return 1;
}

static void agxsys_queue_dpc(agx_os *os)
{
    AGXSYS_DEV *d = agxsys_of_os(os);

    KeInsertQueueDpc(&d->queue_dpc, NULL, NULL); /* FALSE = already queued, which is the same as queued */
}

/* The ring service the poll path always ran after the mailbox: the firmware->host ring drain and the completion of a pending devctl request, one instance at a time (drain_busy). The poll timer's DPC runs it
 * every tick; in interrupt mode the interrupt DPC runs it too (once svc_on: until then the first-light jobs drain the rings themselves at PASSIVE_LEVEL and a second consumer would race them). */
static void agxsys_service(AGXSYS_DEV *a)
{
    if (InterlockedCompareExchange(&a->drain_busy, 1, 0) == 0) {
        unsigned drained = agx_gpu_drain_both(&a->g);
        agx_status sst;

        if (drained)
            InterlockedAdd(&a->fwr_consumed, (LONG)drained);
        sst = agx_submit_poll(&a->g.dev, &a->g.sub);
        if (sst != AGX_OK && sst != AGX_EAGAIN && InterlockedExchange(&a->submit_err_logged, 1) == 0)
            agx_log(&a->os.os, "poll: agx_submit_poll status %d\n", (int)sst);
        if (a->g.fwr.bound && !agx_fwring_ready(&a->g.fwr) && InterlockedExchange(&a->fwr_stop_logged, 1) == 0)
            agx_log(&a->os.os, "fwring: a ring stopped on a protocol error; not drained again until the next bind\n");
        InterlockedExchange(&a->drain_busy, 0);
    }
}

/* ---- interrupt mode ------------------------------------------------------------------------- */

static void agxsys_on_irq_event(agx_dev *dev, enum agx_irq_src src)
{
    AGXSYS_DEV *a = CONTAINING_RECORD(dev->os, AGXSYS_DEV, os.os);

    InterlockedOr(&a->pending_irq, 1L << (int)src);
}

/* The ISR of every connected vector (DIRQL, the shared interrupt lock held). The same body as the WDDM glue's (AgxDdiInterruptRoutine): nothing is touched until the firmware's ready word has passed the outbox to the
 * DPC; then the outbox FIFO is popped into the receive ring (the level line AIC 2800 follows the FIFO count and has no ack, so an ISR that only queued a DPC would be re-entered forever) and the sgx status of
 * MCW / SAPT is read and acked (agx_irq_dispatch: the SAPT fault block is latched once and never acked, the line is latched in the EL2 forwarder: its EOI lowers it). Counts the interrupt and judges it for the storm
 * guard (an interrupt that found no work); a tripped vector stops working here (active cleared) and the DPC queues the work item that disconnects it. Returns whether it found work. */
static BOOLEAN agxsys_isr(PKINTERRUPT Interrupt, PVOID Context)
{
    AGXSYS_VEC *v = (AGXSYS_VEC *)Context;
    AGXSYS_DEV *a = v->a;
    uint64_t now;
    uint32_t status;
    BOOLEAN outbox;
    BOOLEAN work;
    enum agx_irqg_ret r;

    UNREFERENCED_PARAMETER(Interrupt);
    if (!v->active)
        return FALSE;
    if (!agx_rtkit_isr_gate(&a->g.dev)) /* not armed: counts the early interrupt, reads nothing */
        return FALSE;
    now = (uint64_t)KeQueryInterruptTime();
    outbox = agx_rtkit_isr_pull(&a->g.dev) ? TRUE : FALSE; /* queues the DPC itself when it moved a word */
    status = agx_irq_read_status(&a->g.dev);
    if (status)
        agx_irq_dispatch(&a->g.dev, status, agxsys_on_irq_event); /* dispatch acks the sources itself */
    work = (outbox || status) ? TRUE : FALSE;
    r = agx_irqg_isr(&a->irqg, v->idx, now, work);
    if (r == AGX_IRQG_STORM) {
        InterlockedExchange(&v->active, 0);
        InterlockedOr(&a->storm_mask, 1L << v->idx);
        KeInsertQueueDpc(&a->queue_dpc, NULL, NULL);
    } else if (work) {
        KeInsertQueueDpc(&a->queue_dpc, NULL, NULL);
    }
    return work;
}

struct agxsys_acct {
    AGXSYS_DEV *a;
    uint64_t now;
};

static void agxsys_acct_fn(void *ctx)
{
    struct agxsys_acct *c = ctx;

    (void)agx_irqg_dpc(&c->a->irqg, c->now);
}

static void agxsys_poll_set_period(AGXSYS_DEV *a, ULONG ms);
static IO_WORKITEM_ROUTINE agxsys_storm_work;

/* The interrupt DPC (also what agx_os.queue_dpc queues from isr_pull, in poll mode too): the latency accounting under the interrupt lock, the mailbox (the one ring consumer after bring-up), then, once svc_on, the
 * poll path's ring service; the storm work item when the guard stopped a vector. */
static KDEFERRED_ROUTINE agxsys_queue_dpc_routine;

static VOID agxsys_queue_dpc_routine(PKDPC Dpc, PVOID DeferredContext, PVOID SystemArgument1, PVOID SystemArgument2)
{
    AGXSYS_DEV *d = (AGXSYS_DEV *)DeferredContext;
    uint32_t events = 0;
    agx_status st;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);
    if (d->irq_live != 0) {
        struct agxsys_acct c = {d, (uint64_t)KeQueryInterruptTime()};

        (void)agxsys_sync_isr(&d->os.os, agxsys_acct_fn, &c);
    }
    st = agx_rtkit_dpc_drain(&d->g.dev, &events);
    if (st != AGX_OK)
        agx_log(&d->os.os, "mailbox drain: status %d\n", (int)st);
    if (d->svc_on)
        agxsys_service(d);
    if (d->g.dev.sapt_fatal && InterlockedExchange(&d->sapt_logged, 1) == 0)
        agx_log(&d->os.os, "agxsys: SAPT access violation latched, ERR_STATUS_0 0x%x (the device is not acked, it gets no more work)\n", (unsigned)d->g.dev.sapt_fault.status);
    if (d->storm_mask != 0 && d->storm_wi != NULL && InterlockedCompareExchange(&d->storm_wi_busy, 1, 0) == 0)
        IoQueueWorkItem(d->storm_wi, agxsys_storm_work, DelayedWorkQueue, d);
}

/* ---- resources ----------------------------------------------------------------------------- */

/* The window rules of agx_wddm_take_resources (see there for the facts): one window of AGX_GFX_WIN_LEN at the GPU window, or the older
 * length-matched descriptors; every memory descriptor is mapped. Interrupt descriptors are logged here and remembered by agxsys_crs_collect; agxsys_irq_connect connects the ones IrqMask names. */
static NTSTATUS agxsys_take_resources(AGXSYS_DEV *a, PCM_RESOURCE_LIST list)
{
    agx_os *os = &a->os.os;
    PCM_PARTIAL_RESOURCE_LIST prl;

    if (!list || list->Count == 0) {
        agx_log(os, "no translated resources: the ACPI node needs _CRS memory\n");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    prl = &list->List[0].PartialResourceList;
    for (ULONG i = 0; i < prl->Count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &prl->PartialDescriptors[i];

        switch (d->Type) {
        case CmResourceTypeMemory: {
            uint64_t pa = (uint64_t)d->u.Memory.Start.QuadPart;
            uint64_t len = d->u.Memory.Length;

            if (agx_os_wdm_map(&a->os, pa, len) != AGX_OK)
                return STATUS_INSUFFICIENT_RESOURCES;
            agx_log(os, "window PA 0x%llx len 0x%llx\n", (unsigned long long)pa, (unsigned long long)len);
            if (len == AGX_GFX_WIN_LEN) {
                a->g.dev.gfx_base = pa;
                a->g.dev.gfx_len = len;
            } else if (len == AGX_ASC_GFX_LEN) {
                a->g.dev.asc_base = pa;
            } else if (len != AGX_GFX_FENDER_WIN_LEN && len != AGX_ASC_GFX_RVBAR_LEN) {
                agx_log(os, "unexpected window length 0x%llx, mapped but unused\n", (unsigned long long)len);
            }
            break;
        }
        case CmResourceTypeInterrupt:
            agx_log(os, "interrupt vector %lu level %lu in _CRS (connected by agxsys_irq_connect when IrqMask names it)\n", d->u.Interrupt.Vector, d->u.Interrupt.Level);
            break;
        default:
            agx_log(os, "resource type %u ignored\n", d->Type);
            break;
        }
    }
    if (a->g.dev.gfx_base && !a->g.dev.asc_base) {
        a->g.dev.asc_base = a->g.dev.gfx_base + AGX_OFF_ASC_GFX;
        agx_log(os, "one GPU window: gfx-asc at window + 0x%x = 0x%llx\n", (unsigned)AGX_OFF_ASC_GFX, (unsigned long long)a->g.dev.asc_base);
    }
    if (a->g.dev.gfx_base && a->g.dev.asc_base != a->g.dev.gfx_base + AGX_OFF_ASC_GFX) {
        agx_log(os, "gfx-asc window 0x%llx is not GPU window 0x%llx + 0x%x: wrong _CRS\n", (unsigned long long)a->g.dev.asc_base,
                (unsigned long long)a->g.dev.gfx_base, (unsigned)AGX_OFF_ASC_GFX);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (a->g.dev.gfx_base != AGX_GFX_WIN_BASE || a->g.dev.asc_base != AGX_ASC_GFX_BASE)
        agx_log(os, "windows differ from the observation (gfx 0x%llx asc 0x%llx)\n", (unsigned long long)a->g.dev.gfx_base,
                (unsigned long long)a->g.dev.asc_base);
    if (!a->g.dev.gfx_base) {
        agx_log(os, "GPU window (length 0x%llx) missing from _CRS\n", (unsigned long long)AGX_GFX_WIN_LEN);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    return STATUS_SUCCESS;
}

/* the exclusive end of Windows-owned RAM (agx_wddm_winram_top): max end of MmGetPhysicalMemoryRanges, 0 when the query fails */
static uint64_t agxsys_winram_top(void)
{
    PPHYSICAL_MEMORY_RANGE ranges = MmGetPhysicalMemoryRanges();
    uint64_t top = 0;

    if (ranges != NULL) {
        for (PPHYSICAL_MEMORY_RANGE r = ranges; r->BaseAddress.QuadPart != 0 || r->NumberOfBytes.QuadPart != 0; r++) {
            uint64_t end = (uint64_t)r->BaseAddress.QuadPart + (uint64_t)r->NumberOfBytes.QuadPart;

            if (end > top)
                top = end;
        }
        ExFreePool(ranges);
    }
    return top;
}

/* ---- the _DSM through the ACPI PDO ---------------------------------------------------------- */

/* The evaluator for agx_dsm_fetch: IOCTL_ACPI_EVAL_METHOD (buffered, input and output share one system buffer) sent to the lower device. The
 * core builds the V1 complex-input image (signature, 'MSD_' method name, arguments), which is the layout this IOCTL takes. Returns the NTSTATUS
 * (negative = failure). PASSIVE_LEVEL. */
static int32_t agxsys_dsm_eval(void *ctx, uint8_t *in, uint32_t insz, uint8_t *out, uint32_t outsz)
{
    AGXSYS_DEV *a = (AGXSYS_DEV *)ctx;
    ULONG cap = insz > outsz ? insz : outsz;
    PUCHAR buf;
    KEVENT ev;
    IO_STATUS_BLOCK iosb;
    PIRP irp;
    NTSTATUS st;

    buf = ExAllocatePool2(POOL_FLAG_NON_PAGED, cap, AGXSYS_POOL_TAG);
    if (!buf)
        return (int32_t)STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(buf, in, insz);
    KeInitializeEvent(&ev, NotificationEvent, FALSE);
    RtlZeroMemory(&iosb, sizeof(iosb));
    irp = IoBuildDeviceIoControlRequest(IOCTL_ACPI_EVAL_METHOD, a->lower, buf, insz, buf, outsz, FALSE, &ev, &iosb);
    if (!irp) {
        ExFreePoolWithTag(buf, AGXSYS_POOL_TAG);
        return (int32_t)STATUS_INSUFFICIENT_RESOURCES;
    }
    st = IoCallDriver(a->lower, irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
        st = iosb.Status;
    }
    if (NT_SUCCESS(st))
        RtlCopyMemory(out, buf, outsz);
    ExFreePoolWithTag(buf, AGXSYS_POOL_TAG);
    return (int32_t)st;
}

/* agx_wddm_fetch_regions: the handoff and shared-L2 regions from the _DSM; absent on any failure (the ladder then stops at the handoff or
 * shared-l2 step by design). */
static void agxsys_fetch_regions(AGXSYS_DEV *a)
{
    agx_status st;

    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    a->g.handoff.pa = 0;
    a->g.handoff.size = 0;
    a->g.fw.params.shl2_pa = 0;
    a->g.fw.params.shl2_size = 0;
    st = agx_dsm_fetch(&a->os.os, agxsys_dsm_eval, a, &a->regions);
    if (st != AGX_OK || !a->regions.present) {
        agx_log(&a->os.os, "agx: dsm regions absent (%d), bring-up continues without the handoff region\n", (int)st);
        return;
    }
    a->g.handoff.pa = a->regions.base[AGX_RG_HANDOFF];
    a->g.handoff.size = a->regions.size[AGX_RG_HANDOFF];
    a->g.fw.params.shl2_pa = a->regions.base[AGX_RG_SHARED_L2];
    a->g.fw.params.shl2_size = a->regions.size[AGX_RG_SHARED_L2];
    agx_log(&a->os.os, "agx: dsm regions present, handoff pa 0x%llx size 0x%llx, shared-l2 pa 0x%llx size 0x%llx\n",
            (unsigned long long)a->g.handoff.pa, (unsigned long long)a->g.handoff.size, (unsigned long long)a->g.fw.params.shl2_pa,
            (unsigned long long)a->g.fw.params.shl2_size);
}

/* ---- bring-up, poll, teardown --------------------------------------------------------------- */

/* The first-light sequence of core/agx_gpu_light.h at PASSIVE_LEVEL, run BEFORE the poll timer starts (agx_gpu_wait polls the outboxes and drains the rings itself, and the poll
 * DPC must not be a second consumer meanwhile; in interrupt mode the interrupt DPC runs the mailbox only until svc_on): queue setup through the DataMaster ring, one compute job of the kernel
 * table (the hardware's `agxfw kern 240`), one render job. Each outcome is one P-LOG line ("agxsys:" prefix, kept at the tail of the log mirror) and none stops the start.
 * The render job: RenderJob = 0 (default): no source, agx_gpu_light_render says AGX UNRESOLVED(replay-source) and returns AGX_EUNRESOLVED (the line of runs B1..B3); RenderJob = 1: the bridge container
 * files of RenderBase through agx_rj_run (agxsys_render_job below). */
#define AGXSYS_JOB_MS 3000u

static _Bool agxsys_render_job(AGXSYS_DEV *a);

/* the first-light jobs: compute kernel 240, then the render job (RenderJob 1) or the old "no source" line. Needs the queue setup done. Returns AGXSYS_RERUN_* bits. PASSIVE_LEVEL, poll timer stopped. */
static ULONG agxsys_run_jobs(AGXSYS_DEV *a)
{
    struct agx_gpu_light_job job;
    struct agx_gpu_light_render rr;
    ULONG fl = 0;
    agx_status st;

    st = agx_gpu_light_compute(&a->g, AGX_GPU_LIGHT_KERNEL, AGXSYS_JOB_MS, &job);
    agx_log(&a->os.os, "agxsys: first light: compute kernel %u status %d (outcome %d, %u of the checked words wrong, %u stray, %u ms)%s\n", (unsigned)AGX_GPU_LIGHT_KERNEL, (int)st,
            (int)job.outcome, (unsigned)job.bad, (unsigned)job.stray, (unsigned)job.steps, st == AGX_OK ? " PASS" : " FAIL");
    if (st == AGX_OK)
        fl |= AGXSYS_RERUN_COMPUTE_PASS;
    if (a->prm.render_job) {
        fl |= AGXSYS_RERUN_RENDER_RAN;
        if (agxsys_render_job(a))
            fl |= AGXSYS_RERUN_RENDER_PASS;
        return fl;
    }
    st = agx_gpu_light_render(&a->g, NULL, 0, NULL, 0, 1, AGXSYS_JOB_MS, &rr);
    agx_log(&a->os.os, "agxsys: first light: render status %d (%d = AGX UNRESOLVED(replay-source))\n", (int)st, (int)AGX_EUNRESOLVED);
    return fl;
}

static void agxsys_first_light(AGXSYS_DEV *a)
{
    agx_status st;

    if (a->attached) { /* the firmware still has the queue registered (the descriptor says so): a second registration would be a second message it was never asked for */
        st = a->g.dm_done ? AGX_OK : AGX_EPOLICY;
        agx_log(&a->os.os, "agxsys: first light: queue setup kept from the earlier instance, status %d, GPU perf state 0x%x\n", (int)st, (unsigned)agx_rd32(&a->os.os, a->g.dev.gfx_base + 0xd4c004));
    } else {
        st = agx_gpu_light_queue_setup(&a->g, AGXSYS_JOB_MS);
        agx_log(&a->os.os, "agxsys: first light: queue setup status %d%s, GPU perf state 0x%x\n", (int)st, st == AGX_OK ? " (done)" : "",
                (unsigned)agx_rd32(&a->os.os, a->g.dev.gfx_base + 0xd4c004));
    }
    if (st != AGX_OK)
        return;
    (void)agxsys_run_jobs(a);
}

static KDEFERRED_ROUTINE agxsys_poll_dpc;

/* agx_wddm_poll_dpc: poll the outbox, then (one instance at a time) drain the firmware rings and complete a pending devctl request. In interrupt mode this is the watchdog: it runs every WatchdogMs and
 * serves everything a lost interrupt would have left (the mailbox of both roles, the rings): the role-1 mailbox has no connected line and is served only here. */
static VOID agxsys_poll_dpc(PKDPC Dpc, PVOID DeferredContext, PVOID SystemArgument1, PVOID SystemArgument2)
{
    AGXSYS_DEV *a = (AGXSYS_DEV *)DeferredContext;
    uint32_t events = 0;
    agx_status st;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);
    InterlockedIncrement(&a->wd_ticks);
    st = agx_gpu_poll_rtkit(&a->g, &events); /* both roles' outboxes, the same call the EL2 monitor makes */
    if (events)
        InterlockedAdd(&a->poll_events, (LONG)events);
    if (InterlockedExchange(&a->poll_last_st, (LONG)st) != (LONG)st)
        agx_log(&a->os.os, "poll: status %d\n", (int)st);
    agxsys_service(a);
}

/* (re)arms the poll timer with the period ms (PASSIVE_LEVEL or DISPATCH_LEVEL: KeSetTimerEx replaces a pending timer) */
static void agxsys_poll_set_period(AGXSYS_DEV *a, ULONG ms)
{
    LARGE_INTEGER due;

    due.QuadPart = -10000LL * (LONGLONG)ms;
    InterlockedExchange(&a->poll_fast, ms <= AGXSYS_POLL_PERIOD_MS ? 1 : 0);
    KeSetTimerEx(&a->poll_timer, due, (LONG)ms, &a->poll_dpc);
}

static void agxsys_poll_start(AGXSYS_DEV *a)
{
    InterlockedExchange(&a->poll_last_st, AGX_OK);
    InterlockedExchange(&a->poll_on, 1);
    agxsys_poll_set_period(a, a->irq_live != 0 ? a->prm.watchdog_ms : AGXSYS_POLL_PERIOD_MS);
}

/* PASSIVE_LEVEL (KeFlushQueuedDpcs). No agx_rtkit_poll runs after this returns. */
static void agxsys_poll_stop(AGXSYS_DEV *a)
{
    if (InterlockedExchange(&a->poll_on, 0) == 0)
        return;
    KeCancelTimer(&a->poll_timer);
    KeFlushQueuedDpcs();
    agx_log(&a->os.os, "poll stopped: %ld firmware event word(s) seen, %ld ring entr(ies) drained, %ld poll tick(s)\n", (long)a->poll_events,
            (long)a->fwr_consumed, (long)a->wd_ticks);
}

/* ---- parameters ------------------------------------------------------------------------------ */

static ULONG agxsys_clamp(ULONG v, ULONG lo, ULONG hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* PASSIVE_LEVEL. Missing key / value = the compile-time default; the effective values are logged as ONE record. */
static void agxsys_read_params(AGXSYS_DEV *a)
{
    WCHAR path[300];
    struct agxsys_params *p = &a->prm;
    NTSTATUS st = STATUS_OBJECT_NAME_NOT_FOUND;
    UNICODE_STRING dflt;
    static const struct agx_regq_dw dw[] = {{L"IrqMask", offsetof(struct agxsys_params, irq_mask)},
              {L"IrqStormLimit", offsetof(struct agxsys_params, storm_limit)},
              {L"IrqStormWindowMs", offsetof(struct agxsys_params, storm_window_ms)},
              {L"WatchdogMs", offsetof(struct agxsys_params, watchdog_ms)},
              {L"SummaryMs", offsetof(struct agxsys_params, summary_ms)},
              {L"RenderJob", offsetof(struct agxsys_params, render_job)},
              {L"RenderMs", offsetof(struct agxsys_params, render_ms)}};
    RTL_QUERY_REGISTRY_TABLE q[AGX_REGQ_SLOTS(dw)]; /* sized from dw[]: values + RenderBase + terminator */

    p->irq_mask = AGXSYS_DEF_IRQ_MASK;
    p->storm_limit = AGXSYS_DEF_STORM_LIMIT;
    p->storm_window_ms = AGXSYS_DEF_STORM_WINDOW_MS;
    p->watchdog_ms = AGXSYS_DEF_WATCHDOG_MS;
    p->summary_ms = AGXSYS_DEF_SUMMARY_MS;
    p->render_job = AGXSYS_DEF_RENDER_JOB;
    p->render_ms = AGXSYS_DEF_RENDER_MS;
    RtlInitUnicodeString(&dflt, AGXSYS_DEF_RENDER_BASE);
    RtlZeroMemory(a->render_base_buf, sizeof a->render_base_buf);
    RtlCopyMemory(a->render_base_buf, dflt.Buffer, dflt.Length);
    a->render_base.Buffer = a->render_base_buf;
    a->render_base.Length = dflt.Length;
    a->render_base.MaximumLength = (USHORT)(sizeof a->render_base_buf - sizeof(WCHAR));
    if (g_reg_path[0] != 0 && NT_SUCCESS(RtlStringCbPrintfW(path, sizeof path, L"%ws\\Parameters", g_reg_path))) {
        agx_regq_build(q, (unsigned)(sizeof q / sizeof q[0]), dw, AGX_REGQ_COUNT(dw), p, L"RenderBase", &a->render_base);
        st = RtlQueryRegistryValues(RTL_REGISTRY_ABSOLUTE, path, q, NULL, NULL);
    }
    p->irq_mask &= 0x7fu;
    p->storm_limit = agxsys_clamp(p->storm_limit, 8, 100000);
    p->storm_window_ms = agxsys_clamp(p->storm_window_ms, 1, 10000);
    p->watchdog_ms = agxsys_clamp(p->watchdog_ms, 1, 1000);
    p->summary_ms = agxsys_clamp(p->summary_ms, 100, 600000);
    p->render_job = p->render_job ? 1 : 0;
    p->render_ms = agxsys_clamp(p->render_ms, 100, 120000);
    if (a->render_base.Length == 0 || a->render_base.Length > a->render_base.MaximumLength) { /* an empty / broken string value: the default */
        RtlZeroMemory(a->render_base_buf, sizeof a->render_base_buf);
        RtlCopyMemory(a->render_base_buf, dflt.Buffer, dflt.Length);
        a->render_base.Length = dflt.Length;
    }
    agx_log(&a->os.os, "agxsys: params (registry %s 0x%lx): irq mask 0x%lx storm %lu per %lu ms watchdog %lu ms summary %lu ms render job %lu %lu ms base %wZ\n", NT_SUCCESS(st) ? "ok" : "absent / partial",
            (unsigned long)st, p->irq_mask, p->storm_limit, p->storm_window_ms, p->watchdog_ms, p->summary_ms, p->render_job, p->render_ms, &a->render_base);
}

/* ---- the resource list in the P-LOG (Q-H4) ---------------------------------------------------- */

static void agxsys_crs_fill(struct agx_crs_res *o, const CM_PARTIAL_RESOURCE_DESCRIPTOR *d)
{
    RtlZeroMemory(o, sizeof *o);
    o->share = d->ShareDisposition;
    o->flags = d->Flags;
    switch (d->Type) {
    case CmResourceTypeMemory:
        o->type = AGX_CRS_MEMORY;
        o->start = (uint64_t)d->u.Memory.Start.QuadPart;
        o->len = d->u.Memory.Length;
        break;
    case CmResourceTypeInterrupt:
        o->type = AGX_CRS_INTERRUPT;
        o->vector = d->u.Interrupt.Vector;
        o->level = d->u.Interrupt.Level;
        o->group = 0; /* the line-based descriptor has no group field in this WDK (cmres.h): group 0 */
        o->affinity = (uint64_t)d->u.Interrupt.Affinity;
        break;
    default:
        o->type = 0x100u + d->Type;
        break;
    }
}

/* One pair per resource: the translated and the raw descriptor of the same index (a count mismatch is logged, and the raw side then stays a copy of the translated one past its end). Remembers the interrupt
 * descriptors for the connect step and fills the log-only fields of the counters (translated and raw vector, role by _CRS index). */
static void agxsys_crs_collect(AGXSYS_DEV *a, PCM_RESOURCE_LIST translated, PCM_RESOURCE_LIST raw)
{
    PCM_PARTIAL_RESOURCE_LIST t = &translated->List[0].PartialResourceList;
    PCM_PARTIAL_RESOURCE_LIST r = (raw && raw->Count) ? &raw->List[0].PartialResourceList : NULL;

    a->ncrs = 0;
    a->nvec = 0;
    agx_irqg_init(&a->irqg, AGX_IRQG_MAXV, a->prm.storm_limit, (uint64_t)a->prm.storm_window_ms * 10000ull); /* 100-ns units */
    if (r != NULL && r->Count != t->Count)
        agx_log(&a->os.os, "agxsys: crs: translated list has %lu resources, raw list %lu: pairs are by index and the raw side is unreliable\n", (unsigned long)t->Count, (unsigned long)r->Count);
    for (ULONG i = 0; i < t->Count && a->ncrs < AGXSYS_MAX_CRS; i++) {
        struct agx_crs_pair *p = &a->crs[a->ncrs++];
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &t->PartialDescriptors[i];

        agxsys_crs_fill(&p->tr, d);
        if (r != NULL && i < r->Count)
            agxsys_crs_fill(&p->raw, &r->PartialDescriptors[i]);
        else
            p->raw = p->tr;
        if (d->Type == CmResourceTypeInterrupt && a->nvec < AGX_IRQG_MAXV) {
            AGXSYS_VEC *v = &a->vec[a->nvec];

            v->a = a;
            v->idx = a->nvec;
            v->vector = d->u.Interrupt.Vector;
            v->level = d->u.Interrupt.Level;
            v->group = 0;
            v->affinity = d->u.Interrupt.Affinity;
            v->flags = d->Flags;
            v->share = d->ShareDisposition;
            a->irqg.v[a->nvec].vector = d->u.Interrupt.Vector;
            a->irqg.v[a->nvec].raw = p->raw.vector;
            a->irqg.v[a->nvec].role = (uint8_t)agx_irq_crs_role(a->nvec);
            a->nvec++;
        }
    }
    a->irqg.n = a->nvec;
}

/* ---- connect / disconnect / storm / summary --------------------------------------------------- */

/* level 0: every vector + total + poll; 1: the vectors that were connected or interrupted + total + poll; 2: total + poll */
static void agxsys_irq_log_all(AGXSYS_DEV *a, int level)
{
    if (level <= 1) {
        for (unsigned i = 0; i < a->nvec; i++)
            if (level == 0 || a->irqg.v[i].intr != 0 || a->irqg.v[i].connected)
                agx_irqg_log_vec(&a->irqg, i, 100, &a->os.os);
    }
    agx_irqg_log_total(&a->irqg, 100, &a->os.os);
    agx_log(&a->os.os, "agxsys: irq poll: %s, %ld tick(s), %ld event word(s) by poll, %u early isr, ring overflows %u, live vectors %ld, storm mask 0x%lx%s\n",
            a->poll_fast ? "1 ms" : "watchdog", (long)a->wd_ticks, (long)a->poll_events, (unsigned)agx_rtkit_early_isr_count(&a->g.dev), (unsigned)agx_rtkit_rx_overflow_count(&a->g.dev), (long)a->irq_live,
            (unsigned long)a->storm_mask, a->g.dev.sapt_fatal ? ", SAPT fatal latched" : "");
}

/* PASSIVE_LEVEL, after agx_gpu_light_start succeeded (the ISR works only after the ready word anyway). Connects the vectors IrqMask names: one IoConnectInterruptEx (CONNECT_FULLY_SPECIFIED) each, all with the
 * SAME spin lock (isr_lock) and the highest SynchronizeIrql, so that their ISRs and agx_os.sync_isr (KeSynchronizeExecution on any of them) exclude each other. A vector that fails to connect is logged
 * and left to the poll path. Vectors that are not named (the gfx1-asc ones of an AGX_GUEST_FW1_IRQ image by default) stay unconnected; every _CRS interrupt gets a log line either way. */
static void agxsys_irq_connect(AGXSYS_DEV *a)
{
    KIRQL maxirql = 0;
    unsigned nconn = 0;

    for (unsigned i = 0; i < a->nvec; i++) {
        a->vec[i].wanted = (a->prm.irq_mask & (1u << i)) != 0;
        if (a->vec[i].wanted && (KIRQL)a->vec[i].level > maxirql)
            maxirql = (KIRQL)a->vec[i].level;
    }
    for (unsigned i = 0; i < a->nvec; i++) {
        AGXSYS_VEC *v = &a->vec[i];
        IO_CONNECT_INTERRUPT_PARAMETERS p;
        NTSTATUS st;

        if (!v->wanted) {
            agx_log(&a->os.os, "agxsys: irq[%u] vector %lu level %lu (INTID role %d): not connected (poll mode for this vector)\n", i, v->vector, v->level, (int)agx_irq_crs_role(i));
            continue;
        }
        RtlZeroMemory(&p, sizeof p);
        p.Version = CONNECT_FULLY_SPECIFIED;
        p.FullySpecified.PhysicalDeviceObject = a->pdo;
        p.FullySpecified.InterruptObject = &v->obj;
        p.FullySpecified.ServiceRoutine = agxsys_isr;
        p.FullySpecified.ServiceContext = v;
        p.FullySpecified.SpinLock = &a->isr_lock;
        p.FullySpecified.SynchronizeIrql = maxirql;
        p.FullySpecified.FloatingSave = FALSE;
        p.FullySpecified.ShareVector = (v->share == CmResourceShareShared) ? TRUE : FALSE;
        p.FullySpecified.Vector = v->vector;
        p.FullySpecified.Irql = (KIRQL)v->level;
        p.FullySpecified.InterruptMode = (v->flags & CM_RESOURCE_INTERRUPT_LATCHED) ? Latched : LevelSensitive;
        p.FullySpecified.ProcessorEnableMask = v->affinity;
        p.FullySpecified.Group = (USHORT)v->group;
        InterlockedExchange(&v->active, 1); /* before the connect: the first interrupt can come inside it */
        st = IoConnectInterruptEx(&p);
        if (!NT_SUCCESS(st)) {
            InterlockedExchange(&v->active, 0);
            v->obj = NULL;
            agx_log(&a->os.os, "agxsys: irq[%u] vector %lu level %lu: IoConnectInterruptEx failed 0x%lx, poll serves it\n", i, v->vector, v->level, (unsigned long)st);
            continue;
        }
        v->connected = TRUE;
        a->irqg.v[i].connected = 1;
        nconn++;
        InterlockedIncrement(&a->irq_live);
        if (a->sync_intr == NULL) {
            KIRQL irql;

            a->sync_irql = maxirql;
            KeAcquireSpinLock(&a->sync_lock, &irql); /* the gate: no caller is inside the old sync form while the new one starts */
            a->sync_intr = v->obj;
            KeReleaseSpinLock(&a->sync_lock, irql);
        }
        agx_log(&a->os.os, "agxsys: irq[%u] vector %lu level %lu %s affinity 0x%llx group %lu: connected (role %d)\n", i, v->vector, v->level, (v->flags & CM_RESOURCE_INTERRUPT_LATCHED) ? "latched" : "level",
                (unsigned long long)v->affinity, v->group, (int)agx_irq_crs_role(i));
    }
    if (nconn == 0 && a->prm.irq_mask != 0)
        agx_log(&a->os.os, "agxsys: interrupt mode requested (mask 0x%lx) but no vector connected: poll mode\n", a->prm.irq_mask);
}

/* Stops one connected vector (PASSIVE_LEVEL; the poll timer and the DPCs may run, the interrupt may fire until the disconnect returns, which waits for it): first sync_intr moves off its object (under the gate,
 * to another live vector's object or to NULL), then IoDisconnectInterruptEx, then it is gone. */
static void agxsys_irq_disconnect_one(AGXSYS_DEV *a, AGXSYS_VEC *v)
{
    IO_DISCONNECT_INTERRUPT_PARAMETERS p;
    KIRQL irql;
    PKINTERRUPT obj = v->obj;

    if (!v->connected || obj == NULL)
        return;
    InterlockedExchange(&v->active, 0);
    KeAcquireSpinLock(&a->sync_lock, &irql);
    if (a->sync_intr == obj) {
        PKINTERRUPT other = NULL;

        for (unsigned i = 0; i < a->nvec; i++)
            if (&a->vec[i] != v && a->vec[i].connected && a->vec[i].obj != NULL && a->vec[i].active)
                other = a->vec[i].obj;
        a->sync_intr = other; /* NULL: the gate lock alone again (no live vector, so no ISR touches the device) */
    }
    KeReleaseSpinLock(&a->sync_lock, irql);
    RtlZeroMemory(&p, sizeof p);
    p.Version = CONNECT_FULLY_SPECIFIED;
    p.ConnectionContext.InterruptObject = obj;
    IoDisconnectInterruptEx(&p);
    v->connected = FALSE;
    v->obj = NULL;
    a->irqg.v[v->idx].connected = 0;
    InterlockedDecrement(&a->irq_live);
}

/* The storm guard's work item (PASSIVE_LEVEL): every vector the ISR stopped is disconnected, the fact is logged, and the poll goes back to 1 ms (the watchdog rate was only enough while interrupts served the mailbox). */
static VOID agxsys_storm_work(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    AGXSYS_DEV *a = (AGXSYS_DEV *)Context;
    LONG mask = InterlockedExchange(&a->storm_mask, 0);

    UNREFERENCED_PARAMETER(DeviceObject);
    for (unsigned i = 0; i < a->nvec; i++) {
        if (!(mask & (1L << i)))
            continue;
        agx_log(&a->os.os, "agxsys: STORM GUARD: irq[%u] vector %lu stopped: %u interrupt(s), %u without work, limit %u per %llu us; disconnecting it, the poll serves the device\n", i, a->vec[i].vector,
                (unsigned)a->irqg.v[i].intr, (unsigned)a->irqg.v[i].spurious, (unsigned)a->irqg.limit, (unsigned long long)(a->irqg.window / 10));
        agxsys_irq_disconnect_one(a, &a->vec[i]);
        agx_irqg_log_vec(&a->irqg, i, 100, &a->os.os);
    }
    if (a->poll_on && !a->poll_fast)
        agxsys_poll_set_period(a, AGXSYS_POLL_PERIOD_MS);
    InterlockedExchange(&a->storm_wi_busy, 0);
    if (a->storm_mask != 0 && InterlockedCompareExchange(&a->storm_wi_busy, 1, 0) == 0 && a->storm_wi != NULL) /* another vector tripped meanwhile */
        IoQueueWorkItem(a->storm_wi, agxsys_storm_work, DelayedWorkQueue, a);
}

/* PASSIVE_LEVEL: stop and disconnect every vector (after agxsys_poll_stop: no timer DPC runs any more) and log the final counters. */
static void agxsys_irq_disconnect_all(AGXSYS_DEV *a)
{
    if (a->sum_on && InterlockedExchange(&a->sum_on, 0) != 0)
        KeCancelTimer(&a->sum_timer);
    for (unsigned i = 0; i < a->nvec; i++)
        agxsys_irq_disconnect_one(a, &a->vec[i]);
    KeFlushQueuedDpcs();
    if (a->nvec != 0 && a->irqg.n != 0 && (a->prm.irq_mask != 0 || agx_irqg_total_intr(&a->irqg) != 0)) {
        agx_log(&a->os.os, "agxsys: irq disconnected at stop\n");
        agxsys_irq_log_all(a, 2);
    }
    if (a->storm_wi != NULL) {
        IoFreeWorkItem(a->storm_wi); /* waits for a running one: PASSIVE_LEVEL */
        a->storm_wi = NULL;
    }
}

static KDEFERRED_ROUTINE agxsys_sum_dpc;

/* the periodic counter summary: tick 1 = vectors + total, tick 20 = total only, then it stops (the P-LOG is append-only and holds 80 records) */
static VOID agxsys_sum_dpc(PKDPC Dpc, PVOID DeferredContext, PVOID SystemArgument1, PVOID SystemArgument2)
{
    AGXSYS_DEV *a = (AGXSYS_DEV *)DeferredContext;
    LONG n = InterlockedIncrement(&a->sum_tick);

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);
    if (n == 1) {
        agx_log(&a->os.os, "agxsys: summary 1 (%lu ms after ready)\n", a->prm.summary_ms);
        agxsys_irq_log_all(a, 1);
    } else if (n == 20) {
        agx_log(&a->os.os, "agxsys: summary 20 (%lu ms after ready)\n", 20ul * a->prm.summary_ms);
        agxsys_irq_log_all(a, 2);
        InterlockedExchange(&a->sum_on, 0);
        KeCancelTimer(&a->sum_timer);
    }
}

static void agxsys_summary_start(AGXSYS_DEV *a)
{
    LARGE_INTEGER due;

    if (a->prm.irq_mask == 0 && !a->prm.render_job)
        return; /* the proven poll-mode runs log exactly what they did before */
    due.QuadPart = -10000LL * (LONGLONG)a->prm.summary_ms;
    InterlockedExchange(&a->sum_on, 1);
    KeSetTimerEx(&a->sum_timer, due, (LONG)a->prm.summary_ms, &a->sum_dpc);
}

/* ---- the render job from files ----------------------------------------------------------------- */

/* PASSIVE_LEVEL. Reads <base><ext> (an NT path, e.g. \??\C:\agx\render\ub_tri0.rpl) into non-paged pool; the caller frees it. Refuses an empty file and one over max. */
static NTSTATUS agxsys_read_file(const UNICODE_STRING *base, PCWSTR ext, ULONG max, PVOID *out, SIZE_T *len)
{
    WCHAR path[300];
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    FILE_STANDARD_INFORMATION fsi;
    HANDLE h = NULL;
    PVOID buf;
    NTSTATUS st;

    *out = NULL;
    *len = 0;
    st = RtlStringCbPrintfW(path, sizeof path, L"%wZ%ws", base, ext);
    if (!NT_SUCCESS(st))
        return st;
    RtlInitUnicodeString(&us, path);
    InitializeObjectAttributes(&oa, &us, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    st = ZwCreateFile(&h, GENERIC_READ | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (!NT_SUCCESS(st))
        return st;
    st = ZwQueryInformationFile(h, &iosb, &fsi, sizeof fsi, FileStandardInformation);
    if (NT_SUCCESS(st) && (fsi.EndOfFile.QuadPart <= 0 || fsi.EndOfFile.QuadPart > (LONGLONG)max))
        st = STATUS_FILE_INVALID;
    if (NT_SUCCESS(st)) {
        SIZE_T n = (SIZE_T)fsi.EndOfFile.QuadPart;

        buf = ExAllocatePool2(POOL_FLAG_NON_PAGED, n + 8, AGXSYS_POOL_TAG);
        if (buf == NULL) {
            st = STATUS_INSUFFICIENT_RESOURCES;
        } else {
            st = ZwReadFile(h, NULL, NULL, NULL, &iosb, buf, (ULONG)n, NULL, NULL);
            if (NT_SUCCESS(st) && iosb.Information != n)
                st = STATUS_END_OF_FILE;
            if (NT_SUCCESS(st)) {
                *out = buf;
                *len = n;
            } else {
                ExFreePoolWithTag(buf, AGXSYS_POOL_TAG);
            }
        }
    }
    ZwClose(h);
    return st;
}

/* The render job from the carrier files: <base>.rpl .crc .exp .rgba (required) and .mask (optional: without it every pixel must be exact). Every refusal is one P-LOG line and the start goes on: the result of the job
 * is the "agxsys: render job" line. PASSIVE_LEVEL, before the poll timer (the job's wait loop polls the device itself). */
static _Bool agxsys_render_job(AGXSYS_DEV *a)
{
    static const WCHAR *const ext[5] = {L".rpl", L".crc", L".exp", L".rgba", L".mask"};
    PVOID buf[5] = {NULL, NULL, NULL, NULL, NULL};
    SIZE_T len[5] = {0, 0, 0, 0, 0};
    struct agx_rj_files fl;
    struct agx_rj_res res;
    agx_status st;
    NTSTATUS ns = STATUS_SUCCESS;
    unsigned i;
    _Bool pass = 0;

    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    RtlZeroMemory(&fl, sizeof fl);
    for (i = 0; i < 5; i++) {
        ns = agxsys_read_file(&a->render_base, ext[i], AGX_RJ_MAX_FILE, &buf[i], &len[i]);
        if (!NT_SUCCESS(ns) && i != 4) {
            agx_log(&a->os.os, "agxsys: render job NOT RUN: %wZ%ws could not be read: 0x%lx\n", &a->render_base, ext[i], (unsigned long)ns);
            goto out;
        }
        if (!NT_SUCCESS(ns)) {
            buf[4] = NULL;
            len[4] = 0;
            agx_log(&a->os.os, "agxsys: render job: no mask file (0x%lx): every pixel must be exact\n", (unsigned long)ns);
        }
    }
    if (agx_rj_parse_crc((const char *)buf[1], len[1], &fl.crc) != AGX_OK) {
        agx_log(&a->os.os, "agxsys: render job NOT RUN: the .crc file is not 8 hex digits\n");
        goto out;
    }
    fl.have_crc = 1;
    fl.rpl = buf[0];
    fl.rpl_len = len[0];
    fl.exp = buf[2];
    fl.exp_len = len[2];
    fl.rgba = buf[3];
    fl.rgba_len = len[3];
    fl.mask = buf[4];
    fl.mask_len = len[4];
    st = agx_rj_run(&a->g, &fl, a->prm.render_ms, &res);
    if (res.stage == AGX_RJ_DONE) {
        pass = res.v.pass ? 1 : 0;
        agx_log(&a->os.os, "agxsys: render job %s: pixels %ux%u exact %u (%u differ) edge %u (%u differ) approx %u (%u beyond), %u of %u pass(es), %u ms, partial renders %u, recoveries %u%s\n",
                res.v.pass ? "PASS" : "FAIL", (unsigned)res.v.w, (unsigned)res.v.h, (unsigned)res.v.n[0], (unsigned)res.v.bad[0], (unsigned)res.v.n[1], (unsigned)res.v.bad[1], (unsigned)res.v.n[2],
                (unsigned)res.v.bad[2], res.sub.passes_done, res.sub.passes, (unsigned)res.sub.job.steps, (unsigned)res.sub.partial_renders, res.sub.recoveries, a->g.partial_latched ? ", LATCHED" : "");
    } else {
        agx_log(&a->os.os, "agxsys: render job FAILED: stage %d status %d (%s)%s, submission why %d, %u of %u pass(es)%s\n", (int)res.stage, (int)st, res.why ? res.why : "-",
                res.stage == AGX_RJ_CHECK ? " [files refused, nothing was staged or sent]" : "", (int)res.sub.why, res.sub.passes_done, res.sub.passes, a->g.partial_latched ? ", LATCHED: no further render job this boot" : "");
    }
out:
    for (i = 0; i < 5; i++)
        if (buf[i] != NULL)
            ExFreePoolWithTag(buf[i], AGXSYS_POOL_TAG);
    return pass;
}

/* h-r2: every step of the stop path logs ONE line BEFORE it starts, so a hang leaves the name of the step that did not finish as the last `agxsys: stop: step N` line of the P-LOG */
#define AGXSYS_STEP(a, text) agx_log(&(a)->os.os, "agxsys: stop: step %u %s\n", (unsigned)++(a)->stop_step, (text))

/* agx_wddm_tear_down with the same firmware-live rules: coherent blocks are released only while the firmware never went live (Ruling D-11),
 * windows are unmapped only when the outbox ISR side is disarmed. The poll timer is already stopped. PASSIVE_LEVEL. */
static void agxsys_tear_down(AGXSYS_DEV *a)
{
    if (InterlockedExchange(&a->hw_up, 0) == 0)
        return;
    AGXSYS_STEP(a, "teardown: bring-up teardown");
    agx_bringup_teardown(&a->g.bu);
    AGXSYS_STEP(a, "teardown: flush queued DPCs");
    KeFlushQueuedDpcs();
    if (a->g.uat.fw_live)
        agx_log(&a->os.os, "teardown: firmware live, %u coherent block(s) kept (Ruling D-11)\n", a->os.nallocs);
    else
        agx_os_wdm_free_all(&a->os);
    if (agx_rtkit_rx_armed(&a->g.dev)) {
        agx_log(&a->os.os, "teardown: windows left mapped, the outbox could not be disarmed\n");
        return;
    }
    AGXSYS_STEP(a, "teardown: unmap the windows");
    agx_os_wdm_unmap_all(&a->os);
    agx_os_wdm_persist_unmap(&a->os);
}

/* ---- detach / attach ------------------------------------------------- */

#define AGXSYS_GUARD_RUNNING 0xBAADF1ACu /* firmware data +0x458 while the firmware runs (0xCAFE4B0B asleep) */
#define AGXSYS_GUARD_OFF     0x458u
#define AGXSYS_ACK_WAIT_US   500000u     /* per quiesce / resume ack: role 1 runs a GPU power hook with a poll first (the monitor's SUSP_ACK_WAIT_US) */

static uint64_t agxsys_now_us(void)
{
    LARGE_INTEGER f, c = KeQueryPerformanceCounter(&f);

    return (uint64_t)c.QuadPart * 1000000ull / (uint64_t)f.QuadPart;
}

static _Bool agxsys_has_role1(const AGXSYS_DEV *a)
{
    return a->g.bu.fw1 != NULL && a->g.fw1.stage;
}

static agx_dev *agxsys_role_dev(AGXSYS_DEV *a, unsigned role)
{
    return role ? &a->g.fw1.dev : &a->g.dev;
}

/* one 32-bit word of memory the core does not own (the firmware data region), read through its own short uncached mapping; 0 and FALSE when it cannot be mapped */
static BOOLEAN agxsys_read_guard(uint64_t pa, uint32_t *out)
{
    PHYSICAL_ADDRESS base;
    volatile ULONG *p;

    *out = 0;
    base.QuadPart = (LONGLONG)(pa & ~(uint64_t)(PAGE_SIZE - 1));
    p = (volatile ULONG *)MmMapIoSpaceEx(base, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (p == NULL)
        return FALSE;
    *out = READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)p + (pa & (PAGE_SIZE - 1))));
    MmUnmapIoSpace((PVOID)p, PAGE_SIZE);
    return TRUE;
}

static uint64_t agxsys_guard_pa(const AGXSYS_DEV *a, unsigned role)
{
    const uint64_t base = a->regions.base[role ? AGX_RG_GFX1_DATA : AGX_RG_DATA];

    return base != 0 ? base + AGXSYS_GUARD_OFF : 0;
}

/* CPU_CONTROL RUN of a role's ASC */
static _Bool agxsys_asc_run(AGXSYS_DEV *a, unsigned role)
{
    return (agx_rd32(&a->os.os, a->g.dev.gfx_base + (role ? AGX_OFF_ASC_GFX1 : AGX_OFF_ASC_GFX) + AGX_ASC_CPU_CONTROL) & AGX_ASC_CPU_CONTROL_RUN) != 0;
}

/* the descriptor says a firmware is up: it is only alive when the guard word of every role the descriptor lists reads 0xBAADF1AC and its CPU_CONTROL has RUN. The descriptor is the cheap test, this is what makes a stale one harmless. */
static _Bool agxsys_desc_alive(AGXSYS_DEV *a, const struct agx_desc *d, char *why, size_t cap)
{
    for (unsigned r = 0; r < 2; r++) {
        uint32_t guard = 0;
        _Bool run;

        if (!(d->roles_up >> r & 1))
            continue;
        if (!agxsys_read_guard(d->role[r].guard_pa, &guard)) {
            RtlStringCbPrintfA(why, cap, "role %u: the guard word at 0x%llx is not readable", r, (unsigned long long)d->role[r].guard_pa);
            return 0;
        }
        run = agxsys_asc_run(a, r);
        if (guard != AGXSYS_GUARD_RUNNING || !run) {
            RtlStringCbPrintfA(why, cap, "role %u: guard word 0x%08x (running = 0x%08x), CPU_CONTROL RUN %u", r, guard, AGXSYS_GUARD_RUNNING, run ? 1u : 0u);
            return 0;
        }
    }
    return 1;
}

/* the host structures of this instance for agx_desc_capture / agx_attach_adopt */
static void agxsys_att_ctx(AGXSYS_DEV *a, struct agx_attach_ctx *c)
{
    const _Bool has1 = agxsys_has_role1(a);

    RtlZeroMemory(c, sizeof *c);
    c->dev[0] = &a->g.dev;
    c->dev[1] = has1 ? &a->g.fw1.dev : NULL;
    c->uat = &a->g.uat;
    c->mm = &a->g.mm;
    c->fw = &a->g.fw;
    c->rtkit[0] = &a->g.rtkit;
    c->rtkit[1] = has1 ? &a->g.fw1.rtkit : NULL;
    c->chans = &a->g.chans;
    c->ksm = &a->g.ksm;
    c->rnd = &a->g.rnd;
    c->guard_pa[0] = agxsys_guard_pa(a, 0);
    c->guard_pa[1] = agxsys_guard_pa(a, 1);
    c->pool_pa = a->os.persist_pa + AGX_OS_WDM_POOL_OFF;
    c->pool_bytes = a->os.persist_bytes - AGX_OS_WDM_POOL_OFF;
    c->pool_used = a->os.pool_used;
    c->pool_high = a->os.pool_high;
    c->pool_allocs = a->os.pool_allocs;
    c->pool_leaked_frees = a->os.pool_leaked;
    c->boot_word = AGX_GPU_START_WORD;
    c->init_magic = a->g.fw.params.init_magic;
    c->dm_done = a->g.dm_done;
    c->rnd_queues = a->g.rnd.queues;
    c->map_phys = a->os.os.map_phys;
    c->unmap_phys = a->os.os.unmap_phys;
}

/* the next stamp values from the stamp words the firmware wrote: a value must never equal the word that is there now (the done test compares for equality; the monitor's att_stamp_base) */
static void agxsys_stamp_base(AGXSYS_DEV *a)
{
    const volatile uint32_t *w = (const volatile uint32_t *)a->g.ksm.b[AGX_KSM_B_STAMP].va;
    uint32_t w0, ww[2];

    if (w == NULL)
        return;
    agx_dcache_clean(&a->os.os, (const void *)w, 16);
    w0 = w[0];
    ww[0] = w[1];
    ww[1] = w[2];
    if (w0 >= 0x5a5a0001u && w0 - 0x5a5a0000u < 0x100000u)
        a->g.nops = w0 - 0x5a5a0000u;
    for (unsigned i = 0; i < 2; i++) {
        const uint32_t v = ww[i];
        uint32_t n = 0;

        if (v >= 0x5a5a3000u && v - 0x5a5a3000u < 0x100000u)
            n = (v - 0x5a5a3000u) / 4u + 1u;
        else if (v >= 0x5a5a1000u && v - 0x5a5a1000u < 0x100000u)
            n = (v - 0x5a5a1000u) / 2u + 1u;
        if (n > a->g.rnd.job_n)
            a->g.rnd.job_n = n;
    }
}

/* StartDevice, ATTACH: the same wiring as the boot (agx_gpu_setup over the same inputs), then the descriptor's structures (agx_attach_adopt), the quiesced firmware woken with AP_PWR_STATE on, the rings bound and
 * drained. Nothing is booted, no GFX init word is sent. PASSIVE_LEVEL. */
static agx_status agxsys_attach(AGXSYS_DEV *a, const struct agx_desc *desc, const struct agx_gpu_light_cfg *cfg)
{
    struct agx_gpu_in in;
    struct agx_attach_ctx c;
    struct agx_desc *scratch;
    agx_status st;
    uint32_t us[2] = {0, 0};
    size_t diff = 0;
    uint64_t t0 = agxsys_now_us();

    agx_gpu_light_inputs(&in, cfg);
    if (desc->boot_word != AGX_GPU_START_WORD || in.ksm_r6 != ((desc->flags & AGX_DESC_F_GPU_R6) != 0) || in.ksm_cs_user != ((desc->flags & AGX_DESC_F_CS_USER) != 0) ||
        (in.ksm_gen_layout || in.ksm_gen_valloc) != ((desc->flags & AGX_DESC_F_GEN_LAYOUT) != 0) || in.fw1_boot != ((desc->flags & AGX_DESC_F_FW1_PRESENT) != 0)) {
        agx_log(&a->os.os, "agxsys: start: ATTACH refused: the descriptor's boot word %llu (flags 0x%x) is not this driver's %llu\n", (unsigned long long)desc->boot_word, (unsigned)desc->flags,
                (unsigned long long)AGX_GPU_START_WORD);
        return AGX_EPOLICY;
    }
    agx_os_wdm_pool_enable(&a->os, (size_t)desc->pool_used, (size_t)desc->pool_high, desc->pool_allocs, desc->pool_leaked_frees);
    if (agx_gpu_setup(&a->g, &a->os.os, &in, cfg->winram_top) != 0) {
        agx_log(&a->os.os, "agxsys: start: ATTACH failed wiring the device (the extent table refused)\n");
        return AGX_EINVAL;
    }
    a->g.bu.logbuf = agx_logbuf_armed(&a->os.logbuf) ? &a->os.logbuf : NULL;
    agxsys_att_ctx(a, &c);
    c.dev[1] = (desc->roles_up & 2u) ? &a->g.fw1.dev : NULL;
    c.rtkit[1] = (desc->roles_up & 2u) ? &a->g.fw1.rtkit : NULL;
    st = agx_attach_adopt(desc, &c);
    if (st != AGX_OK) {
        agx_log(&a->os.os, "agxsys: start: ATTACH failed rebuilding the host structures: status %d (the firmware was not touched)\n", (int)st);
        return st;
    }
    a->g.dm_done = c.dm_done;
    a->g.rnd.queues = c.rnd_queues;
    a->g.bu.reached = AGX_BS_READY;
    if (desc->roles_up & 2u) {
        a->g.fw1.stage = 1;
        a->g.fw1.mapped = 1;
        a->g.bu.fw1 = &a->g.fw1;
    }
    a->g.ksm_on = a->g.bu.ksm != NULL;
    agxsys_stamp_base(a);
    /* the rebuilt structures must say what the descriptor says: capture again and compare byte for byte */
    scratch = (struct agx_desc *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof *scratch, AGXSYS_POOL_TAG);
    if (scratch != NULL) {
        agxsys_att_ctx(a, &c);
        c.dev[1] = (desc->roles_up & 2u) ? &a->g.fw1.dev : NULL;
        c.rtkit[1] = (desc->roles_up & 2u) ? &a->g.fw1.rtkit : NULL;
        c.pool_used = desc->pool_used;
        if (agx_desc_capture(scratch, &c) != AGX_OK) {
            diff = (size_t)-1;
        } else {
            scratch->detach_count = desc->detach_count;
            scratch->pool_used = desc->pool_used;
            agx_desc_seal(scratch);
            if (scratch->crc != desc->crc)
                for (diff = 0; diff < sizeof *desc && ((const uint8_t *)scratch)[diff] == ((const uint8_t *)desc)[diff]; diff++)
                    ;
        }
        ExFreePoolWithTag(scratch, AGXSYS_POOL_TAG);
    }
    agx_log(&a->os.os, "agxsys: start: ATTACH rebuilt %u init buffers, %u extents, %u uat mirrors, %u ksm buffers, render %s, stamps nops %u job_n %u, kick timestamps ksm %llu ta %llu 3d %llu (read back); re-captured descriptor %s\n",
            (unsigned)desc->fw_n_res, (unsigned)a->g.mm.n, (unsigned)desc->uat_n_mirror, (unsigned)desc->ksm_n, a->g.rnd.allocated ? "adopted" : "none", (unsigned)a->g.nops, (unsigned)a->g.rnd.job_n,
            (unsigned long long)a->g.ksm.ts, (unsigned long long)a->g.rnd.ts[0], (unsigned long long)a->g.rnd.ts[1], diff == 0 ? "== the stored one" : "DIFFERS from the stored one");
    if (diff != 0)
        agx_log(&a->os.os, "agxsys: start: ATTACH re-captured descriptor differs at byte %lld of %u\n", (long long)(diff == (size_t)-1 ? -1 : (long long)diff), (unsigned)sizeof *desc);
    /* wake the quiesced roles, role 0 then role 1, as `agxfw resume` does */
    st = agx_rtkit_ap_on(&a->g.dev, 0, AGXSYS_ACK_WAIT_US, &us[0]);
    if (st == AGX_OK && (desc->roles_up & 2u))
        st = agx_rtkit_ap_on(&a->g.fw1.dev, 1, AGXSYS_ACK_WAIT_US, &us[1]);
    if (st != AGX_OK) {
        agx_log(&a->os.os, "agxsys: start: ATTACH failed at the resume: AP_PWR_STATE on status %d (role 0 ack ~%u us, role 1 ~%u us)\n", (int)st, (unsigned)us[0], (unsigned)us[1]);
        return st;
    }
    a->g.ready = !agx_faulted(&a->os.os);
    agx_wake_reset_init(&a->g.wr, AGX_WAKE_RESET_OFF);
    a->g.rings = agx_fwring_bind(&a->g.fwr, &a->g.fw) == AGX_OK;
    (void)agx_fwring_bind_role(&a->g.fwr1, &a->g.fw, 1);
    {
        unsigned n = 0;

        for (unsigned k = 0; k < 4; k++)
            n += agx_gpu_drain_both(&a->g);
        agx_log(&a->os.os, "agxsys: start: ATTACH resumed, ack role 0 ~%u us role 1 ~%u us, event rings %u entr%s drained (rings %s), %llu us\n", (unsigned)us[0], (unsigned)us[1], n, n == 1 ? "y" : "ies",
                a->g.rings ? "bound" : "NOT bound", (unsigned long long)(agxsys_now_us() - t0));
    }
    return a->g.ready ? AGX_OK : AGX_EIO;
}

/* Why a detach must not happen now (NULL = it may): the monitor's agx_fwboot_detach refusals. A refusal of QUERY_REMOVE leaves the device running. */
/* a channel ring still has an entry the firmware has not consumed */
static _Bool agxsys_ring_inflight(AGXSYS_DEV *a)
{
    for (unsigned i = 0; i < AGX_CHAN_RINGS; i++) {
        const struct agx_chan_ring *r = &a->g.chans.ring[i];

        if (r->hdr == NULL)
            continue;
        agx_dcache_clean(&a->os.os, r->hdr, sizeof *r->hdr);
        if (r->hdr->read != r->hdr->write)
            return 1;
    }
    return 0;
}

static const char *agxsys_detach_refusal(AGXSYS_DEV *a)
{
    if (!a->pers)
        return "no reserved range";
    if (!a->g.ready)
        return "no ready firmware";
    if (a->g.dev.sapt_fatal)
        return "the SAPT fatal latch is set";
    for (unsigned i = 0; i < AGX_GPU_UCTX_N; i++)
        if (a->g.uctx[i].ready)
            return "a user context exists (tlbi_asid is not available under Windows)";
    if (agxsys_ring_inflight(a))
        return "a ring entry is still in flight";
    if (a->g.uat.fw_live && a->g.fw.res[AGX_FWRES_T2].va != NULL && agx_gpu_rec_u32(&a->g, AGX_GPU_REC_ST) != 0)
        return "the recovery handshake state is not 0";
    if (a->g.rnd.prepared)
        return "a render job is prepared and not kicked";
    return NULL;
}

/* The detach (StopDevice / RemoveDevice / SurpriseRemoval, PASSIVE_LEVEL, the poll timer already stopped): quiesce both roles (AP_PWR_STATE 0x10, role 1 then role 0, nothing else: no halt, no power-off),
 * disconnect the interrupts, capture and seal the descriptor into the reserved range and write it through, then release only what the firmware cannot reach (the register windows, the mapping of the range).
 * Returns TRUE when the firmware is left quiesced with a valid descriptor behind it; FALSE leaves the device as it was (the caller falls back to the old teardown, which keeps every block). */
static _Bool agxsys_detach(AGXSYS_DEV *a, const char *via)
{
    struct agx_attach_ctx c;
    struct agx_rtkit_susp ps;
    struct agx_desc *desc = (struct agx_desc *)agx_os_wdm_persist_desc(&a->os);
    const _Bool has1 = agxsys_has_role1(a);
    const unsigned order[2] = {1, 0};
    uint64_t t0 = agxsys_now_us(), t1;
    size_t left;
    agx_status st;
    unsigned n = 0;
    const char *why = agxsys_detach_refusal(a);

    if (why != NULL)
        agx_log(&a->os.os, "agxsys: stop: detach (%s) with: %s; quiescing anyway\n", via, why);
    AGXSYS_STEP(a, "detach: disarm both outboxes");
    for (unsigned i = 0; i < 2; i++) { /* disarm both outboxes first: the ISR and the DPC leave the device alone from here */
        const unsigned role = order[i];

        if (role == 1 && !has1)
            continue;
        st = agx_rtkit_rx_disarm(agxsys_role_dev(a, role));
        if (st != AGX_OK) {
            agx_log(&a->os.os, "agxsys: stop: detach FAILED: role %u rx disarm status %d\n", role, (int)st);
            return 0;
        }
    }
    AGXSYS_STEP(a, "detach: quiesce the roles (AP_PWR_STATE)");
    for (unsigned i = 0; i < 2; i++) {
        const unsigned role = order[i];

        if (role == 1 && !has1)
            continue;
        st = agx_rtkit_suspend(agxsys_role_dev(a, role), role, AGX_RTKIT_SUSPEND_AP_ONLY, AGXSYS_ACK_WAIT_US, &ps);
        agx_log(&a->os.os, "agxsys: stop: quiesce role %u: AP_PWR_STATE %s (ack ~%u us), %u other word(s)\n", role, ps.ap_st == AGX_OK ? "acked" : "NO ACK", (unsigned)ps.ap_ack_us, (unsigned)ps.other);
        if (st != AGX_OK) {
            agx_log(&a->os.os, "agxsys: stop: detach FAILED at the quiesce of role %u (status %d); no descriptor written\n", role, (int)st);
            return 0;
        }
        n++;
    }
    AGXSYS_STEP(a, "detach: disconnect the interrupts");
    agxsys_irq_disconnect_all(a); /* before the detach completes: no ISR may run into this device extension afterwards */
    AGXSYS_STEP(a, "detach: capture the descriptor");
    agxsys_att_ctx(a, &c);
    RtlZeroMemory(desc, sizeof *desc);
    st = agx_desc_capture(desc, &c);
    if (st != AGX_OK) {
        RtlZeroMemory(desc, sizeof *desc);
        agx_os_wdm_cache_sync(desc, sizeof *desc);
        agx_log(&a->os.os, "agxsys: stop: detach FAILED capturing the descriptor (status %d); the firmware is quiesced, no descriptor: the next start cannot attach\n", (int)st);
        return 0;
    }
    AGXSYS_STEP(a, "detach: seal and write the descriptor through");
    desc->detach_count = a->cycle + 1u;
    agx_desc_seal(desc);
    agx_os_wdm_cache_sync(desc, sizeof *desc); /* written through to memory: the next instance reads it from RAM, not from this core's cache */
    t1 = agxsys_now_us();
    left = a->os.pool_high - a->pool_high_start;
    agx_log(&a->os.os, "agxsys: stop: DETACHED (%s) cycle %u in %llu us, %u role(s), descriptor %u B crc 0x%08x, pool high 0x%llx of 0x%llx, +%llu KiB left behind, allocs %u leaked %u\n", via,
            (unsigned)desc->detach_count, (unsigned long long)(t1 - t0), n, (unsigned)desc->size, (unsigned)desc->crc, (unsigned long long)desc->pool_high, (unsigned long long)desc->pool_bytes,
            (unsigned long long)(left >> 10), (unsigned)desc->pool_allocs, (unsigned)desc->pool_leaked_frees);
    AGXSYS_STEP(a, "detach: forget the instance, unmap");
    agx_rp2_set_big(NULL); /* the one runtime static of the core (the replay generator's pointer into the KSM BIG buffer): forgotten with the instance, set again by the next adopt */
    InterlockedExchange(&a->hw_up, 0);
    a->detached = 1;
    agx_os_wdm_cache_sync((const uint8_t *)a->os.persist_va + AGX_OS_WDM_LOG_OFF, AGX_LOGBUF_PAGE);
    agx_os_wdm_logbuf_disarm(&a->os); /* the last line is in the page */
    if (agx_rtkit_rx_armed(&a->g.dev) || (has1 && agx_rtkit_rx_armed(&a->g.fw1.dev)))
        return 1; /* the windows stay mapped when an outbox could not be disarmed: nothing may unmap under an ISR */
    agx_os_wdm_unmap_all(&a->os);
    agx_os_wdm_persist_unmap(&a->os);
    return 1;
}

/* StopDevice / SurpriseRemoval / RemoveDevice: detach when the device runs on the reserved range, else the old teardown (every block kept, the firmware stays live) */
static void agxsys_stop_hw_locked(AGXSYS_DEV *a, const char *via)
{
    a->stop_step = 0;
    agx_log(&a->os.os, "agxsys: stop: begin (%s): hw_up %ld pers %d ready %d detached %d\n", via, (long)a->hw_up, (int)a->pers, (int)a->g.ready, (int)a->detached);
    AGXSYS_STEP(a, "stop the poll timer");
    agxsys_poll_stop(a);
    if (InterlockedCompareExchange(&a->hw_up, 1, 1) != 0 && a->pers && a->g.ready && !a->detached && agxsys_detach(a, via)) {
        return;
    }
    AGXSYS_STEP(a, "old teardown: disconnect the interrupts");
    agxsys_irq_disconnect_all(a);
    AGXSYS_STEP(a, "old teardown: tear down");
    agxsys_tear_down(a);
    agx_log(&a->os.os, "agxsys: stop: old teardown done (no detach)\n");
}

/* the stop waits for a rerun in flight (bounded by the job's own timeouts) and excludes a new one while it runs */
static void agxsys_stop_hw(AGXSYS_DEV *a, const char *via)
{
    (void)KeWaitForSingleObject(&a->job_mutex, Executive, KernelMode, FALSE, NULL);
    agxsys_stop_hw_locked(a, via);
    (void)KeReleaseMutex(&a->job_mutex, FALSE);
}

/* ---- the user-mode interface (agxsys_ioctl.h) ------------------------------------------------------------------------------------------------------------------------------------ */

/* IOCTL_AGXSYS_RERUN_FIRST_LIGHT. PASSIVE_LEVEL, called with the remove lock held. The device must be in the state StartDevice leaves it in (ready, poll timer running, service on); the poll timer and the
 * ring service are stopped for the jobs exactly as they are during the first light of a start, then restored. Never waits for another job: the mutex is a try-acquire. */
static NTSTATUS agxsys_rerun(AGXSYS_DEV *a, struct agxsys_rerun_out *out)
{
    LARGE_INTEGER zero;
    struct agxsys_params keep;
    uint64_t t0, t1;
    ULONG fl;
    NTSTATUS st;

    zero.QuadPart = 0;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    if (KeWaitForSingleObject(&a->job_mutex, Executive, KernelMode, FALSE, &zero) != STATUS_SUCCESS) {
        agx_log(&a->os.os, "agxsys: rerun REFUSED: a job is in flight or the device is being stopped\n");
        return STATUS_DEVICE_BUSY;
    }
    if (InterlockedCompareExchange(&a->hw_up, 1, 1) == 0 || !a->g.ready || a->detached || !a->svc_on || !a->g.dm_done) {
        agx_log(&a->os.os, "agxsys: rerun REFUSED: not ready (hw_up %ld ready %d detached %d service %ld queue setup %d)\n", (long)a->hw_up, (int)a->g.ready, (int)a->detached, (long)a->svc_on, (int)a->g.dm_done);
        st = STATUS_DEVICE_NOT_READY;
        goto out;
    }
    if (agxsys_ring_inflight(a) || a->g.rnd.prepared) {
        agx_log(&a->os.os, "agxsys: rerun REFUSED: a submission is in flight (ring entry or a prepared render job)\n");
        st = STATUS_DEVICE_BUSY;
        goto out;
    }
    InterlockedExchange(&a->rerun_busy, 1);
    a->rerun_n++;
    keep = a->prm;
    agxsys_read_params(a); /* RenderJob / RenderMs / RenderBase of now; the interrupt, storm, watchdog and summary values belong to the start and are put back */
    a->prm.irq_mask = keep.irq_mask;
    a->prm.storm_limit = keep.storm_limit;
    a->prm.storm_window_ms = keep.storm_window_ms;
    a->prm.watchdog_ms = keep.watchdog_ms;
    a->prm.summary_ms = keep.summary_ms;
    agx_log(&a->os.os, "agxsys: rerun %lu: begin (render job %lu, base %wZ; the irq / storm / watchdog / summary values stay those of the start)\n", a->rerun_n, a->prm.render_job, &a->render_base);
    t0 = agxsys_now_us();
    InterlockedExchange(&a->svc_on, 0);
    agxsys_poll_stop(a);
    fl = agxsys_run_jobs(a);
    InterlockedExchange(&a->svc_on, 1);
    agxsys_poll_start(a);
    t1 = agxsys_now_us();
    agx_log(&a->os.os, "agxsys: rerun %lu: done in %llu ms, compute %s, render %s\n", a->rerun_n, (unsigned long long)((t1 - t0) / 1000u), (fl & AGXSYS_RERUN_COMPUTE_PASS) ? "PASS" : "FAIL",
            !(fl & AGXSYS_RERUN_RENDER_RAN) ? "not requested" : (fl & AGXSYS_RERUN_RENDER_PASS) ? "PASS" : "no pass");
    out->version = 1;
    out->run = a->rerun_n;
    out->flags = fl;
    out->elapsed_ms = (ULONG)((t1 - t0) / 1000u);
    InterlockedExchange(&a->rerun_busy, 0);
    st = STATUS_SUCCESS;
out:
    (void)KeReleaseMutex(&a->job_mutex, FALSE);
    return st;
}

static void agxsys_interface_set(AGXSYS_DEV *a, BOOLEAN on)
{
    if (a->ifname.Buffer == NULL || (BOOLEAN)a->if_on == on)
        return;
    if (NT_SUCCESS(IoSetDeviceInterfaceState(&a->ifname, on)))
        a->if_on = on;
}

static NTSTATUS agxsys_start_hw(AGXSYS_DEV *a, PCM_RESOURCE_LIST translated, PCM_RESOURCE_LIST raw)
{
    NTSTATUS status;
    agx_status st;
    uint64_t winram_top;
    struct agx_gpu_light_cfg cfg = {0};
    uint64_t t_start;

    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    InterlockedExchange(&a->hw_up, 1);
    /* the guest-RAM P-LOG mirror, before anything else of this start logs; failure only means no mirror */
    {
        uint64_t logpa = 0;
        void *logpage = agx_alloc_coherent(&a->os.os, AGX_LOGBUF_PAGE, AGX_LOGBUF_PAGE, &logpa);

        if (logpage != NULL && logpa != 0) {
            agx_os_wdm_logbuf_arm(&a->os, logpage, logpa);
            a->os.logbuf.keep = AGXSYS_LOG_KEEP; /* two firmwares log more than 80 lines: the tail is for this file's own verdict lines */
            a->os.logbuf.keep_prefix = "agxsys:";
        }
        else {
            if (logpage != NULL)
                agx_free_coherent(&a->os.os, logpage, AGX_LOGBUF_PAGE);
            agx_log(&a->os.os, "agx: log mirror not armed (alloc_coherent failed): this start has no P-LOG\n");
        }
    }
    /* the parameters and the resource list FIRST, so that both are in the P-LOG whatever the bring-up logs later (Q-H4: the earlier runs armed the mirror after the resource walk, so the _CRS lines were never in it) */
    agxsys_read_params(a);
    if (translated != NULL && translated->Count != 0) {
        agxsys_crs_collect(a, translated, raw);
        (void)agx_crs_log(&a->os.os, "start", a->crs, a->ncrs);
    }
    status = agxsys_take_resources(a, translated);
    if (!NT_SUCCESS(status))
        goto fail;
    winram_top = agxsys_winram_top();
    agx_log(&a->os.os, "Windows-owned RAM top 0x%llx (%s)\n", (unsigned long long)winram_top, winram_top ? "MmGetPhysicalMemoryRanges" : "MmGetPhysicalMemoryRanges FAILED");
    if (winram_top == 0) {
        agx_log(&a->os.os, "agx: start refused: the Windows-owned-RAM bound is not available (S1-B)\n");
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    if (agx_fwinit_magic_known(AGX_INIT_MAGIC_3514_60) != AGX_OK) {
        agx_log(&a->os.os, "agx: start refused: interface magic 0x%llx is not a known value\n", (unsigned long long)AGX_INIT_MAGIC_3514_60);
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    agxsys_fetch_regions(a);
    t_start = agxsys_now_us();
    {
        /* detach / attach: the reserved range comes with the _DSM function 1 table as pair 6 (the hypervisor puts its persistent pool in the slot the ADT leaves empty). Decide: ATTACH to the running firmware, BOOT it, or
         * REFUSE (the firmware runs and there is no usable descriptor: a second cold start of the firmware spins). */
        const uint64_t pbase = a->regions.present ? a->regions.base[AGX_RG_DATA_SHARED_RW] : 0, psize = a->regions.present ? a->regions.size[AGX_RG_DATA_SHARED_RW] : 0;
        const struct agx_desc *desc = NULL;
        char why[200];
        const char *dwhy = NULL;
        int drc = -1;
        _Bool alive = 0;
        void *early = a->os.logbuf.page;

        why[0] = 0;
        if (psize != 0 && agx_os_wdm_persist_map(&a->os, pbase, psize) == AGX_OK) {
            desc = (const struct agx_desc *)agx_os_wdm_persist_desc(&a->os);
            agx_os_wdm_cache_sync(desc, sizeof *desc);
            drc = agx_desc_check(desc, agx_attach_layout_id(), &dwhy);
            if (drc == 0 && (desc->pool_pa != pbase + AGX_OS_WDM_POOL_OFF || desc->pool_bytes != psize - AGX_OS_WDM_POOL_OFF)) {
                drc = 6;
                dwhy = "a different pool";
            }
            if (drc == 0)
                alive = agxsys_desc_alive(a, desc, why, sizeof why);
            a->pers = 1;
            a->attached = (drc == 0 && alive);
            agx_os_wdm_logbuf_arm_persist(&a->os, a->attached, early); /* the log goes on in the reserved range: the records of earlier instances stay after an attach */
            if (early != NULL)
                agx_free_coherent(&a->os.os, early, AGX_LOGBUF_PAGE); /* still an Mm block: the allocator has not switched yet */
            a->pool_high_start = a->attached ? (size_t)desc->pool_high : 0;
            agx_log(&a->os.os, "agxsys: version %s, reserved range 0x%llx+0x%llx mapped (descriptor at +0, log at +0x%x, pool at +0x%x)\n", AGXSYS_BUILD_TAG, (unsigned long long)pbase, (unsigned long long)psize,
                    (unsigned)AGX_OS_WDM_LOG_OFF, (unsigned)AGX_OS_WDM_POOL_OFF);
            if (!a->attached && agxsys_asc_run(a, 0)) {
                agx_log(&a->os.os, "agxsys: start: REFUSED: the gfx-asc is running (CPU_CONTROL RUN) and there is no usable descriptor (%s%s): a second cold start of the firmware spins; nothing touched\n",
                        drc == 0 ? "not alive: " : "", drc == 0 ? why : drc == -1 ? "none" : (dwhy ? dwhy : "?"));
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
                goto fail;
            }
            if (!a->attached) {
                RtlZeroMemory((void *)desc, sizeof *desc); /* a stale or invalid descriptor of an earlier boot is gone before this one writes its own */
                agx_os_wdm_cache_sync(desc, sizeof *desc);
                agx_os_wdm_pool_enable(&a->os, 0, 0, 0, 0);
                agx_log(&a->os.os, "agxsys: start: BOOT (%s%s), the firmware is not running\n", drc == 0 ? "descriptor valid but not alive: " : "no usable descriptor: ", drc == 0 ? why : dwhy ? dwhy : "absent");
            }
        } else {
            agx_log(&a->os.os, "agxsys: version %s, no reserved range (_DSM pair 6 0x%llx+0x%llx): every start boots, the firmware cannot be re-attached\n", AGXSYS_BUILD_TAG, (unsigned long long)pbase, (unsigned long long)psize);
            if (agxsys_asc_run(a, 0)) { /* a second cold start of a running firmware spins: without a descriptor there is nothing to attach to */
                agx_log(&a->os.os, "agxsys: start: REFUSED: the gfx-asc is running (CPU_CONTROL RUN) and there is no reserved range to find a descriptor in; nothing touched\n");
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
                goto fail;
            }
            agx_log(&a->os.os, "agxsys: start: BOOT (no reserved range)\n");
        }
        if (a->pers)
            winram_top = winram_top > pbase + psize ? winram_top : pbase + psize; /* the pool lies in reserved memory above Windows' own RAM range: it is the RAM the firmware may be handed, too */
        a->desc_alive_for_attach = a->attached;
        a->desc_for_attach = desc;
    }
    /* S13a: the shared device start of the core (agx_gpu_setup + agx_gpu_bringup + agx_gpu_after_ready) with the inputs of the EL2 monitor's boot word 818941774 (AGX_GPU_START_WORD), BOTH firmware roles.
     * AGX UNRESOLVED(adt-power-tables): the ADT power values of the start word do not reach Windows (the _DSM table has no row for them): cfg.adt stays zeroed (nothing valid), the fill and controller bits stay off (logged by the start). */
    cfg.gfx_base = a->g.dev.gfx_base;
    cfg.gfx_len = a->g.dev.gfx_len;
    cfg.asc_base = a->g.dev.asc_base;
    cfg.handoff_pa = a->g.handoff.pa;
    cfg.handoff_size = a->g.handoff.size;
    cfg.shl2_pa = a->g.fw.params.shl2_pa;
    cfg.shl2_size = a->g.fw.params.shl2_size;
    cfg.winram_top = winram_top;
    agx_gpu_light_adt_m5pro(&cfg.adt); /* h-c3: with no ADT values the start loses the power fill / controller bits (word 818941774 became 78/206 class) and a render job hangs: use the M5 Pro's constant set */
    cfg.ksm_gen_valloc = 1; /* the driver's VA allocator in the bit-40 window (M3C-WIN2, EL2 `agxfw boot 206`), as agxsys placed the buffers before S13a */
    cfg.logbuf = agx_logbuf_armed(&a->os.logbuf) ? &a->os.logbuf : NULL; /* H2-INIT6 P-LOG: the start publishes the page PA at handoff+0x10 */
    cfg.winram_top = winram_top;
    if (a->attached) {
        st = agxsys_attach(a, a->desc_for_attach, &cfg);
        if (st == AGX_OK)
            agx_log(&a->os.os, "agxsys: start: ATTACH done, cycle %u, boot word %llu, pool used 0x%llx high 0x%llx of 0x%llx, %llu us\n", (unsigned)a->desc_for_attach->detach_count,
                    (unsigned long long)a->desc_for_attach->boot_word, (unsigned long long)a->os.pool_used, (unsigned long long)a->os.pool_high, (unsigned long long)(a->os.persist_bytes - AGX_OS_WDM_POOL_OFF),
                    (unsigned long long)(agxsys_now_us() - t_start));
        else
            a->g.ready = 0;
        if (st == AGX_OK)
            a->cycle = a->desc_for_attach->detach_count;
    } else {
        st = agx_gpu_light_start(&a->g, &a->os.os, &cfg);
    }
    if (st != AGX_OK) {
        agx_log(&a->os.os, "agxsys: start stopped at %s: status %d, reached %d\n", a->g.bu.stop ? a->g.bu.stop : "?", (int)st, (int)a->g.bu.reached);
        status = st == AGX_ENOMEM ? STATUS_NO_MEMORY : st == AGX_EINVAL ? STATUS_INSUFFICIENT_RESOURCES : STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    if (!a->g.rings)
        agx_log(&a->os.os, "fwring: bind failed, the firmware rings are not drained\n");
    if (a->prm.irq_mask != 0)
        agxsys_irq_connect(a); /* after the ready word (the ISR touches nothing before it), before the first-light jobs: they run with the lines live */
    agxsys_first_light(a);
    InterlockedExchange(&a->svc_on, 1); /* from here the interrupt DPC runs the ring service too */
    agxsys_poll_start(a);
    agx_log(&a->os.os, "agxsys: ready, %s, poll timer running at %lu ms\n", a->irq_live != 0 ? "interrupt mode" : "poll mode", a->irq_live != 0 ? a->prm.watchdog_ms : (ULONG)AGXSYS_POLL_PERIOD_MS);
    if (a->ncrs != 0) {
        (void)agx_crs_log(&a->os.os, "summary", a->crs, a->ncrs);
        if (a->prm.irq_mask != 0)
            agxsys_irq_log_all(a, 0);
    }
    agxsys_summary_start(a);
    return STATUS_SUCCESS;
fail:
    agxsys_tear_down(a);
    return status;
}

/* ---- PnP and power ------------------------------------------------------------------------- */

static IO_COMPLETION_ROUTINE agxsys_start_complete;

static NTSTATUS agxsys_start_complete(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);
    KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

/* Forward the IRP down and wait for it (StartDevice must see the lower stack's result first). */
static NTSTATUS agxsys_forward_and_wait(AGXSYS_DEV *a, PIRP Irp)
{
    KEVENT ev;

    KeInitializeEvent(&ev, NotificationEvent, FALSE);
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, agxsys_start_complete, &ev, TRUE, TRUE, TRUE);
    if (IoCallDriver(a->lower, Irp) == STATUS_PENDING)
        KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
    return Irp->IoStatus.Status;
}

static NTSTATUS agxsys_pass_down(AGXSYS_DEV *a, PIRP Irp)
{
    NTSTATUS st;

    IoSkipCurrentIrpStackLocation(Irp);
    st = IoCallDriver(a->lower, Irp);
    IoReleaseRemoveLock(&a->remove_lock, Irp);
    return st;
}

static NTSTATUS agxsys_complete(AGXSYS_DEV *a, PIRP Irp, NTSTATUS st)
{
    Irp->IoStatus.Status = st;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    IoReleaseRemoveLock(&a->remove_lock, Irp);
    return st;
}

static DRIVER_DISPATCH agxsys_dispatch_pnp;
static DRIVER_DISPATCH agxsys_dispatch_power;
static DRIVER_DISPATCH agxsys_dispatch_other;

static NTSTATUS agxsys_dispatch_pnp(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    AGXSYS_DEV *a = (AGXSYS_DEV *)DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS st = IoAcquireRemoveLock(&a->remove_lock, Irp);

    if (!NT_SUCCESS(st)) {
        Irp->IoStatus.Status = st;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;
    }
    switch (sp->MinorFunction) {
    case IRP_MN_START_DEVICE: {
        PCM_RESOURCE_LIST translated = sp->Parameters.StartDevice.AllocatedResourcesTranslated;

        PCM_RESOURCE_LIST raw = sp->Parameters.StartDevice.AllocatedResources;

        st = agxsys_forward_and_wait(a, Irp);
        if (NT_SUCCESS(st))
            st = agxsys_start_hw(a, translated, raw);
        else
            agx_log(&a->os.os, "agxsys: lower stack failed START_DEVICE 0x%lx\n", (unsigned long)st);
        if (NT_SUCCESS(st))
            agxsys_interface_set(a, TRUE); /* the log reader and the rerun can open the device from here */
        return agxsys_complete(a, Irp, st);
    }
    case IRP_MN_QUERY_PNP_DEVICE_STATE: {
        /* h-r1: `pnputil /disable-device` answered "Cannot disable critical system device" = CR_NOT_DISABLEABLE = the device state carries PNP_DEVICE_NOT_DISABLEABLE.
         * The lower stack (ACPI) may set it; this driver is a function driver that can stop and detach cleanly, so it clears the bit and logs what it saw. */
        st = agxsys_forward_and_wait(a, Irp);
        if (NT_SUCCESS(st)) {
            const ULONG_PTR was = Irp->IoStatus.Information;

            Irp->IoStatus.Information = was & ~(ULONG_PTR)PNP_DEVICE_NOT_DISABLEABLE;
            agx_log(&a->os.os, "agxsys: pnp state from the lower stack 0x%lx, reported 0x%lx (NOT_DISABLEABLE cleared)\n", (unsigned long)was, (unsigned long)Irp->IoStatus.Information);
        }
        return agxsys_complete(a, Irp, st);
    }
    case IRP_MN_QUERY_STOP_DEVICE:
        /* a stop/restart would run the ladder again on a live firmware, and a restart within one boot does not work on hardware (#1662, #1846, #1854, #1860): refuse the rebalance.
         * agx_gpu_light_stop logs it and returns AGX_EPOLICY (AGX UNRESOLVED(restart)). */
        (void)agx_gpu_light_stop(&a->g);
        return agxsys_complete(a, Irp, STATUS_UNSUCCESSFUL);
    case IRP_MN_QUERY_REMOVE_DEVICE: {
        agx_log(&a->os.os, "agxsys: pnp: QUERY_REMOVE_DEVICE\n");
        /* a remove (pnputil /disable-device, /remove-device, a driver update) may be refused while a job is in flight; the device then keeps running */
        const char *why = a->rerun_busy ? "a first-light rerun is in flight" : (a->pers && a->g.ready && !a->detached) ? agxsys_detach_refusal(a) : NULL;

        if (why != NULL) {
            agx_log(&a->os.os, "agxsys: stop: REFUSED (query remove): %s; the device keeps running\n", why);
            return agxsys_complete(a, Irp, STATUS_DEVICE_BUSY);
        }
        Irp->IoStatus.Status = STATUS_SUCCESS;
        return agxsys_pass_down(a, Irp);
    }
    case IRP_MN_STOP_DEVICE:
    case IRP_MN_SURPRISE_REMOVAL:
        agx_log(&a->os.os, "agxsys: pnp: %s\n", sp->MinorFunction == IRP_MN_STOP_DEVICE ? "STOP_DEVICE" : "SURPRISE_REMOVAL");
        agxsys_interface_set(a, FALSE);
        agxsys_stop_hw(a, sp->MinorFunction == IRP_MN_STOP_DEVICE ? "stop" : "surprise removal");
        Irp->IoStatus.Status = STATUS_SUCCESS;
        return agxsys_pass_down(a, Irp);
    case IRP_MN_REMOVE_DEVICE: {
        PDEVICE_OBJECT lower = a->lower;

        agx_log(&a->os.os, "agxsys: pnp: REMOVE_DEVICE\n");
        agxsys_interface_set(a, FALSE);
        agxsys_stop_hw(a, "remove");
        Irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(Irp);
        st = IoCallDriver(lower, Irp);
        IoReleaseRemoveLockAndWait(&a->remove_lock, Irp);
        if (a->ifname.Buffer != NULL)
            RtlFreeUnicodeString(&a->ifname);
        IoDetachDevice(lower);
        IoDeleteDevice(DeviceObject);
        return st;
    }
    default:
        return agxsys_pass_down(a, Irp);
    }
}

static NTSTATUS agxsys_dispatch_power(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    AGXSYS_DEV *a = (AGXSYS_DEV *)DeviceObject->DeviceExtension;
    NTSTATUS st = IoAcquireRemoveLock(&a->remove_lock, Irp);

    if (!NT_SUCCESS(st)) {
        PoStartNextPowerIrp(Irp);
        Irp->IoStatus.Status = st;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;
    }
    PoStartNextPowerIrp(Irp);
    IoSkipCurrentIrpStackLocation(Irp);
    st = PoCallDriver(a->lower, Irp);
    IoReleaseRemoveLock(&a->remove_lock, Irp);
    return st;
}

/* IRP_MJ_CREATE / CLEANUP / CLOSE of the user-mode interface: succeed (the DACL of the device object, DACL from the INF, already decided who may open) */
static DRIVER_DISPATCH agxsys_dispatch_openclose;
static DRIVER_DISPATCH agxsys_dispatch_ioctl;

static NTSTATUS agxsys_dispatch_openclose(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    AGXSYS_DEV *a = (AGXSYS_DEV *)DeviceObject->DeviceExtension;
    NTSTATUS st = IoAcquireRemoveLock(&a->remove_lock, Irp);

    if (!NT_SUCCESS(st)) {
        Irp->IoStatus.Status = st;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;
    }
    Irp->IoStatus.Information = 0;
    return agxsys_complete(a, Irp, STATUS_SUCCESS);
}

/* IRP_MJ_DEVICE_CONTROL: the two agxsys_ioctl.h codes, METHOD_BUFFERED; every other code goes to the lower device */
static NTSTATUS agxsys_dispatch_ioctl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    AGXSYS_DEV *a = (AGXSYS_DEV *)DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    const ULONG code = sp->Parameters.DeviceIoControl.IoControlCode;
    const ULONG outlen = sp->Parameters.DeviceIoControl.OutputBufferLength;
    NTSTATUS st = IoAcquireRemoveLock(&a->remove_lock, Irp);

    if (!NT_SUCCESS(st)) {
        Irp->IoStatus.Status = st;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;
    }
    Irp->IoStatus.Information = 0;
    switch (code) {
    case IOCTL_AGXSYS_GET_LOG: {
        size_t n;

        if (outlen < AGXSYS_LOG_BYTES) {
            st = STATUS_BUFFER_TOO_SMALL;
            Irp->IoStatus.Information = AGXSYS_LOG_BYTES;
            break;
        }
        n = agx_os_wdm_logbuf_copy(&a->os, Irp->AssociatedIrp.SystemBuffer, AGXSYS_LOG_BYTES);
        if (n == 0) {
            st = STATUS_DEVICE_NOT_READY;
            break;
        }
        Irp->IoStatus.Information = n;
        st = STATUS_SUCCESS;
        break;
    }
    case IOCTL_AGXSYS_RERUN_FIRST_LIGHT:
        if (outlen < sizeof(struct agxsys_rerun_out)) {
            st = STATUS_BUFFER_TOO_SMALL;
            Irp->IoStatus.Information = sizeof(struct agxsys_rerun_out);
            break;
        }
        st = agxsys_rerun(a, (struct agxsys_rerun_out *)Irp->AssociatedIrp.SystemBuffer);
        if (NT_SUCCESS(st))
            Irp->IoStatus.Information = sizeof(struct agxsys_rerun_out);
        break;
    default:
        return agxsys_pass_down(a, Irp);
    }
    return agxsys_complete(a, Irp, st);
}

/* every other request goes to the lower device */
static NTSTATUS agxsys_dispatch_other(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    AGXSYS_DEV *a = (AGXSYS_DEV *)DeviceObject->DeviceExtension;
    NTSTATUS st = IoAcquireRemoveLock(&a->remove_lock, Irp);

    if (!NT_SUCCESS(st)) {
        Irp->IoStatus.Status = st;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;
    }
    return agxsys_pass_down(a, Irp);
}

static NTSTATUS agxsys_add_device(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT Pdo)
{
    PDEVICE_OBJECT fdo = NULL;
    AGXSYS_DEV *a;
    NTSTATUS st;

    /* unnamed; administrators and SYSTEM only. IoCreateDeviceSecure is for named non-PnP control devices: for an unnamed PnP function device it returns STATUS_INVALID_PARAMETER (inst-002: 0xc000000d at this call
     * in WinPE, CM_PROB_FAILED_ADD). The DACL D:P(A;;GA;;;SY)(A;;GA;;;BA) comes from the INF (agxsys_Install.HW, HKR,,Security) and applies to the device stack; FILE_DEVICE_SECURE_OPEN makes every open of the
     * interface honour it. The user-mode interface is reached through the device interface registered below, which names no object that could outlive a removed instance. */
    st = IoCreateDevice(DriverObject, sizeof(AGXSYS_DEV), NULL, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &fdo);
    agxsys_trace("AddDevice IoCreateDevice", st, !NT_SUCCESS(st));
    if (!NT_SUCCESS(st))
        return st;
    a = (AGXSYS_DEV *)fdo->DeviceExtension; /* zeroed by IoCreateDevice */
    agx_os_wdm_init(&a->os);
    a->os.os.sync_isr = agxsys_sync_isr;
    a->os.os.queue_dpc = agxsys_queue_dpc;
    a->g.dev.os = &a->os.os;
    a->g.dev.uat = &a->g.uat;
    a->g.dev.rtkit = &a->g.rtkit;
    a->g.dev.fw = &a->g.fw;
    a->g.dev.chans = &a->g.chans;
    a->fdo = fdo;
    a->pdo = Pdo;
    KeInitializeSpinLock(&a->sync_lock);
    KeInitializeSpinLock(&a->isr_lock);
    KeInitializeTimer(&a->sum_timer);
    KeInitializeDpc(&a->sum_dpc, agxsys_sum_dpc, a);
    a->storm_wi = IoAllocateWorkItem(fdo); /* NULL = no storm work item: a stopped vector then stays stopped but connected (the ISR no longer touches the device) */
    KeInitializeDpc(&a->queue_dpc, agxsys_queue_dpc_routine, a);
    KeInitializeTimer(&a->poll_timer);
    KeInitializeDpc(&a->poll_dpc, agxsys_poll_dpc, a);
    IoInitializeRemoveLock(&a->remove_lock, AGXSYS_POOL_TAG, 0, 0);
    KeInitializeMutex(&a->job_mutex, 0);
    a->lower = IoAttachDeviceToDeviceStack(fdo, Pdo);
    agxsys_trace("AddDevice IoAttachDeviceToDeviceStack", a->lower != NULL ? STATUS_SUCCESS : STATUS_NO_SUCH_DEVICE, a->lower == NULL);
    if (!a->lower) {
        if (a->storm_wi != NULL)
            IoFreeWorkItem(a->storm_wi);
        IoDeleteDevice(fdo);
        return STATUS_NO_SUCH_DEVICE;
    }
    /* the interface is registered now and enabled only after a successful start; a failed registration leaves the driver without the reader, never without the device */
    st = IoRegisterDeviceInterface(Pdo, &GUID_DEVINTERFACE_AGXSYS, NULL, &a->ifname);
    agxsys_trace("AddDevice IoRegisterDeviceInterface", st, !NT_SUCCESS(st));
    if (!NT_SUCCESS(st))
        RtlZeroMemory(&a->ifname, sizeof a->ifname);
    fdo->Flags |= a->lower->Flags & (DO_POWER_PAGABLE | DO_BUFFERED_IO | DO_DIRECT_IO);
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    agxsys_trace("AddDevice done", STATUS_SUCCESS, 0);
    return STATUS_SUCCESS;
}

/* DriverUnload: the service is stopped (sc stop agxsys) or the last device node went away (pnputil /remove-device). Every device was removed (and detached from the firmware) before this runs; nothing is left to free. */
static DRIVER_UNLOAD agxsys_unload;

static VOID agxsys_unload(PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);
    DbgPrint("agxsys: unload (version %s)\n", AGXSYS_BUILD_TAG);
}

DRIVER_INITIALIZE DriverEntry;

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    g_reg_path[0] = 0;
    if (RegistryPath != NULL && RegistryPath->Buffer != NULL && RegistryPath->Length < sizeof g_reg_path - sizeof(WCHAR)) {
        RtlCopyMemory(g_reg_path, RegistryPath->Buffer, RegistryPath->Length);
        g_reg_path[RegistryPath->Length / sizeof(WCHAR)] = 0;
    }
    agxsys_trace("DriverEntry begin " AGXSYS_BUILD_TAG, STATUS_SUCCESS, 0);
    for (ULONG i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++)
        DriverObject->MajorFunction[i] = agxsys_dispatch_other;
    DriverObject->MajorFunction[IRP_MJ_PNP] = agxsys_dispatch_pnp;
    DriverObject->MajorFunction[IRP_MJ_POWER] = agxsys_dispatch_power;
    DriverObject->MajorFunction[IRP_MJ_CREATE] = agxsys_dispatch_openclose;
    DriverObject->MajorFunction[IRP_MJ_CLEANUP] = agxsys_dispatch_openclose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE] = agxsys_dispatch_openclose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = agxsys_dispatch_ioctl;
    DriverObject->DriverExtension->AddDevice = agxsys_add_device;
    DriverObject->DriverUnload = agxsys_unload;
    agxsys_trace("DriverEntry done", STATUS_SUCCESS, 0);
    return STATUS_SUCCESS;
}
