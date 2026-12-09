/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb: one device per ACIO NHI (architecture B, doc 21). SKELETON. It maps the nine memory rows of the SSDT node, counts the 30
 * interrupt lines, builds the tbcore ops table and publishes OBTB_IF (every call answers STATUS_NOT_IMPLEMENTED). The ACIO
 * state machine, the RTKit client, the rings and the connection manager (libobcm) are linked into the image but not driven:
 * D0Entry touches no register. Build switch OBTB_HW_PROBE (default off) makes D0Entry do one read-only register read and log it.
 * Build switch OBTB_BRINGUP (default off) makes D0Entry run the hardware-proven ACIO bring-up up to the router-0 read
 * (obtb_bringup.c) and D0Exit tear it down; not run on hardware under Windows. */
#include "obtb_drv.h"

#include "cable_word.h"
#include "obtb_dsd.h"

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD EvtObtbDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE EvtObtbPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE EvtObtbReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY EvtObtbD0Entry;
EVT_WDF_DEVICE_D0_EXIT EvtObtbD0Exit;
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED EvtObtbD0PostIrq;
EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED EvtObtbD0PreIrqOff;
EVT_WDF_OBJECT_CONTEXT_CLEANUP EvtObtbCleanup;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL EvtObtbIoctl;

#define OBTB_RC_FW_STATE_PA 0x2A9AC00A8ull /* acio1 firmware state word (H4b: 0x01000000 when the M3 is ready); port 2 only */

static NTSTATUS ObtForceTeardown(PVOID ctx)
{
    UNREFERENCED_PARAMETER(ctx);
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS ObtQueryDpIn(PVOID ctx, ULONG adapter, ULONG *m, ULONG *k)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(adapter);
    UNREFERENCED_PARAMETER(m);
    UNREFERENCED_PARAMETER(k);
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS ObtDpAllocBw(PVOID ctx, ULONG adapter, ULONG mbps)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(adapter);
    UNREFERENCED_PARAMETER(mbps);
    return STATUS_NOT_IMPLEMENTED;
}

VOID EvtObtbIoctl(WDFQUEUE queue, WDFREQUEST request, size_t outLen, size_t inLen, ULONG code)
{
    POBTB_DEVICE dev = ObtGetDevice(WdfIoQueueGetDevice(queue));
    POBTB_IF out;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(inLen);
    if (code != IOCTL_OBTB_GET_IF || WdfRequestGetRequestorMode(request) != KernelMode) {
        WdfRequestComplete(request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }
    st = WdfRequestRetrieveOutputBuffer(request, sizeof(OBTB_IF), (PVOID *)&out, NULL);
    if (!NT_SUCCESS(st) || outLen < sizeof(OBTB_IF)) {
        WdfRequestComplete(request, NT_SUCCESS(st) ? STATUS_BUFFER_TOO_SMALL : st);
        return;
    }
    *out = dev->itf;
    WdfRequestCompleteWithInformation(request, STATUS_SUCCESS, sizeof(OBTB_IF));
}

NTSTATUS EvtObtbPrepareHardware(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
    POBTB_DEVICE dev = ObtGetDevice(device);
    ULONG n = WdfCmResourceListGetCount(translated);
    ULONG row = 0;
    BOOLEAN nirq_ok;

    if (!NT_SUCCESS(ObtbWaitTeardown(dev)))
        return STATUS_DEVICE_BUSY; /* the previous instance's teardown is not finished: never start on top of its state */
    dev->nirq = 0;
    for (ULONG i = 0; i < n; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(translated, i);
        if (d->Type == CmResourceTypeInterrupt) {
            dev->nirq++;
            continue;
        }
        if (d->Type != CmResourceTypeMemory)
            continue;
        if (row == OBTB_ROW_COUNT)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        dev->map[row].pa = (ULONGLONG)d->u.Memory.Start.QuadPart;
        dev->map[row].len = d->u.Memory.Length;
        dev->map[row].va = MmMapIoSpaceEx(d->u.Memory.Start, d->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
        if (!dev->map[row].va)
            return STATUS_INSUFFICIENT_RESOURCES;
        row++;
    }
    OBTB_DLOG(dev, "prepare rows=%lu (want %d) irq=%lu (want %d)", row, OBTB_ROW_COUNT, dev->nirq, OBTB_NIRQ);
#ifdef OBTB_DPFWD
    nirq_ok = dev->nirq == OBTB_NIRQ || dev->nirq == OBTB_NIRQ_DP; /* 31: the W2 firmware (no DP line); 32: OPENBOOT_ACPI_TB_DP */
    if (dev->nirq == OBTB_NIRQ)
        OBTB_DLOG(dev, "dp: no DP line (irq=%lu), forwarding off", dev->nirq);
#else
    nirq_ok = dev->nirq == OBTB_NIRQ;
#endif
    if (nirq_ok) {
        NTSTATUS ist = ObtbIrqPrepare(dev, device, raw, translated);

        OBTB_DLOG(dev, "irq: rx0 + hpm interrupt objects 0x%08x", ist);
        if (!NT_SUCCESS(ist))
            return ist;
    }
#ifdef OBTB_BRINGUP
    {
        PUCHAR dsd = ExAllocatePool2(POOL_FLAG_NON_PAGED, 0x4000, 'btbO');
        ULONG got = dsd ? ObtbEvalDsd(dev, dsd, 0x4000) : 0;
        uint64_t port = 0;

        if (got && obtb_dsd_int(dsd, got, "port-number", &port) == 0)
            dev->port = (ULONG)port;
        if (dsd) {
            ObtbIrqDsd(dev, dsd, got);
#ifdef OBTB_DPFWD
            ObtbDpfDsd(dev, dsd, got);
#endif
            ExFreePoolWithTag(dsd, 'btbO');
        }
        OBTB_DLOG(dev, "_DSD %lu bytes, port-number=%lu", got, dev->port);
        if (obtb_port_ok(dev->port))
            ObtbStaleRelease(dev); /* state an earlier instance left at EL2 */
        ObtbLogFlush(dev);
    }
#endif
    return ((row == OBTB_ROW_COUNT || row == OBTB_ROW_P0) && nirq_ok) ? STATUS_SUCCESS : STATUS_DEVICE_CONFIGURATION_ERROR;
}

NTSTATUS EvtObtbReleaseHardware(WDFDEVICE device, WDFCMRESLIST translated)
{
    POBTB_DEVICE dev = ObtGetDevice(device);

    UNREFERENCED_PARAMETER(translated);
    if (ObtbHoldMaps(dev))
        return STATUS_SUCCESS; /* the deferred teardown unmaps them when it is done */
    ObtbUnmapRows(dev);
    return STATUS_SUCCESS;
}

NTSTATUS EvtObtbD0Entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
    POBTB_DEVICE dev = ObtGetDevice(device);
    struct cable_state none = {0};

    UNREFERENCED_PARAMETER(previous);
    /* tbcore is linked: no cable must give the zero cable word (macOS writes 0 on unplug). */
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "obtb: d0 cable_word(no cable)=%08x (want 0), no hardware sequence\n",
               (unsigned)cable_word_build(&none, 0));
#ifdef OBTB_HW_PROBE
    dev->oob = FALSE;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "obtb: probe fw_state=%08x oob=%d (read only)\n",
               (unsigned)dev->ops.read32(dev, OBTB_RC_FW_STATE_PA), (int)dev->oob);
#endif
#if defined(OBTB_BRINGUP) && defined(OBTB_EVENTS)
    dev->up = FALSE; /* the event loop's worker brings the port up after the interrupts are connected (ObtbEvStart), when a CIO cable is reported */
    dev->irq.live = FALSE;
    return STATUS_SUCCESS;
#elif defined(OBTB_BRINGUP)
    dev->up = NT_SUCCESS(ObtbBringUp(dev)); /* a failed bring-up is logged and torn down; the device stays started so its log and interface remain */
    dev->irq.live = dev->up; /* before the interrupts are connected: the RX0 ISR may read the NHI from the first delivery on (ring 0 is up, ACIO on) */
    return STATUS_SUCCESS;
#else
    UNREFERENCED_PARAMETER(dev);
    return STATUS_SUCCESS;
#endif
}

/* the interrupts are connected and enabled: HPM ENABLE and the RX0 probe (obtb_irq.c) */
NTSTATUS EvtObtbD0PostIrq(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
    UNREFERENCED_PARAMETER(previous);
#ifdef OBTB_BRINGUP
    ObtbIrqStart(ObtGetDevice(device));
#ifdef OBTB_EVENTS
    ObtbEvStart(ObtGetDevice(device));
#endif
#else
    UNREFERENCED_PARAMETER(device);
#endif
    return STATUS_SUCCESS;
}

/* before the interrupts go: the NHI is no longer read by the ISR, HPM DISABLE (the teardown in D0Exit turns ACIO off after this) */
NTSTATUS EvtObtbD0PreIrqOff(WDFDEVICE device, WDF_POWER_DEVICE_STATE target)
{
    UNREFERENCED_PARAMETER(target);
#ifdef OBTB_BRINGUP
#ifdef OBTB_EVENTS
    ObtbEvStop(ObtGetDevice(device)); /* the worker is joined first: nothing touches ring 0 or EL2 from it afterwards */
#ifdef OBTB_DPFWD
    if (!ObtGetDevice(device)->evw.stuck)
        ObtbDpFwdStop(ObtGetDevice(device)); /* forwarded tunnels down while the DP line is still connected: the DCP's Deactivate is served here */
#endif
#endif
    ObtbIrqStop(ObtGetDevice(device));
#else
    UNREFERENCED_PARAMETER(device);
#endif
    return STATUS_SUCCESS;
}

NTSTATUS EvtObtbD0Exit(WDFDEVICE device, WDF_POWER_DEVICE_STATE target)
{
    UNREFERENCED_PARAMETER(target);
#ifdef OBTB_EVENTS
    if (ObtGetDevice(device)->evw.stuck)
        return STATUS_SUCCESS; /* the worker did not stop within its ceiling: nothing is torn down under it (contained; ObtbEvStop logged it) */
#endif
#ifdef OBTB_BRINGUP
    ObtbBringDown(ObtGetDevice(device), TRUE);
#else
    UNREFERENCED_PARAMETER(device);
#endif
    return STATUS_SUCCESS;
}

VOID EvtObtbCleanup(WDFOBJECT device)
{
    ObtbDeviceGone(ObtGetDevice((WDFDEVICE)device));
}

NTSTATUS EvtObtbDeviceAdd(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_IO_QUEUE_CONFIG qc;
    WDF_DEVICE_STATE ds;
    WDFDEVICE device;
    POBTB_DEVICE dev;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(driver);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = EvtObtbPrepareHardware;
    pnp.EvtDeviceReleaseHardware = EvtObtbReleaseHardware;
    pnp.EvtDeviceD0Entry = EvtObtbD0Entry;
    pnp.EvtDeviceD0Exit = EvtObtbD0Exit;
    pnp.EvtDeviceD0EntryPostInterruptsEnabled = EvtObtbD0PostIrq;
    pnp.EvtDeviceD0ExitPreInterruptsDisabled = EvtObtbD0PreIrqOff;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);
    dev = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(OBTB_DEVICE), 'btbO');
    if (!dev)
        return STATUS_INSUFFICIENT_RESOURCES;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, OBTB_CTX);
    attr.EvtCleanupCallback = EvtObtbCleanup;
    st = WdfDeviceCreate(&init, &attr, &device);
    if (!NT_SUCCESS(st)) {
        ExFreePoolWithTag(dev, 'btbO');
        return st;
    }
    ObtCtx(device)->dev = dev;
    dev->wdf = device;
    KeInitializeEvent(&dev->evw.eject_ev, SynchronizationEvent, FALSE); /* the ACPI eject notification of this node (ObtbAcpiNotifyRegister) signals it */
    dev->pdo = WdfDeviceWdmGetPhysicalDevice(device);
    ObReferenceObject(dev->pdo);
    dev->wdf_alive = TRUE;
    /* ACPI.sys reports PNP_DEVICE_NOT_DISABLEABLE for a device without _DIS (our SSDT has none; the same seen on GPU0, 2026-11-28),
     * so `pnputil /disable-device` answered "Cannot disable critical system device" (tb5-p2a-own-1). The device stops cleanly (D0Exit
     * releases the port at EL2, ReleaseHardware unmaps), so the FDO clears the bit: KMDF applies WdfFalse to the lower stack's answer
     * of IRP_MN_QUERY_PNP_DEVICE_STATE. Nothing else of the device state changes. */
    WDF_DEVICE_STATE_INIT(&ds);
    ds.NotDisableable = WdfFalse;
    WdfDeviceSetDeviceState(device, &ds);
#ifdef OBTB_BRINGUP
    KeInitializeSpinLock(&dev->log_lock);
    oblog_init(&dev->log);
#endif
    ObtbOpsInit(dev);
    dev->itf.version = OBTB_IF_VERSION;
    dev->itf.ctx = dev;
    dev->itf.force_teardown = ObtForceTeardown;
    dev->itf.query_dp_in = ObtQueryDpIn;
    dev->itf.dp_alloc_bw = ObtDpAllocBw;

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qc, WdfIoQueueDispatchParallel);
    qc.EvtIoDeviceControl = EvtObtbIoctl;
    st = WdfIoQueueCreate(device, &qc, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(st))
        return st;
    return WdfDeviceCreateDeviceInterface(device, &GUID_OBTB_IF, NULL);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driverObject, PUNICODE_STRING registryPath)
{
    WDF_DRIVER_CONFIG config;

    WDFDRIVER drv;
    NTSTATUS st;

    WDF_DRIVER_CONFIG_INIT(&config, EvtObtbDeviceAdd);
    st = WdfDriverCreate(driverObject, registryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, &drv);
    if (!NT_SUCCESS(st))
        return st;
    return ObtbDeferGlobalInit(drv);
}
