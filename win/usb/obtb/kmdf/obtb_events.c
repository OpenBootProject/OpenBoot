/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_events.c: the event loop of one obtb device (EVENTS-PORTS plan B; build switch OBTB_EVENTS, needs OBTB_BRINGUP). NOT RUN ON HARDWARE
 * at the time of writing (see the run notes).
 *
 * One system thread per device, created after the interrupts are connected (D0EntryPostInterruptsEnabled) and joined before they go
 * (D0ExitPreInterruptsDisabled). It waits with no timeout on {stop, RX ring 0 (rx_ev, set by the RX0 DPC), HPM event (set by the HPM DPC),
 * lab control (a registry change, only with LabCtl=1)}: an idle port costs no wake-up. Every ring-0 access, obcm_* call and TB_* hypercall of
 * runtime events runs on this thread (one consumer, no lock between the DPCs and the connection manager). The decisions are the pure state
 * machine of core/obtb_ev.c:
 *   start: the HPM data status word (EL2 live event or boot snapshot) says CIO -> bring-up here (the old D0Entry sequence), else WAIT_CABLE: no
 *     ACIO request, the port's lines stay masked at EL2, only the HPM path is armed.
 *   HPM event: SERVICE (the SPMI side at EL2) and the newest word -> bring-up (CIO partner), teardown (cable gone), or nothing.
 *   USB3 partner without CIO (start or event): after OBTB_EV_USB_SETTLE_MS without another event the direct USB3 lanes through obatc; down when the cable goes.
 *   RX ring 0: drain (side() hands plug events and notifications to obcm_event), obcm_ev_run (the hooks of core/obtb_ev.c forget or open link
 *     tunnels), then what the hooks left: the first tunnels (late cable / LabNoTunnels), a PCI rescan (RCON(1) = bus check of PCI1), a teardown
 *     (power-down request, e.g. host primary lane unplug).
 *   teardown here (not a PnP callback): RX0 disarmed, PCI1 ejected with RCST = 0 as the signal (30 s failure bound; a stop of the worker ends the wait at once,
 *     R-UNPLUG: the removal that joins this thread is the PnP action the eject is queued behind), then the old full teardown.
 * Lab control (diagnosis only; service Parameters, LabCtl=1 arms a registry-change notification): DWORD LabCmd = op << 28 | route, the worker reads
 * and deletes it. route = the CHILD router's route (its parent and the parent's lane adapter follow from it). op 1 downstream port reset pulse
 * (PORT_CS_19 bit 0, the macOS 100 ms hold), 2 lane disable (LANE_ADP_CS_1 bit 14, the lane adapter and its dual), 3 lane enable, 4 PCI rescan
 * (RCON(1)), 5 status line. The link goes down / comes back in hardware and the router's own plug events drive the loop. */
#include "obtb_drv.h"

#ifdef OBTB_EVENTS
#include "tb_nhi_layout.h"
#include "obtb_el2_km.h"

#define LOG(fmt, ...) OBTB_DLOG(dev, fmt, __VA_ARGS__)
#define OBTB_EV_EJECT_US 30000000u   /* failure bound of the PCI1 eject in an event teardown (as the deferred teardown) */
#define OBTB_EV_RUNS 8u              /* obcm_ev_run calls per wake-up before the worker looks at its other events (fairness) */
#define OBTB_LANE1_LD (1u << 14)     /* LANE_ADP_CS_1 Lane Disable (USB4 spec; Linux LANE_ADP_CS_1_LD) */
#define OBTB_LAB_OP_DPR 1u
#define OBTB_LAB_OP_LD 2u
#define OBTB_LAB_OP_LE 3u
#define OBTB_LAB_OP_RESCAN 4u
#define OBTB_LAB_OP_STAT 5u
#define OBTB_LAB_OP_HPMSVC 6u /* a SERVICE with the force argument: the chip's event register is read through the EL2 job engine without a controller event */

/* exported by the kernel, declared in ntifs.h only (this driver builds against ntddk.h) */
NTSYSAPI NTSTATUS NTAPI ZwCreateEvent(PHANDLE EventHandle, ACCESS_MASK DesiredAccess, POBJECT_ATTRIBUTES ObjectAttributes, EVENT_TYPE EventType,
                                      BOOLEAN InitialState);
NTSYSAPI NTSTATUS NTAPI ZwNotifyChangeKey(HANDLE KeyHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext, PIO_STATUS_BLOCK IoStatusBlock,
                                          ULONG CompletionFilter, BOOLEAN WatchTree, PVOID Buffer, ULONG BufferSize, BOOLEAN Asynchronous);

static KSTART_ROUTINE ObtbEvWorker;

/* GUID_DEVICE_INTERFACE_ARRIVAL (wdmguid.h; spelled here so no extra import library is needed) */
static const GUID ObtbGuidIfArrival = {0xcb3a4004, 0x46f0, 0x11d0, {0xb0, 0x8f, 0x00, 0x60, 0x97, 0x13, 0x05, 0x3f}};

/* The obatc device interface arrived (any port: the worker looks for its own again). The callback runs at PASSIVE_LEVEL in the PnP manager's context;
 * it only signals. IoRegisterPlugPlayNotification delivers the interfaces that exist already before it returns. */
static NTSTATUS ObtbAtcArrived(PVOID notification, PVOID ctx)
{
    PDEVICE_INTERFACE_CHANGE_NOTIFICATION n = (PDEVICE_INTERFACE_CHANGE_NOTIFICATION)notification;
    POBTB_DEVICE dev = (POBTB_DEVICE)ctx;

    if (IsEqualGUID(&n->Event, &ObtbGuidIfArrival))
        KeSetEvent(&dev->evw.atc_ev, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

/* The bring-up needs the obatc instance of this port (the PHY). obtb may start before obatc has registered its interface (boot order is not ours): wait
 * for the arrival notification, no polling and no ceiling but the stop event (a device that is being stopped ends the wait). TRUE = found (dev->atc_file
 * held for the bring-up), FALSE = stopped or the notification could not be registered. */
static BOOLEAN WaitAtc(POBTB_DEVICE dev)
{
    struct obtb_evw *w = &dev->evw;
    PVOID objs[2];
    BOOLEAN logged = FALSE;
    NTSTATUS st;

    if (!w->atc_notify) {
        st = IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange, PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
                                            (PVOID)&GUID_OBATC_IF, WdfDriverWdmGetDriverObject(WdfGetDriver()), ObtbAtcArrived, dev, &w->atc_notify);
        if (!NT_SUCCESS(st)) {
            w->atc_notify = NULL;
            LOG("ev: obatc interface notification 0x%08x: the bring-up looks once", st);
            return NT_SUCCESS(ObtbAtcFind(dev));
        }
    }
    objs[0] = &w->stop_ev;
    objs[1] = &w->atc_ev;
    for (;;) {
        if (NT_SUCCESS(ObtbAtcFind(dev)))
            return TRUE;
        if (!logged) {
            logged = TRUE;
            LOG("TBV EV WAIT-ATC port=%lu: no obatc interface yet, waiting for its arrival (PnP notification)", dev->port);
            ObtbLogFlush(dev);
        }
        st = KeWaitForMultipleObjects(2, objs, WaitAny, Executive, KernelMode, FALSE, NULL, w->wb);
        if (st != STATUS_WAIT_0 + 1)
            return FALSE; /* stop (or a failed wait) */
        if (logged)
            LOG("ev: an obatc interface arrived, looking for port %lu", dev->port);
    }
}

/* obtb_cm_io.wait_rx: the RX0 interrupt instead of the 2 us poll, only on the worker and only while RX0 is armed */
static void CmWaitRx(void *ctx, uint32_t us)
{
    POBTB_DEVICE dev = (POBTB_DEVICE)ctx;
    LARGE_INTEGER t;

    if (!dev->irq.nhi_en || KeGetCurrentThread() != dev->evw.self) {
        dev->ops.delay_us(dev->ops.ctx, 2);
        return;
    }
    t.QuadPart = -(LONGLONG)us * 10;
    (void)KeWaitForSingleObject(&dev->irq.rx_ev, Executive, KernelMode, FALSE, &t);
}

static int Tunnels(POBTB_DEVICE dev)
{
    return dev->u3.enabled || dev->pcie.enabled;
}

static VOID Stat(POBTB_DEVICE dev, const char *why)
{
    struct obtb_evw *w = &dev->evw;
    const struct obcm_ev *ev = dev->cm.ev;

    /* two lines: one ObLog line keeps OBLOG_LINE characters */
    LOG("TBV EVSTAT %s port=%lu state=%s word=0x%08lx wake rx=%lu hpm=%lu lab=%lu runs=%lu events=%lu rescans=%lu isr rx=%ld hpm=%ld", why, dev->port,
        obtb_ev_state_name(w->sm.st), (ULONG)w->sm.word, w->wake_rx, w->wake_hpm, w->wake_lab, w->runs, w->events, w->rescans, dev->irq.rx_isr,
        dev->irq.hpm_isr);
    LOG("TBV EVSTAT2 %s p%lu inval=%u plug=%u unplug=%u lost=%u added=%u pd=%u ev post=%u proc=%u coal=%u stale=%u tlost=%u links u3=%u pcie=%u",
        why, dev->port, w->topo.n_inval, w->topo.n_plug, w->topo.n_unplug, w->topo.n_lost, w->topo.n_added, w->topo.n_pd, ev ? ev->st.posted : 0,
        ev ? ev->st.processed : 0, ev ? ev->st.coalesced : 0, ev ? ev->st.stale : 0, ev ? ev->st.tunnels_lost : 0, dev->u3.nx, dev->pcie.nx);
}

/* after a bring-up that ended up: obcm_event on the model, the hooks, RX0 armed (with its probe), transactions wait on the interrupt */
static VOID Arm(POBTB_DEVICE dev)
{
    struct obtb_evw *w = &dev->evw;
    struct obcm_ev_hooks hk;
    struct obcm_ev_opts o;

    RtlZeroMemory(&w->topo, sizeof w->topo);
    w->topo.m = &dev->cm;
    w->topo.e = dev->enm;
    w->topo.u3 = &dev->u3;
    w->topo.pcie = &dev->pcie;
#ifdef OBTB_DP
    w->topo.dp = &dev->dp;
#endif
    w->topo.tunnels = Tunnels(dev);
    obtb_ev_hooks(&hk, &w->topo);
    RtlZeroMemory(&o, sizeof o);
    o.hs = &dev->hs;
    if (dev->enm && !dev->cm.ev)
        dev->cm.ev = obcm_ev_create(dev->enm, dev->tun, &hk, &o);
#ifdef OBTB_DP
    w->topo.need_dp_scan = 1; /* events that arrived between the bring-up's DP scan and here had no consumer: look for sinks once more (idempotent) */
#endif
    ObtbIrqArm(dev);
    dev->cmio.wait_rx = CmWaitRx;
    LOG("TBV EVENTS ARMED port=%lu rx_gsiv=%lu hpm_gsiv=%lu hpm_enabled=%d cm_ev=%d tunnels=%d u3 links=%u pcie links=%u", dev->port, dev->irq.gsiv_rx0,
        dev->irq.gsiv_hpm, (int)dev->irq.hpm_enabled, dev->cm.ev != NULL, w->topo.tunnels, dev->u3.nx, dev->pcie.nx);
}

static enum obtb_ev_act DoBringUp(POBTB_DEVICE dev)
{
    struct obtb_evw *w = &dev->evw;
    NTSTATUS st;

    LOG("ev: bring-up port=%lu word=0x%08lx (%s)", dev->port, (ULONG)w->sm.word, obtb_ev_cable_name(w->sm.cable));
    if (!WaitAtc(dev)) {
        LOG("TBV EV BRINGUP FAIL port=%lu: stopped before the obatc interface of this port appeared", dev->port);
        return obtb_ev_bringup_done(&w->sm, 0);
    }
    dev->hpm_force = TRUE;
    dev->hpm_force_word = w->sm.word;
    st = ObtbBringUp(dev); /* a failure tears itself down */
    dev->hpm_force = FALSE;
    dev->up = NT_SUCCESS(st);
    if (dev->up)
        Arm(dev);
    LOG("TBV EV BRINGUP %s port=%lu status=0x%08x", dev->up ? "PASS" : "FAIL", dev->port, st);
    return obtb_ev_bringup_done(&w->sm, dev->up);
}

/* a USB3 partner without CIO: the PHY in USB3 mode and usb-drd on it; usbxhci sees a connection on its SuperSpeed root port */
static enum obtb_ev_act DoUsbUp(POBTB_DEVICE dev)
{
    struct obtb_evw *w = &dev->evw;
    NTSTATUS st = STATUS_CANCELLED;

    LOG("ev: usb3 lanes port=%lu word=0x%08lx", dev->port, (ULONG)w->sm.word);
    if (WaitAtc(dev))
        st = ObtbUsb3DirectUp(dev, w->sm.word);
    LOG("TBV EV USB3 %s port=%lu status=0x%08x", NT_SUCCESS(st) ? "PASS" : "FAIL", dev->port, st);
    return obtb_ev_usb_up_done(&w->sm, NT_SUCCESS(st));
}

static enum obtb_ev_act DoUsbDown(POBTB_DEVICE dev)
{
    LOG("ev: usb3 lanes down port=%lu word=0x%08lx", dev->port, (ULONG)dev->evw.sm.word);
    ObtbUsb3DirectDown(dev);
    return obtb_ev_usb_down_done(&dev->evw.sm);
}

/* In USB_SETTLE: the relative timeout until the lanes may come up (0 = now). Every entry of the state starts the time again. */
static LONGLONG SettleLeft(struct obtb_evw *w)
{
    ULONGLONG now = KeQueryInterruptTime();

    if (w->settle_seen != w->sm.n_settle) {
        w->settle_seen = w->sm.n_settle;
        w->settle_end = now + OBTB_EV_USB_SETTLE_MS * 10000ull;
    }
    return now >= w->settle_end ? 0 : (LONGLONG)(w->settle_end - now);
}

static enum obtb_ev_act DoTeardown(POBTB_DEVICE dev)
{
    struct obtb_evw *w = &dev->evw;

    LOG("ev: teardown port=%lu (cable %s)", dev->port, w->sm.cable_gone ? "gone" : "still reported");
    Stat(dev, "before-teardown");
    ObtbIrqDisarm(dev);
    dev->cmio.wait_rx = NULL;
    if (dev->pcie_shown && !ObtbPciEject(dev, OBTB_EV_EJECT_US)) {
        /* the dock's PCIe devices are still there: nothing is torn down under them (contained); events re-armed, and the next event of any
         * kind asks for the teardown again (BLOCKED; a CIO word = the cable is back: full teardown, then a fresh bring-up) */
        LOG("TBV EV TEARDOWN FAIL port=%lu stage=eject: PCI%lu still revealed, everything stays installed; teardown-blocked, the next event retries",
            dev->port, dev->port - 1);
        ObtbIrqArm(dev);
        dev->cmio.wait_rx = CmWaitRx;
        return obtb_ev_teardown_blocked(&w->sm);
    }
    ObtbTeardownAll(dev); /* also destroys the obcm_event context */
    dev->up = FALSE;
    LOG("TBV EV TEARDOWN PASS port=%lu", dev->port);
    return obtb_ev_teardown_done(&w->sm);
}

/* RX ring 0 woke the worker (or a lab command made config traffic): drain, run, then the platform work the hooks asked for */
static enum obtb_ev_act DoRing(POBTB_DEVICE dev)
{
    struct obtb_evw *w = &dev->evw;
    unsigned k;
    int n;

    if (!dev->up || !dev->cm.io)
        return OBTB_EV_ACT_NONE;
    obtb_cm_drain(&dev->cm);
    for (k = 0; k < OBTB_EV_RUNS && dev->cm.ev && obcm_ev_pending(dev->cm.ev); k++) {
        n = obcm_ev_run(dev->cm.ev);
        w->runs++;
        if (n > 0)
            w->events += (ULONG)n;
        obtb_cm_drain(&dev->cm);
    }
    /* The run asked for the port's teardown: no tunnel is built, no sink looked for and no bus check of PCI1 sent under it (HP-polish item b); the eject of the
     * teardown is the only PCI action. Tunnels built here would also start the root complex object anew while the old one is still powered. */
    if (obtb_ev_settle(&w->topo))
        LOG("TBV EV BUILD skipped port=%lu: the port is being torn down", dev->port);
    if (w->topo.need_tunnels) {
        w->topo.need_tunnels = 0;
        LOG("ev: building the tunnels after a plug event (late cable / LabNoTunnels)%s", "");
        ObtbBuildTunnels(dev);
        w->topo.tunnels = Tunnels(dev);
        LOG("TBV LATE %s port=%lu source=ring0 u3=%d pcie=%d u3 links=%u pcie links=%u shown=%d", w->topo.tunnels ? "PASS" : "FAIL", dev->port,
            (int)dev->u3.enabled, (int)dev->pcie.enabled, dev->u3.nx, dev->pcie.nx, (int)dev->pcie_shown);
        w->topo.pci_changed = 0; /* the reveal of StepPcie is the bus check */
    }
    if (w->topo.pci_changed) {
        w->topo.pci_changed = 0;
        if (dev->pcie_shown) {
            ULONG v = ObtbRcon(dev, 1);

            w->rescans++;
            LOG("TBV EV RESCAN port=%lu RCON(1) -> %lu (bus check of PCI%lu after a PCIe link tunnel change)", dev->port, v, dev->port - 1);
        }
    }
#ifdef OBTB_DP
    if (w->topo.dp_down) {
        unsigned mask = w->topo.dp_down;

        w->topo.dp_down = 0;
        ObtbDpDown(dev, mask);
    }
    if (w->topo.need_dp_scan) {
        w->topo.need_dp_scan = 0;
        ObtbDpScan(dev);
    }
#endif
    if (w->topo.pd_reason) {
        unsigned r = w->topo.pd_reason;

        w->topo.pd_reason = 0;
        return obtb_ev_power_down(&w->sm, r);
    }
    return OBTB_EV_ACT_NONE;
}

static enum obtb_ev_act DoHpm(POBTB_DEVICE dev, ULONG force)
{
    struct obtb_evw *w = &dev->evw;
    ULONG word = 0, n = ObtbHpmService(dev, force, &word);
    enum obtb_ev_state was = w->sm.st;
    enum obtb_ev_act a;

    if (!n) {
        if (ObtbHpmBusyRetry(dev))
            KeSetEvent(&w->hpm_ev, IO_NO_INCREMENT, FALSE); /* the event is still pending at EL2 (busy bus): ask again on the next turn */
        return OBTB_EV_ACT_NONE;
    }
    a = obtb_ev_hpm_plug(&w->sm, word, dev->irq.hpm_plugs);
    if (was == OBTB_EV_UP && w->sm.st == OBTB_EV_TEARDOWN && w->sm.cable == OBTB_EV_CABLE_CIO)
        LOG("TBV EV MOVED port=%lu plugs=%lu: the cable was out and in while the port was busy, down and up again (%u so far)", dev->port, dev->irq.hpm_plugs, w->sm.n_moved);
    LOG("TBV EV HPM port=%lu events=%lu word=0x%08lx cable=%s state %s -> %s action=%d", dev->port, n, word, obtb_ev_cable_name(w->sm.cable),
        obtb_ev_state_name(was), obtb_ev_state_name(w->sm.st), (int)a);
    return a;
}

/* ---- lab control ---- */
static VOID LabArm(POBTB_DEVICE dev)
{
    struct obtb_evw *w = &dev->evw;
    NTSTATUS st = ZwNotifyChangeKey(WdfRegistryWdmGetHandle(w->lab_key), w->lab_evh, NULL, NULL, &w->lab_iosb, REG_NOTIFY_CHANGE_LAST_SET, FALSE, NULL, 0,
                                    TRUE);

    if (!NT_SUCCESS(st))
        LOG("ev: lab notify 0x%08x", st);
}

static VOID LabOpen(POBTB_DEVICE dev)
{
    struct obtb_evw *w = &dev->evw;
    OBJECT_ATTRIBUTES oa;
    NTSTATUS st;

    w->lab_ev = NULL;
    w->lab_evh = NULL;
    w->lab_key = NULL;
    if (ObtbLabValue(L"LabCtl", 0) != 1)
        return;
    st = WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ | KEY_SET_VALUE | KEY_NOTIFY, WDF_NO_OBJECT_ATTRIBUTES, &w->lab_key);
    if (!NT_SUCCESS(st)) {
        w->lab_key = NULL;
        LOG("ev: lab key 0x%08x", st);
        return;
    }
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    st = ZwCreateEvent(&w->lab_evh, EVENT_ALL_ACCESS, &oa, SynchronizationEvent, FALSE);
    if (NT_SUCCESS(st))
        st = ObReferenceObjectByHandle(w->lab_evh, EVENT_ALL_ACCESS, *ExEventObjectType, KernelMode, (PVOID *)&w->lab_ev, NULL);
    if (!NT_SUCCESS(st)) {
        LOG("ev: lab event 0x%08x", st);
        if (w->lab_evh)
            ZwClose(w->lab_evh);
        w->lab_evh = NULL;
        w->lab_ev = NULL;
        WdfRegistryClose(w->lab_key);
        w->lab_key = NULL;
        return;
    }
    LabArm(dev);
    LOG("ev: lab control armed (LabCmd = op << 28 | child route: 1 dpr, 2 lane off, 3 lane on, 4 rescan, 5 stat)%s", "");
}

static VOID LabClose(POBTB_DEVICE dev)
{
    struct obtb_evw *w = &dev->evw;

    if (w->lab_key)
        WdfRegistryClose(w->lab_key); /* closing the key ends the pending notification */
    if (w->lab_ev)
        ObDereferenceObject(w->lab_ev);
    if (w->lab_evh)
        ZwClose(w->lab_evh);
    w->lab_key = NULL;
    w->lab_ev = NULL;
    w->lab_evh = NULL;
}

/* rmw of one dword of adapter config space; 0 or a negative code */
static int AdpRmw(POBTB_DEVICE dev, uint64_t route, unsigned a, unsigned off, uint32_t clr, uint32_t set, uint32_t *was, uint32_t *now)
{
    uint32_t v = 0;
    int r = obcm_cfg_read(&dev->cm.cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)a, (uint16_t)off, 1, &v);

    *was = v;
    *now = 0;
    if (r)
        return r;
    v = (v & ~clr) | set;
    if ((r = obcm_cfg_write(&dev->cm.cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)a, (uint16_t)off, 1, &v)))
        return r;
    return obcm_cfg_read(&dev->cm.cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)a, (uint16_t)off, 1, now);
}

static VOID LabCmd(POBTB_DEVICE dev, ULONG cmd)
{
    ULONG op = cmd >> 28;
    uint64_t child = cmd & 0x0fffffffu, parent;
    unsigned d = obcm_route_depth(child), a, i;
    struct obcm_router *r;
    uint32_t was = 0, now = 0;
    int rc = 0;

    dev->evw.labcmds++;
    if (op == OBTB_LAB_OP_STAT) {
        Stat(dev, "lab");
        return;
    }
    if (op == OBTB_LAB_OP_HPMSVC) {
        dev->evw.lab_hpm_force = 1; /* DoLab runs it after this returns (it may produce a word for the state machine) */
        return;
    }
    if (op == OBTB_LAB_OP_RESCAN) {
        LOG("TBV LAB rescan RCON(1) -> %lu", dev->pcie_shown ? ObtbRcon(dev, 1) : 0xfffffffeu);
        return;
    }
    if (!dev->up || !dev->enm || !d || !obcm_route_valid(child)) {
        LOG("TBV LAB refused cmd=0x%08lx (port up %d, depth %u)", cmd, (int)dev->up, d);
        return;
    }
    a = obcm_route_level(child, d - 1);
    parent = child & ~((uint64_t)0xff << (8 * (d - 1)));
    r = obcm_enum_find(dev->enm, parent);
    if (!r || a == 0 || a >= OBCM_ENUM_MAX_ADAPTERS || !r->ad[a].present) {
        LOG("TBV LAB refused cmd=0x%08lx: no adapter %u on r%llx", cmd, a, (unsigned long long)parent);
        return;
    }
    switch (op) {
    case OBTB_LAB_OP_DPR: {
        unsigned off = r->ad[a].cap_usb4 + OBCM_PORTCAP_CS19;
        LARGE_INTEGER t;

        if (!r->ad[a].cap_usb4) {
            LOG("TBV LAB dpr r%llx a%u: no USB4 port capability", (unsigned long long)parent, a);
            return;
        }
        rc = AdpRmw(dev, parent, a, off, 0, OBCM_PORT_CS19_DPR, &was, &now);
        t.QuadPart = -(LONGLONG)OBCM_DPR_HOLD_US * 10; /* the reset is a pulse of this length (macOS SwitchOS::resetChild), not a wait for an event */
        KeDelayExecutionThread(KernelMode, FALSE, &t);
        {
            uint32_t w2 = 0, n2 = 0;
            int rc2 = AdpRmw(dev, parent, a, off, OBCM_PORT_CS19_DPR, 0, &w2, &n2);

            LOG("TBV LAB dpr r%llx a%u cs19 0x%08x -> 0x%08x r=%d, release -> 0x%08x r=%d", (unsigned long long)parent, a, was, now, rc, n2, rc2);
        }
        break;
    }
    case OBTB_LAB_OP_LD:
    case OBTB_LAB_OP_LE:
        for (i = 0; i < 2; i++) {
            unsigned ad = i ? r->ad[a].dual : a;

            if (!ad || ad >= OBCM_ENUM_MAX_ADAPTERS || !r->ad[ad].cap_lane)
                continue;
            rc = AdpRmw(dev, parent, ad, r->ad[ad].cap_lane + OBCM_LANE_CS_1, op == OBTB_LAB_OP_LD ? 0 : OBTB_LANE1_LD,
                        op == OBTB_LAB_OP_LD ? OBTB_LANE1_LD : 0, &was, &now);
            LOG("TBV LAB lane %s r%llx a%u cs1 0x%08x -> 0x%08x r=%d", op == OBTB_LAB_OP_LD ? "off" : "on", (unsigned long long)parent, ad, was, now, rc);
        }
        break;
    default:
        LOG("TBV LAB unknown op %lu (cmd 0x%08lx)", op, cmd);
        break;
    }
}

static enum obtb_ev_act DoLab(POBTB_DEVICE dev)
{
    struct obtb_evw *w = &dev->evw;
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"LabCmd");
    ULONG cmd = 0;
    BOOLEAN have;

    w->wake_lab++;
    have = NT_SUCCESS(WdfRegistryQueryULong(w->lab_key, &name, &cmd)) && cmd;
    if (have)
        (void)WdfRegistryRemoveValue(w->lab_key, &name); /* before the notification is armed again: the removal does not wake us */
    LabArm(dev);
    if (!have)
        return OBTB_EV_ACT_NONE;
    LOG("ev: lab command 0x%08lx", cmd);
    LabCmd(dev, cmd);
    if (w->lab_hpm_force) {
        enum obtb_ev_act a;

        w->lab_hpm_force = 0;
        a = DoHpm(dev, 1);
        if (a != OBTB_EV_ACT_NONE)
            return a;
    }
    return DoRing(dev); /* whatever arrived meanwhile */
}

/* ---- the worker ---- */
static VOID ObtbEvWorker(PVOID ctx)
{
    POBTB_DEVICE dev = (POBTB_DEVICE)ctx;
    struct obtb_evw *w = &dev->evw;
    enum obtb_ev_act act;
    PVOID objs[OBTB_EVW_NOBJ];
    PVOID which[OBTB_EVW_NOBJ];
    LARGE_INTEGER settle;
    ULONG n;
    NTSTATUS st;

    w->self = KeGetCurrentThread();
    LabOpen(dev);
    ObtbEl2Init(&dev->el2, dev->port);
    dev->hpm_force = FALSE;
    w->settle_seen = 0;
    ObtbReadHpm(dev);
    act = obtb_ev_start(&w->sm, dev->hpm_have, dev->hpm_word);
    LOG("TBV EV start port=%lu word=0x%08lx have=%d cable=%s -> %s", dev->port, dev->hpm_word, (int)dev->hpm_have, obtb_ev_cable_name(w->sm.cable),
        act == OBTB_EV_ACT_BRINGUP ? "bring-up" : "wait-cable");
    if (act == OBTB_EV_ACT_NONE)
        LOG("TBV WAIT %s port=%lu: no CIO partner (%s), no ACIO request, lines masked; hpm events %s", dev->irq.hpm_enabled ? "PASS" : "FAIL", dev->port,
            obtb_ev_cable_name(w->sm.cable), dev->irq.hpm_enabled ? "armed" : "NOT armed (no late cable on this port)");
    for (;;) {
        if (act == OBTB_EV_ACT_BRINGUP) {
            act = DoBringUp(dev);
            if (act == OBTB_EV_ACT_NONE && dev->up)
                act = DoRing(dev); /* what the arming left to do: frames received meanwhile, the second look for sinks */
            continue;
        }
        if (act == OBTB_EV_ACT_TEARDOWN) {
            act = DoTeardown(dev);
            continue;
        }
        if (act == OBTB_EV_ACT_USB_UP) {
            act = DoUsbUp(dev);
            continue;
        }
        if (act == OBTB_EV_ACT_USB_DOWN) {
            act = DoUsbDown(dev);
            continue;
        }
        ObtbLogFlush(dev);
        settle.QuadPart = 0;
        if (w->sm.st == OBTB_EV_USB_SETTLE) {
            settle.QuadPart = -SettleLeft(w);
            if (!settle.QuadPart) {
                act = obtb_ev_settled(&w->sm);
                continue;
            }
        }
        n = 0;
        objs[n] = &w->stop_ev;
        which[n++] = &w->stop_ev;
        objs[n] = &w->hpm_ev;
        which[n++] = &w->hpm_ev;
        if (dev->irq.nhi_en) {
            objs[n] = &dev->irq.rx_ev;
            which[n++] = &dev->irq.rx_ev;
        }
#ifdef OBTB_DPFWD
        if (dev->dpf.active) { /* the DP event line: forwarded port calls and link stage changes of FWD tunnels */
            objs[n] = &dev->dpf.ev;
            which[n++] = &dev->dpf.ev;
        }
#endif
        if (w->lab_ev) {
            objs[n] = w->lab_ev;
            which[n++] = w->lab_ev;
        }
        /* no timeout but the one-shot settle time: idle costs nothing */
        st = KeWaitForMultipleObjects(n, objs, WaitAny, Executive, KernelMode, FALSE, settle.QuadPart ? &settle : NULL, w->wb);
        if (st == STATUS_TIMEOUT)
            continue;
        if (st < STATUS_WAIT_0 || (ULONG)st >= (ULONG)STATUS_WAIT_0 + n) {
            LOG("ev: wait 0x%08x", st);
            break;
        }
        if (which[st - STATUS_WAIT_0] == &w->stop_ev)
            break;
        if (which[st - STATUS_WAIT_0] == &w->hpm_ev) {
            w->wake_hpm++;
            act = DoHpm(dev, 0);
        } else if (which[st - STATUS_WAIT_0] == &dev->irq.rx_ev) {
            w->wake_rx++;
            act = DoRing(dev);
#ifdef OBTB_DPFWD
        } else if (which[st - STATUS_WAIT_0] == &dev->dpf.ev) {
            w->wake_dp++;
            ObtbDpWork(dev);
            act = OBTB_EV_ACT_NONE;
#endif
        } else {
            act = DoLab(dev);
        }
        if (act == OBTB_EV_ACT_NONE && w->sm.st == OBTB_EV_BLOCKED) {
            act = obtb_ev_kick(&w->sm); /* a teardown that could not finish: any event retries it */
            LOG("ev: port=%lu teardown-blocked: retrying the teardown after an event (%u attempts blocked so far)", dev->port, w->sm.n_blocked);
        }
    }
    Stat(dev, "stop");
    if (w->atc_notify) {
        (void)IoUnregisterPlugPlayNotificationEx(w->atc_notify); /* waits for a callback in flight; none after this */
        w->atc_notify = NULL;
    }
    LabClose(dev);
    ObtbLogFlush(dev);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

BOOLEAN ObtbEvRunning(POBTB_DEVICE dev)
{
    return dev->evw.running;
}

VOID ObtbEvHpmSignal(POBTB_DEVICE dev)
{
    dev->evw.hpm_dpc++;
    KeSetEvent(&dev->evw.hpm_ev, IO_NO_INCREMENT, FALSE);
}

VOID ObtbEvStart(POBTB_DEVICE dev)
{
    struct obtb_evw *w = &dev->evw;
    OBJECT_ATTRIBUTES oa;
    HANDLE h;
    NTSTATUS st;

    if (w->running || w->stuck)
        return;
    if (!obtb_port_ok(dev->port)) {
        LOG("ev: no event loop: port-number=%lu refused", dev->port);
        ObtbLogFlush(dev);
        return;
    }
    KeInitializeEvent(&w->stop_ev, NotificationEvent, FALSE);
    KeInitializeEvent(&w->hpm_ev, SynchronizationEvent, FALSE);
    KeInitializeEvent(&w->atc_ev, SynchronizationEvent, FALSE);
    w->atc_notify = NULL;
    w->lab_hpm_force = 0;
    ObtbAcpiNotifyRegister(dev);
    w->self = NULL;
    w->wake_rx = w->wake_hpm = w->wake_lab = w->runs = w->events = w->rescans = w->labcmds = w->hpm_dpc = 0;
#ifdef OBTB_DPFWD
    w->wake_dp = 0;
#endif
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    w->running = TRUE; /* before the thread exists: the HPM DPC hands events to it from now on (the event stays set until the worker waits) */
    /* the I/O manager's variant: it keeps the driver image loaded until the thread ends, also when the stop gave up waiting for it */
    st = IoCreateSystemThread(WdfDriverWdmGetDriverObject(WdfGetDriver()), &h, THREAD_ALL_ACCESS, &oa, NULL, NULL, ObtbEvWorker, dev);
    if (NT_SUCCESS(st)) {
        st = ObReferenceObjectByHandle(h, SYNCHRONIZE, *PsThreadType, KernelMode, (PVOID *)&w->thread, NULL);
        ZwClose(h);
    }
    if (!NT_SUCCESS(st)) {
        w->running = FALSE;
        w->thread = NULL;
        ObtbAcpiNotifyUnregister(dev);
        LOG("ev: worker thread 0x%08x: no event loop", st);
        ObtbLogFlush(dev);
    }
}

VOID ObtbEvStop(POBTB_DEVICE dev)
{
    struct obtb_evw *w = &dev->evw;
    LARGE_INTEGER t;
    NTSTATUS st;

    if (!w->thread)
        return;
    KeSetEvent(&w->stop_ev, IO_NO_INCREMENT, FALSE);
    t.QuadPart = -10000ll * OBTB_EV_STOP_MS;
    st = KeWaitForSingleObject(w->thread, Executive, KernelMode, FALSE, &t);
    if (st != STATUS_SUCCESS) {
        w->stuck = TRUE; /* the thread still runs a step: the device is left as it is (D0Exit tears nothing down) */
        LOG("ev: the worker did not stop within %lu ms (st=0x%08x): nothing is torn down under it", OBTB_EV_STOP_MS, st);
        ObtbLogFlush(dev);
        return;
    }
    ObDereferenceObject(w->thread);
    w->thread = NULL;
    w->running = FALSE;
    w->self = NULL;
    dev->cmio.wait_rx = NULL;
}
#endif
