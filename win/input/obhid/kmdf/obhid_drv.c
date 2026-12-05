// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "obhid_kmdf.h"

static uint32_t IoRd32(void *ctx, unsigned win, uint32_t off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(((POBHID_DEVICE)ctx)->va[win] + off));
}

static void IoWr32(void *ctx, unsigned win, uint32_t off, uint32_t v)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(((POBHID_DEVICE)ctx)->va[win] + off), v);
}

static uint64_t IoRd64(void *ctx, unsigned win, uint32_t off)
{
    return READ_REGISTER_ULONG64((volatile ULONG64 *)(((POBHID_DEVICE)ctx)->va[win] + off));
}

static void IoWr64(void *ctx, unsigned win, uint32_t off, uint64_t v)
{
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(((POBHID_DEVICE)ctx)->va[win] + off), v);
}

static ULONG ReadCollections(VOID)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"Collections");
    WDFKEY key;
    ULONG value = OBHID_COL_KBD;

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        if (!NT_SUCCESS(WdfRegistryQueryULong(key, &name, &value))) {
            value = OBHID_COL_KBD;
        }
        WdfRegistryClose(key);
    }
    return value;
}

/* Parameters\FnMode (REG_DWORD): 0 = media keys first, 1 = F-keys first. Absent or any other value -> 1 (R-d3, maintainer decision O4 pending). */
static UCHAR ReadFnMode(VOID)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"FnMode");
    WDFKEY key;
    ULONG value = OBHID_FN_MODE_FKEYS;

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        if (!NT_SUCCESS(WdfRegistryQueryULong(key, &name, &value)) ||
            (value != OBHID_FN_MODE_MEDIA && value != OBHID_FN_MODE_FKEYS)) {
            value = OBHID_FN_MODE_FKEYS;
        }
        WdfRegistryClose(key);
    }
    return (UCHAR)value;
}

static VOID UnmapWindows(POBHID_DEVICE Dev)
{
    for (ULONG i = 0; i < 2; i++) {
        if (Dev->va[i] != NULL) {
            MmUnmapIoSpace((PVOID)Dev->va[i], i == OBHID_WIN_MBOX ? OBHID_MBOX_MIN_SIZE : OBHID_DC_MIN_SIZE);
            Dev->va[i] = NULL;
        }
    }
}

/* Exactly two memory resources in record order: the mailbox window, then the DockChannel window. */
static NTSTATUS MapWindows(POBHID_DEVICE Dev, WDFCMRESLIST Translated)
{
    ULONG found = 0;
    ULONG count = WdfCmResourceListGetCount(Translated);

    for (ULONG i = 0; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(Translated, i);
        if (r->Type != CmResourceTypeMemory) {
            continue;
        }
        if (found == 2) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        SIZE_T need = found == OBHID_WIN_MBOX ? OBHID_MBOX_MIN_SIZE : OBHID_DC_MIN_SIZE;
        if (r->u.Memory.Length < need) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        Dev->va[found] = MmMapIoSpaceEx(r->u.Memory.Start, need, PAGE_READWRITE | PAGE_NOCACHE);
        if (Dev->va[found] == NULL) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        found++;
    }
    return found == 2 ? STATUS_SUCCESS : STATUS_DEVICE_CONFIGURATION_ERROR;
}

#ifdef OBHID_TEST_INPUT
/* Debug-build test input and diagnostics page (docs/obhid-debug.md sections 1-3). */
enum { OBHID_DBG_OFF, OBHID_DBG_REGISTERED, OBHID_DBG_ASKING };
#define OBHID_DBG_RETRY_POLLS 250       /* one registration attempt per second */
#define OBHID_DBG_FREE_DELAY_MS 20      /* a monitor command that read the page address finishes inside this */
#define OBHID_DBG_NOT_ATTACHED (-4)

static VOID obhid_dbg_try(POBHID_DEVICE Dev)
{
    ULONG64 pa = (ULONG64)MmGetPhysicalAddress(Dev->dbg_page).QuadPart;
    LONG64 rc = ObhidHvc(EL2_HVC_FID_OBHID_TEST, pa, sizeof(*Dev->dbg_page), OBHID_DBG_VERSION, NULL);

    if (rc == 0) {
        Dev->dbg_state = OBHID_DBG_REGISTERED;
    } else if (rc == OBHID_DBG_NOT_ATTACHED) {
        Dev->dbg_state = OBHID_DBG_ASKING;
        Dev->dbg_wait = OBHID_DBG_RETRY_POLLS;
    } else {
        Dev->dbg_state = OBHID_DBG_OFF;     /* release EL2 (-1) or a refused page (-2): stop asking */
    }
}

/* PrepareHardware, after the claim: the start block is written once, then the page is offered to EL2. */
static VOID obhid_dbg_start(POBHID_DEVICE Dev)
{
    PHYSICAL_ADDRESS highest = { .QuadPart = -1 };
    struct obhid_dbg_page *pg;

    if (Dev->dbg_page != NULL) {
        return;
    }
    pg = MmAllocateContiguousMemory(sizeof(*pg), highest);
    if (pg == NULL) {
        return;
    }
    RtlZeroMemory(pg, sizeof(*pg));
    pg->magic = OBHID_DBG_MAGIC;
    pg->version = OBHID_DBG_VERSION;
    pg->slots = OBHID_DBG_SLOTS;
    pg->tslots = OBHID_DBG_TSLOTS;
    pg->rec_flags = Dev->core.diag.rec_flags;
    pg->collections = Dev->collections;
    pg->claim_rc = (int32_t)Dev->core.diag.claim_rc;
    pg->start_status = Dev->core.diag.start_status;
    KeMemoryBarrier();
    pg->start_valid = 1;

    Dev->dbg_page = pg;
    obhid_inject_init(&Dev->inj, &Dev->core);
    obhid_probe_init(&Dev->probe);      /* before the first D0Entry (PrepareHardware precedes it) */
    obhid_dbg_try(Dev);
}

/* Every poll, under the core lock: drain the test events, then publish the counters inside the seqlock. */
static VOID obhid_dbg_poll(POBHID_DEVICE Dev)
{
    struct obhid_dbg_page *pg = Dev->dbg_page;
    const struct obhid_diag *d = &Dev->core.diag;
    uint32_t seq;

    if (Dev->dbg_state == OBHID_DBG_ASKING) {
        if (--Dev->dbg_wait == 0) {
            obhid_dbg_try(Dev);
        }
        return;
    }
    if (Dev->dbg_state != OBHID_DBG_REGISTERED) {
        return;
    }
    obhid_inject_drain(&Dev->inj, pg, (uint32_t)(KeQueryInterruptTime() / 10000));

    seq = pg->diag_seq;
    pg->diag_seq = seq + 1;
    KeMemoryBarrier();
    pg->mbox_rx = d->mbox_rx;
    pg->rx_frames = d->rx_frames;
    pg->rx_desync = d->rx_desync;
    pg->received = d->rep_kbd + d->rep_touch + d->rep_other;
    pg->submitted = d->submitted;
    pg->dropped = d->dropped;
    pg->last_error = d->last_error;
    pg->inj_events = d->inj_events;
    pg->inj_touch = d->inj_touch;
    pg->inj_bad = Dev->inj.inj_bad;
    RtlCopyMemory(pg->diag, d, sizeof(pg->diag));       /* struct obhid_diag whole, field order (page.h sizes it from the struct) */
    RtlCopyMemory(&pg->probe, &Dev->probe, sizeof(pg->probe));
    KeMemoryBarrier();
    pg->diag_seq = seq + 2;
}

/* ReleaseHardware (PASSIVE_LEVEL, timer stopped): withdraw the page, give a running monitor write time, free. */
static VOID obhid_dbg_stop(POBHID_DEVICE Dev)
{
    LARGE_INTEGER delay;

    if (Dev->dbg_page == NULL) {
        return;
    }
    Dev->dbg_page->magic = 0;
    KeMemoryBarrier();
    ObhidHvc(EL2_HVC_FID_OBHID_TEST, 0, 0, 0, NULL);
    delay.QuadPart = -10000LL * OBHID_DBG_FREE_DELAY_MS;
    KeDelayExecutionThread(KernelMode, FALSE, &delay);
    MmFreeContiguousMemory(Dev->dbg_page);
    Dev->dbg_page = NULL;
    Dev->dbg_state = OBHID_DBG_OFF;
}
#endif

static NTSTATUS PrepareDevice(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    POBHID_DEVICE dev = ObhidGetDevice(Device);
    struct obhid_io io = { dev, IoRd32, IoWr32, IoRd64, IoWr64 };
    ULONG64 flags = 0;
    NTSTATUS status;
    LONG64 rc;

    UNREFERENCED_PARAMETER(Raw);

    dev->collections = ReadCollections();
    obhid_core_init(&dev->core, &io, dev->collections, 0);
    obhid_fn_init(&dev->core.fn, ReadFnMode(), (dev->collections & OBHID_COL_CONSUMER) != 0);
    dev->desc_len = obhid_desc_build(dev->collections, dev->desc, sizeof(dev->desc));
    if (dev->desc_len == 0) {
        dev->core.diag.last_error = (uint32_t)STATUS_BUFFER_TOO_SMALL;
        return STATUS_BUFFER_TOO_SMALL;
    }

    status = MapWindows(dev, Translated);
    if (!NT_SUCCESS(status)) {
        dev->core.diag.start_status = status == STATUS_INSUFFICIENT_RESOURCES ? OBHID_START_MAP_FAILED : OBHID_START_NO_RECORD;
        dev->core.diag.last_error = (uint32_t)status;
        UnmapWindows(dev);
        return status;
    }

    rc = ObhidHvc(EL2_HVC_FID_OBHID_CLAIM, 0, 0, 0, &flags);
    dev->core.diag.claim_rc = (uint32_t)rc;
    if (rc != 0) {
        dev->core.diag.start_status = OBHID_START_CLAIM_FAILED;
        dev->core.diag.last_error = (uint32_t)STATUS_DEVICE_BUSY;
        UnmapWindows(dev);
        return STATUS_DEVICE_BUSY;
    }
    dev->core.diag.rec_flags = (uint32_t)flags;
    dev->core.diag.start_status = OBHID_START_OK;
    return STATUS_SUCCESS;
}

/* The page is offered whatever the start status, so the monitor read tells "started and failed" from "never started". */
NTSTATUS ObhidEvtPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    NTSTATUS status = PrepareDevice(Device, Raw, Translated);

#ifdef OBHID_TEST_INPUT
    obhid_dbg_start(ObhidGetDevice(Device));
#endif
    return status;
}

NTSTATUS ObhidEvtReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    POBHID_DEVICE dev = ObhidGetDevice(Device);

    UNREFERENCED_PARAMETER(Translated);
#ifdef OBHID_TEST_INPUT
    obhid_dbg_stop(dev);
#endif
    UnmapWindows(dev);
    return STATUS_SUCCESS;
}

/* Every D0 entry (D§14 A1), whatever the previous state: drop a partial frame and release whatever the guest may still
 * think is held (obhid_core_resume queues the all-up reports; it sends nothing to the device), then poll again. */
NTSTATUS ObhidEvtD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    POBHID_DEVICE dev = ObhidGetDevice(Device);

    UNREFERENCED_PARAMETER(PreviousState);
    WdfSpinLockAcquire(dev->lock);
#ifdef OBHID_TEST_INPUT
    obhid_probe_d0_entry(&dev->probe, (uint32_t)PreviousState);
#endif
    obhid_core_resume(&dev->core);
    WdfSpinLockRelease(dev->lock);
    WdfTimerStart(dev->timer, WDF_REL_TIMEOUT_IN_MS(OBHID_POLL_MS));
    ObhidDeliverReports(dev);
    return STATUS_SUCCESS;
}

NTSTATUS ObhidEvtD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    POBHID_DEVICE dev = ObhidGetDevice(Device);

    UNREFERENCED_PARAMETER(TargetState);
#ifdef OBHID_TEST_INPUT
    WdfSpinLockAcquire(dev->lock);
    obhid_probe_d0_exit(&dev->probe, (uint32_t)TargetState);
    WdfSpinLockRelease(dev->lock);
#endif
    WdfTimerStop(dev->timer, TRUE);
    return STATUS_SUCCESS;
}

VOID ObhidEvtTimer(WDFTIMER Timer)
{
    POBHID_DEVICE dev = ObhidGetDevice(WdfTimerGetParentObject(Timer));

    WdfSpinLockAcquire(dev->lock);
    obhid_core_poll(&dev->core);
#ifdef OBHID_TEST_INPUT
    obhid_dbg_poll(dev);
#endif
    WdfSpinLockRelease(dev->lock);
    ObhidDeliverReports(dev);
}

NTSTATUS ObhidEvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDF_TIMER_CONFIG timerConfig;
    WDFDEVICE device;
    POBHID_DEVICE dev;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WdfFdoInitSetFilter(DeviceInit);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = ObhidEvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = ObhidEvtReleaseHardware;
    pnp.EvtDeviceD0Entry = ObhidEvtD0Entry;
    pnp.EvtDeviceD0Exit = ObhidEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, OBHID_DEVICE);
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    dev = ObhidGetDevice(device);

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    status = WdfSpinLockCreate(&attrs, &dev->lock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* No queue is power-managed (D§14 A3): the HID requests are answered from the core, no handler touches MMIO, so
     * they must be dispatched in every power state and never be held back by the framework while D0Entry runs. */
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchParallel);
    queueConfig.PowerManaged = WdfFalse;
    queueConfig.EvtIoInternalDeviceControl = ObhidEvtIoInternalDeviceControl;
    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    WDF_IO_QUEUE_CONFIG_INIT(&queueConfig, WdfIoQueueDispatchManual);
    queueConfig.PowerManaged = WdfFalse;
    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, &dev->read_queue);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    WDF_IO_QUEUE_CONFIG_INIT(&queueConfig, WdfIoQueueDispatchManual);
    queueConfig.PowerManaged = WdfFalse;
    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, &dev->reset_queue);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_TIMER_CONFIG_INIT_PERIODIC(&timerConfig, ObhidEvtTimer, OBHID_POLL_MS);
    timerConfig.UseHighResolutionTimer = TRUE;
    timerConfig.AutomaticSerialization = FALSE;
    return WdfTimerCreate(&timerConfig, &attrs, &dev->timer);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, ObhidEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
