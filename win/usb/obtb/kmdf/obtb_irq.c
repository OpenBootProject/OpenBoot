/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_irq.c: the two interrupt lines obtb connects (EVENTS-PORTS plan A, first light): RX ring 0 of the NHI (TBN _CRS index 0, EL2 forwards the
 * acio line) and the HPM event line (index 30, raised by EL2 for a live HPM event). Nothing else of the 31 lines is connected: their AIC vectors stay
 * masked at EL2 for the whole boot.
 *   RX0 ISR: reads the NHI interrupt status, writes back (W1C, INFERRED) only ring 0's RX bits, counts; its DPC signals rx_ev. The polled CM transport
 *   is unchanged (the event loop that waits on rx_ev is part B of the plan); the post-interrupts probe sends router-0 reads and waits on rx_ev
 *   (react to the event, the ceiling is the failure bound) to show the line delivers.
 *   HPM ISR: no device access; TB_HPM_ACK LOWER drops the line at EL2 (its AIC source stays masked until SERVICE), the DPC queues the work item,
 *   which runs SERVICE (the SPMI transactions at EL2) and drains GET / ACK, one ObLog line per event.
 * The ISR touches the NHI only while irq.live is set (D0Entry sets it when the bring-up left ring 0 up and ACIO on, before the interrupts are
 * connected); D0ExitPreInterruptsDisabled clears it under the interrupt lock before the teardown turns ACIO off (and EL2 masks the port's rows at ACIO off as well). */
#include "obtb_drv.h"
#include "obtb_dsd.h"
#include "tb_nhi_layout.h"
#include "obtb_el2_km.h"

#define LOG(fmt, ...) OBTB_DLOG(dev, fmt, __VA_ARGS__)
#define OBTB_FID_HPM_GET 0xC6000101ull
#define OBTB_FID_HPM_ACK 0xC6000102ull
#define OBTB_HPM_OP_ACK 0u
#define OBTB_HPM_OP_ENABLE 1u
#define OBTB_HPM_OP_DISABLE 2u
#define OBTB_HPM_OP_SERVICE 3u
#define OBTB_HPM_OP_LOWER 4u
#define OBTB_HPM_OP_STAT 5u
#define OBTB_HPM_OP_COLLECT 6u
#define OBTB_TBSVC_PENDING 1
#define OBTB_TBSVC_E_HW (-9)
#define OBTB_TBSVC_E_BUSY (-7)
#define OBTB_HPM_INT_PLUG 2u /* bit 1 of the port controller's event word: a plug went in or out (EL2 counts it as plug_count) */
#define OBTB_HPM_JOB_MS 3000 /* failure bound of one HPM job (EL2's own bound is 500 ms) */
#define OBTB_HPM_F_DONE 1u   /* LOWER answer: the line was the completion of a job */
#define OBTB_HPM_F_EVENT 2u  /* LOWER answer: a chip event is pending */
#define OBTB_HPM_F_LIVE 0x4ull
#define OBTB_PROBE_READS 4u
#define OBTB_PROBE_WAIT_MS 200 /* ceiling of the wait for the RX0 DPC after the probe reads (failure bound) */

extern void ObhidHvcRegs(ULONG64 *Regs);

static LONG64 Hvc(ULONG64 fid, ULONG port, ULONG64 a2, ULONG64 a3, ULONG64 out[4])
{
    ULONG64 r[4] = {fid, port, a2, a3};

    ObhidHvcRegs(r);
    if (out)
        RtlCopyMemory(out, r, sizeof r);
    return (LONG64)r[0];
}

/* ENABLE / DISABLE / SERVICE are START ops at EL2: the hypercall answers PENDING at once and the SPMI transfers run on the EL2 tick (no vCPU is held for
 * them). The completion raises the HPM line; the DPC sets hpm_done_ev (the line's flags came from LOWER); this waits for it, with no timer but the failure
 * bound, and asks COLLECT. An op that has nothing to do on the bus (or an image without the tick work) answers its result directly. PASSIVE level. */
static LONG64 HpmOp(POBTB_DEVICE dev, ULONG op, ULONG64 arg, ULONG64 r[4])
{
    LARGE_INTEGER to;
    LONG64 st;

    KeClearEvent(&dev->irq.hpm_done_ev);
    st = Hvc(OBTB_FID_HPM_ACK, dev->port, op, arg, r);
    if (st != OBTB_TBSVC_PENDING)
        return st;
    to.QuadPart = -10000ll * OBTB_HPM_JOB_MS;
    for (;;) {
        NTSTATUS w = KeWaitForSingleObject(&dev->irq.hpm_done_ev, Executive, KernelMode, FALSE, &to);

        st = Hvc(OBTB_FID_HPM_ACK, dev->port, OBTB_HPM_OP_COLLECT, 0, r);
        if (st != OBTB_TBSVC_PENDING)
            return st;
        if (w == STATUS_TIMEOUT) {
            LOG("TBV HPMEV FAIL port=%lu: HPM op %lu did not finish within %d ms (EL2 job still running)", dev->port, op, OBTB_HPM_JOB_MS);
            return OBTB_TBSVC_E_HW;
        }
    }
}

static volatile ULONG *NhiReg(POBTB_DEVICE dev, ULONG off)
{
    return (volatile ULONG *)(dev->map[OBTB_ROW_ACIO0].va + off);
}

static BOOLEAN ObtbIsrRx0(WDFINTERRUPT intr, ULONG msg)
{
    POBTB_DEVICE dev = ObtGetDevice(WdfInterruptGetDevice(intr));
    struct nhi_irq_words w;
    ULONG st, ours;

    UNREFERENCED_PARAMETER(msg);
    dev->irq.rx_isr++; /* diagnostics: one ISR / DPC of a line at a time */
    if (!dev->irq.live || !dev->map[OBTB_ROW_ACIO0].va || dev->map[OBTB_ROW_ACIO0].len <= NHI_IRQ_STATUS_LO)
        return TRUE; /* our exclusive line; the NHI is not reachable: nothing read (EL2 masks it with the domain) */
    st = READ_REGISTER_ULONG(NhiReg(dev, NHI_IRQ_STATUS_LO));
    dev->irq.rx_status = st;
    if (nhi_irq_ack_words(0, 1, NHI_MAX_RINGS, &w) != 0)
        return TRUE;
    ours = st & w.lo;
    if (ours) {
        WRITE_REGISTER_ULONG(NhiReg(dev, NHI_IRQ_STATUS_LO), ours);
        dev->irq.rx_claimed++; /* diagnostics: one ISR / DPC of a line at a time */
    } else
        dev->irq.rx_none++; /* diagnostics: one ISR / DPC of a line at a time */
    WdfInterruptQueueDpcForIsr(intr);
    return TRUE;
}

static VOID ObtbDpcRx0(WDFINTERRUPT intr, WDFOBJECT obj)
{
    POBTB_DEVICE dev = ObtGetDevice(WdfInterruptGetDevice(intr));

    UNREFERENCED_PARAMETER(obj);
    dev->irq.rx_dpc++; /* diagnostics: one ISR / DPC of a line at a time */
    KeSetEvent(&dev->irq.rx_ev, IO_NO_INCREMENT, FALSE);
}

static BOOLEAN ObtbIsrHpm(WDFINTERRUPT intr, ULONG msg)
{
    POBTB_DEVICE dev = ObtGetDevice(WdfInterruptGetDevice(intr));
    ULONG64 r[4];
    LONG64 st;

    UNREFERENCED_PARAMETER(msg);
    dev->irq.hpm_isr++; /* diagnostics: one ISR / DPC of a line at a time */
    st = Hvc(OBTB_FID_HPM_ACK, dev->port, OBTB_HPM_OP_LOWER, 0, r); /* the line goes low at EL2; no bus access. x1 = what the line was */
    dev->irq.hpm_flags |= st == 0 ? (LONG)(r[1] & (OBTB_HPM_F_DONE | OBTB_HPM_F_EVENT)) : (LONG)OBTB_HPM_F_EVENT; /* the ISR runs under the interrupt lock */
    WdfInterruptQueueDpcForIsr(intr);
    return TRUE;
}

static VOID ObtbDpcHpm(WDFINTERRUPT intr, WDFOBJECT obj)
{
    POBTB_DEVICE dev = ObtGetDevice(WdfInterruptGetDevice(intr));
    LONG f;

    UNREFERENCED_PARAMETER(obj);
    WdfInterruptAcquireLock(intr); /* the ISR's lock: the flags are read and cleared between two ISRs */
    f = dev->irq.hpm_flags;
    dev->irq.hpm_flags = 0;
    WdfInterruptReleaseLock(intr);
    if (f & OBTB_HPM_F_DONE)
        KeSetEvent(&dev->irq.hpm_done_ev, IO_NO_INCREMENT, FALSE); /* an HPM job finished: its waiter collects */
    if (!(f & OBTB_HPM_F_EVENT))
        return; /* a completion only: no chip event to service */
#ifdef OBTB_EVENTS
    if (ObtbEvRunning(dev)) { /* the worker runs SERVICE and acts on the word */
        ObtbEvHpmSignal(dev);
        return;
    }
#endif
    if (dev->hpm_wi)
        WdfWorkItemEnqueue(dev->hpm_wi);
}

#ifdef OBTB_DPFWD
/* The DP event line (W2b; TBN _CRS index 31, a level line EL2 raises for a forwarded port call or a link stage change of a FWD tunnel). No device access:
 * DPX_EV_ACK lowers the line at EL2 and returns the display mask; the DPC signals the event loop, whose worker serves the calls at PASSIVE_LEVEL (obtb_dpl
 * busy-reads MMIO up to 20 ms; the DP_CLK call sleeps). One hypercall, no retry, no wait. */
static BOOLEAN ObtbIsrDp(WDFINTERRUPT intr, ULONG msg)
{
    POBTB_DEVICE dev = ObtGetDevice(WdfInterruptGetDevice(intr));
    unsigned mask = 0, queued = 0;
    int st;

    UNREFERENCED_PARAMETER(msg);
    dev->dpf.isr++; /* diagnostics: one ISR / DPC of the line at a time */
    st = obtb_el2_dpx_ev_ack(&dev->dpf.el2i, (unsigned)dev->port, &mask, &queued);
    if (st != OBTB_EL2_DPX_OK) {
        dev->dpf.isr_st = st;
        dev->dpf.isr_err++; /* ISR under the interrupt lock; the worker logs it; the line may stay high if EL2 refused (no DP line for this port) */
    } else if (mask) {
        dev->dpf.ev_mask |= (LONG)mask; /* the interrupt lock orders it against the worker's take (ObtbDpWork, DpfServe) */
    } else {
        dev->dpf.isr_spurious++;
    }
    WdfInterruptQueueDpcForIsr(intr);
    return TRUE;
}

static VOID ObtbDpcDp(WDFINTERRUPT intr, WDFOBJECT obj)
{
    POBTB_DEVICE dev = ObtGetDevice(WdfInterruptGetDevice(intr));

    UNREFERENCED_PARAMETER(obj);
    dev->dpf.dpc++;
    KeSetEvent(&dev->dpf.ev, IO_NO_INCREMENT, FALSE);
}
#endif

/* SERVICE answered busy: TRUE when the caller should ask again (bounded run), FALSE (with one log line) when the run is used up */
BOOLEAN ObtbHpmBusyRetry(POBTB_DEVICE dev)
{
    if (dev->irq.hpm_svc_st != OBTB_TBSVC_E_BUSY)
        return FALSE;
    if (++dev->irq.hpm_busy_run <= OBTB_HPM_BUSY_RETRIES)
        return TRUE;
    LOG("TBV HPMEV FAIL port=%lu: SERVICE busy %lu times in a row: the event is dropped, the HPM line stays masked at EL2 until the next start",
        dev->port, OBTB_HPM_BUSY_RETRIES);
    dev->irq.hpm_busy_run = 0;
    return FALSE;
}

/* PASSIVE: SERVICE (the SPMI side at EL2), then every queued event, oldest first, released with ACK. A busy SERVICE returns 0 with
 * irq.hpm_svc_st = E_BUSY (ObtbHpmBusyRetry decides whether to ask again). */
ULONG ObtbHpmService(POBTB_DEVICE dev, ULONG force, ULONG *word)
{
    ULONG64 r[4];
    LONG64 st;
    ULONG n, got = 0;

    st = HpmOp(dev, OBTB_HPM_OP_SERVICE, force ? 1u : 0u, r);
    dev->irq.hpm_svc++;
    dev->irq.hpm_svc_st = st;
    dev->irq.hpm_plugs = 0;
    if (st == OBTB_TBSVC_E_BUSY) {
        dev->irq.hpm_busy++;
        LOG("TBV HPMEV service port=%lu busy (SPMI bus lock held past the EL2 bound), run %lu of %lu", dev->port, dev->irq.hpm_busy_run + 1,
            OBTB_HPM_BUSY_RETRIES);
        return 0; /* the event stays pending at EL2: the caller asks again */
    }
    dev->irq.hpm_busy_run = 0;
    LOG("TBV HPMEV service st=%lld queued=%llu ctl_status 0x%llx -> 0x%llx (isr=%ld)", st, r[1], r[2], r[3], dev->irq.hpm_isr);
    for (n = 0; n < 16; n++) {
        st = Hvc(OBTB_FID_HPM_GET, dev->port, 0, 0, r);
        if (st != 0 || !(r[1] & OBTB_HPM_F_LIVE))
            break;
        dev->irq.hpm_events++;
        got++;
        if ((r[1] >> 16) & OBTB_HPM_INT_PLUG)
            dev->irq.hpm_plugs++;
        if (word)
            *word = (ULONG)r[3];
        LOG("TBV HPMEV event port=%lu seq=%llu int=0x%06llx plug_count=%llu data=0x%08llx", dev->port, r[2], (r[1] >> 16) & 0xffffff, r[1] >> 48, r[3]);
        (void)Hvc(OBTB_FID_HPM_ACK, dev->port, OBTB_HPM_OP_ACK, r[2], NULL);
    }
    return got;
}

static VOID ObtbHpmWork(WDFWORKITEM wi)
{
    POBTB_DEVICE dev = ObtGetDevice((WDFDEVICE)WdfWorkItemGetParentObject(wi));

    (void)ObtbHpmService(dev, 0, NULL);
    if (ObtbHpmBusyRetry(dev))
        WdfWorkItemEnqueue(wi); /* the event is still pending at EL2: ask again (each call waited its bound there) */
#ifdef OBTB_BRINGUP
    ObtbLogFlush(dev);
#endif
}

NTSTATUS ObtbIrqPrepare(POBTB_DEVICE dev, WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
    WDF_INTERRUPT_CONFIG c;
    WDF_WORKITEM_CONFIG wc;
    WDF_OBJECT_ATTRIBUTES a;
    ULONG n = WdfCmResourceListGetCount(translated), k = 0;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR rr[2] = {NULL, NULL}, tr[2] = {NULL, NULL};
#ifdef OBTB_DPFWD
    PCM_PARTIAL_RESOURCE_DESCRIPTOR rdp = NULL, tdp = NULL;
#endif
    NTSTATUS st;

    RtlZeroMemory(&dev->irq, sizeof dev->irq);
#ifdef OBTB_DPFWD
    RtlZeroMemory(&dev->dpf, sizeof dev->dpf);
    KeInitializeEvent(&dev->dpf.ev, SynchronizationEvent, FALSE);
    ObtbEl2Init(&dev->dpf.el2i, 0);
#endif
    KeInitializeEvent(&dev->irq.rx_ev, SynchronizationEvent, FALSE);
    KeInitializeEvent(&dev->irq.hpm_done_ev, SynchronizationEvent, FALSE);
    for (ULONG i = 0; i < n; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR t = WdfCmResourceListGetDescriptor(translated, i);

        if (t->Type != CmResourceTypeInterrupt)
            continue;
        if (k == OBTB_IRQ_RX0 || k == OBTB_IRQ_HPM) {
            rr[k == OBTB_IRQ_RX0 ? 0 : 1] = WdfCmResourceListGetDescriptor(raw, i);
            tr[k == OBTB_IRQ_RX0 ? 0 : 1] = t;
        }
#ifdef OBTB_DPFWD
        if (k == OBTB_IRQ_DP) {
            rdp = WdfCmResourceListGetDescriptor(raw, i);
            tdp = t;
        }
#endif
        k++;
    }
    if (!rr[0] || !rr[1])
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    dev->irq.gsiv_rx0 = rr[0]->u.Interrupt.Vector;
    dev->irq.gsiv_hpm = rr[1]->u.Interrupt.Vector;
    WDF_INTERRUPT_CONFIG_INIT(&c, ObtbIsrRx0, ObtbDpcRx0);
    c.InterruptRaw = rr[0];
    c.InterruptTranslated = tr[0];
    st = WdfInterruptCreate(device, &c, WDF_NO_OBJECT_ATTRIBUTES, &dev->irq.rx0);
    if (!NT_SUCCESS(st))
        return st;
    WDF_INTERRUPT_CONFIG_INIT(&c, ObtbIsrHpm, ObtbDpcHpm);
    c.InterruptRaw = rr[1];
    c.InterruptTranslated = tr[1];
    st = WdfInterruptCreate(device, &c, WDF_NO_OBJECT_ATTRIBUTES, &dev->irq.hpm);
    if (!NT_SUCCESS(st))
        return st;
#ifdef OBTB_DPFWD
    if (dev->nirq == OBTB_NIRQ_DP) {
        if (!rdp)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        dev->dpf.gsiv = rdp->u.Interrupt.Vector;
        WDF_INTERRUPT_CONFIG_INIT(&c, ObtbIsrDp, ObtbDpcDp);
        c.InterruptRaw = rdp;
        c.InterruptTranslated = tdp;
        st = WdfInterruptCreate(device, &c, WDF_NO_OBJECT_ATTRIBUTES, &dev->dpf.intr);
        if (!NT_SUCCESS(st))
            return st;
        dev->dpf.line = TRUE;
    }
#endif
    if (dev->hpm_wi)
        return STATUS_SUCCESS; /* one work item for the device's life (a restart prepares again) */
    WDF_WORKITEM_CONFIG_INIT(&wc, ObtbHpmWork);
    WDF_OBJECT_ATTRIBUTES_INIT(&a);
    a.ParentObject = device;
    return WdfWorkItemCreate(&wc, &a, &dev->hpm_wi);
}

/* after the interrupts are connected and enabled (EvtDeviceD0EntryPostInterruptsEnabled, PASSIVE) */
VOID ObtbIrqStart(POBTB_DEVICE dev)
{
    ULONG64 r[4];
    LONG64 st;

    LOG("irq: connected rx0 gsiv %lu, hpm gsiv %lu (record blocks), hpm-live %lu, bring-up up %d", dev->irq.gsiv_rx0, dev->irq.gsiv_hpm, dev->irq.hpm_live,
        (int)dev->up);
#ifdef OBTB_DPFWD
    LOG("irq: dp line %s gsiv %lu, forwarding %s", dev->dpf.line ? "connected" : "absent", dev->dpf.gsiv, dev->dpf.active ? "on" : "off");
#endif
    if (dev->irq.hpm_live) {
        ULONG k = 0;

        do /* busy: EL2 waited its bound for the SPMI bus lock on each call; asked again a bounded number of times */
            st = HpmOp(dev, OBTB_HPM_OP_ENABLE, 0, r);
        while (st == OBTB_TBSVC_E_BUSY && ++k <= OBTB_HPM_BUSY_RETRIES);
        dev->irq.hpm_busy += k;
        dev->irq.hpm_enabled = st == 0;
        LOG("TBV HPMEV enable port=%lu st=%lld busy=%lu (0 = the chip mask and the controller bit are set; -5 = another slave is enabled on the controller; -7 = the SPMI bus stayed busy)",
            dev->port, st, k);
    }
#ifndef OBTB_EVENTS
    if (dev->up && dev->irq.live)
        ObtbIrqArm(dev);
#endif
}

/* ring 0 is up and ACIO on (PASSIVE; D0EntryPostInterruptsEnabled, or the event loop's worker after a bring-up) */
VOID ObtbIrqArm(POBTB_DEVICE dev)
{
    LONG before, after;
    LARGE_INTEGER to;
    uint32_t v = 0;
    unsigned i, ok = 0;
    NTSTATUS w = STATUS_TIMEOUT;

    if (!dev->irq.rx0 || !dev->up || dev->evw.stuck) /* stuck: the stop gave up on this worker, the interrupt objects may be gone */
        return;
    WdfInterruptAcquireLock(dev->irq.rx0);
    dev->irq.live = TRUE; /* the RX0 ISR may read the NHI from here on */
    WdfInterruptReleaseLock(dev->irq.rx0);
    /* the NHI raises a ring's dedicated line only with its enable bit (macOS enableInterrupt: RMW 0xd0010, RX h -> bit 12 + h); the bring-up
     * (polled) never set it. ObtbIrqStop clears it again before the teardown. */
    {
        ULONG en = READ_REGISTER_ULONG(NhiReg(dev, NHI_IRQ_ENABLE));

        WRITE_REGISTER_ULONG(NhiReg(dev, NHI_IRQ_ENABLE), en | nhi_irq_enable_bit(0, 1));
        LOG("irq: nhi enable 0x%08lx -> 0x%08lx (RX0 bit %lu), status 0x%08lx", en, READ_REGISTER_ULONG(NhiReg(dev, NHI_IRQ_ENABLE)),
            (ULONG)nhi_irq_enable_bit(0, 1), READ_REGISTER_ULONG(NhiReg(dev, NHI_IRQ_STATUS_LO)));
        dev->irq.nhi_en = TRUE;
    }
    /* the RX0 probe: router-0 reads on ring 0, each answered on RX ring 0; the interrupt is counted by the ISR and signalled by its DPC */
    if (!dev->cm.io)
        return; /* no connection manager on ring 0 (the enumeration did not run): no probe */
    before = dev->irq.rx_isr;
    KeClearEvent(&dev->irq.rx_ev);
    for (i = 0; i < OBTB_PROBE_READS; i++)
        if (obcm_cfg_read(&dev->cm.cfg, 0, OBCM_SPACE_ROUTER, 0, 0, 1, &v) == 0)
            ok++;
    to.QuadPart = -10000ll * OBTB_PROBE_WAIT_MS;
    if (ok)
        w = KeWaitForSingleObject(&dev->irq.rx_ev, Executive, KernelMode, FALSE, &to);
    after = dev->irq.rx_isr;
    LOG("TBV NHIIRQ %s port=%lu gsiv=%lu reads=%u/%u router0=0x%08x rx_isr %ld -> %ld claimed=%ld none=%ld dpc=%ld status_last=0x%08lx wait=0x%08x",
        (ok && after > before && w == STATUS_SUCCESS) ? "PASS" : "FAIL", dev->port, dev->irq.gsiv_rx0, ok, OBTB_PROBE_READS, v, before, after, dev->irq.rx_claimed,
        dev->irq.rx_none, dev->irq.rx_dpc, dev->irq.rx_status, w);
#ifdef OBTB_BRINGUP
    ObtbLogFlush(dev);
#endif
}

/* before ACIO goes (PASSIVE): the RX0 enable bit is cleared while the NHI is still powered, the ISR stops reading */
VOID ObtbIrqDisarm(POBTB_DEVICE dev)
{
    if (!dev->irq.rx0 || (dev->evw.stuck && KeGetCurrentThread() == dev->evw.self))
        return;
    WdfInterruptAcquireLock(dev->irq.rx0);
    if (dev->irq.nhi_en && dev->irq.live) /* the NHI is still powered here: the RX0 enable bit goes before the teardown */
        WRITE_REGISTER_ULONG(NhiReg(dev, NHI_IRQ_ENABLE), READ_REGISTER_ULONG(NhiReg(dev, NHI_IRQ_ENABLE)) & ~nhi_irq_enable_bit(0, 1));
    dev->irq.nhi_en = FALSE;
    dev->irq.live = FALSE;
    WdfInterruptReleaseLock(dev->irq.rx0);
}

/* before the interrupts are disabled and before the teardown (EvtDeviceD0ExitPreInterruptsDisabled, PASSIVE) */
VOID ObtbIrqStop(POBTB_DEVICE dev)
{
    LONG64 st = 0;
    ULONG64 r0[4];

    ObtbIrqDisarm(dev);
    if (dev->irq.hpm_enabled && !dev->irq.lab_keep_hpm) {
        st = HpmOp(dev, OBTB_HPM_OP_DISABLE, 0, r0);
        dev->irq.hpm_enabled = FALSE;
    } else if (dev->irq.hpm_enabled) {
        LOG("irq: lab LabKeepHpm: the HPM path stays enabled at EL2 over the stop (events while stopped raise the line; the next start services them)%s", "");
    }
    if (dev->hpm_wi)
        WdfWorkItemFlush(dev->hpm_wi);
#ifdef OBTB_DPFWD
    if (dev->dpf.line)
        LOG("irq: dp isr=%ld err=%ld (last st %ld) spurious=%ld dpc=%ld", dev->dpf.isr, dev->dpf.isr_err, dev->dpf.isr_st, dev->dpf.isr_spurious, dev->dpf.dpc);
#endif
    LOG("irq: stop rx_isr=%ld claimed=%ld none=%ld hpm_isr=%ld svc=%lu events=%lu busy=%lu hpm disable st=%lld", dev->irq.rx_isr, dev->irq.rx_claimed,
        dev->irq.rx_none, dev->irq.hpm_isr, dev->irq.hpm_svc, dev->irq.hpm_events, dev->irq.hpm_busy, st);
    if (dev->irq.hpm_live) { /* EL2's own figures of the HPM path: the longest ENABLE / DISABLE / SERVICE call, busy answers, spurious events */
        ULONG64 a[4], b[4], c[4], d[4], e[4];
        LONG64 s1 = Hvc(OBTB_FID_HPM_ACK, dev->port, OBTB_HPM_OP_STAT, 1, a), s2 = Hvc(OBTB_FID_HPM_ACK, dev->port, OBTB_HPM_OP_STAT, 2, b);
        LONG64 s3 = Hvc(OBTB_FID_HPM_ACK, dev->port, OBTB_HPM_OP_STAT, 3, c), s4 = Hvc(OBTB_FID_HPM_ACK, dev->port, OBTB_HPM_OP_STAT, 4, d);
        LONG64 s5 = Hvc(OBTB_FID_HPM_ACK, dev->port, OBTB_HPM_OP_STAT, 5, e);

        LOG("TBV HPMEV stat port=%lu st=%lld/%lld ns_max enable=%llu disable=%llu service=%llu el2 busy=%llu spurious=%llu sp_trips=%llu", dev->port, s1, s2,
            a[1], a[2], a[3], b[1], b[2], b[3]);
        LOG("TBV HPMEV job port=%lu st=%lld/%lld/%lld job_ns_max enable=%llu disable=%llu service=%llu tick visits=%llu visit_ns_max=%llu wakes=%llu", dev->port, s3, s4, s5,
            c[1], c[2], c[3], d[1], d[2], d[3]);
        LOG("TBV HPMEV fail port=%lu last=0x%08llx polls=%llu us=%llu count=%llu (reg | phase<<8 | code<<16 | last select byte<<24)", dev->port, e[1], e[2] >> 32, e[2] & 0xffffffffull,
            e[3]);
    }
}

/* PrepareHardware (bring-up builds): the record-patched _DSD integer "hpm-live" */
VOID ObtbIrqDsd(POBTB_DEVICE dev, const UCHAR *dsd, ULONG got)
{
    uint64_t v = 0;
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"LabKeepHpm");
    WDFKEY key;
    ULONG keep = 0;

    dev->irq.hpm_live = (got && obtb_dsd_int(dsd, got, "hpm-live", &v) == 0 && v == 1) ? 1 : 0;
    /* lab switch (service Parameters, DWORD, default 0): keep the HPM path enabled at EL2 over a stop, so an HPM event while the device is
     * disabled is seen at the next start (the first light of the live path without a cable action of the owner) */
    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        if (!NT_SUCCESS(WdfRegistryQueryULong(key, &name, &keep)))
            keep = 0;
        WdfRegistryClose(key);
    }
    dev->irq.lab_keep_hpm = keep == 1;
}
