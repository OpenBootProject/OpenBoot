/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obbt: the static child PDO (hardware id OBBT\N1HCI, compatible id MS_BTHX_BTHMINI: the inbox bth.inf loads BthMini on it) and the five
 * BthX IOCTLs (design 10; Microsoft sample bluetooth/serialhcibus pdo.c / Fdo.c for the buffer rules).
 * The default queue is not power managed (BthMini asks version and capabilities before D0). WRITE_HCI and READ_HCI are validated here
 * and forwarded to manual queues of this PDO; the FDO's 1 ms timer (obbt_fdo.c) takes them from there: a write when its ring has room,
 * a read when the module has filled an element. Nothing here waits or completes a data request itself except on a bad buffer. */
#include "obbt.h"

#include <ntstrsafe.h>

EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL ObbtPdoIoctl;
EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL ObbtPdoInternalIoctl;

static u32 ObbtClamp32(size_t n)
{
    return n > 0xFFFFFFFFu ? 0xFFFFFFFFu : (u32)n;
}

static VOID ObbtPdoDispatch(WDFQUEUE queue, WDFREQUEST request, size_t outLen, size_t inLen, ULONG code)
{
    POBBT_PDO pdo = ObbtGetPdo(WdfIoQueueGetDevice(queue));
    POBBT_FDO f = pdo->fdo;
    WDFMEMORY mem;
    PVOID in = NULL, out = NULL;
    size_t inSize = 0, outSize = 0;
    ULONG_PTR info = 0;
    NTSTATUS st = STATUS_SUCCESS;

    if (inLen) {
        st = WdfRequestRetrieveInputMemory(request, &mem);
        if (!NT_SUCCESS(st))
            goto done;
        in = WdfMemoryGetBuffer(mem, &inSize);
    }
    if (outLen) {
        st = WdfRequestRetrieveOutputMemory(request, &mem);
        if (!NT_SUCCESS(st))
            goto done;
        out = WdfMemoryGetBuffer(mem, &outSize);
    }

    switch (code) {
    case IOCTL_BTHX_GET_VERSION:
        if (!out || outSize < sizeof(BTHX_VERSION)) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }
        RtlCopyMemory(out, &Microsoft_BTHX_DDI_Version, sizeof(BTHX_VERSION));
        info = sizeof(BTHX_VERSION);
        break;

    case IOCTL_BTHX_SET_VERSION:
        if (!in || inSize < sizeof(BTHX_VERSION)) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }
        st = ((PBTHX_VERSION)in)->Version == BTHX_DDI_VERSION_1 ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
        break;

    case IOCTL_BTHX_QUERY_CAPABILITIES: {
        PBTHX_CAPABILITIES caps = (PBTHX_CAPABILITIES)out;

        if (!out || outSize < sizeof(BTHX_CAPABILITIES)) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }
        RtlZeroMemory(caps, sizeof *caps);
        caps->MaxAclTransferInSize = OBBT_MAX_ACL_IN;
        /* BthMini starts a version-1 transport only with ScoSupportHCIBypass and exactly one SCO channel (BthMini.sys, the capability check after this IOCTL;
         * anything else is STATUS_DEVICE_CONFIGURATION_ERROR, bt10). Bypass: SCO audio never passes this driver's BthX queues; since v1.1.0 the module's
         * SCO rings are open and the HFP audio path reaches them through obbt's private interface (obbtscoif.h) and obbtaud. */
        caps->ScoSupport = ScoSupportHCIBypass;
        caps->MaxScoChannels = 1;
        caps->IsDeviceIdleCapable = FALSE;
        caps->IsDeviceWakeCapable = FALSE;
        info = sizeof(BTHX_CAPABILITIES);
        ObbtLog(f, "bthx capabilities asked (version handshake done)");
        break;
    }

    case IOCTL_BTHX_WRITE_HCI: {
        u8 type = 0;
        const u8 *data = NULL;
        u32 len = 0;
        enum obbt_ring_ix k;

        if (obbt_bthx_write(in, ObbtClamp32(inSize), ObbtClamp32(outSize), OBBT_MAX_ACL_IN, &type, &data, &len) != 0) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }
        if (f->failed) {
            st = STATUS_DEVICE_NOT_CONNECTED;
            break;
        }
        if (!f->ready) {
            st = STATUS_DEVICE_NOT_READY;
            break;
        }
        k = ObbtRouteWrite(f, type, data, len);
        if (len > obbt_rings[k].footer) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }
        ObbtGetReq(request)->arr = ObbtNowUs();
        st = WdfRequestForwardToIoQueue(request, f->pend[k]);
        if (NT_SUCCESS(st)) {
            /* into the ring now, not at the next tick. One at a time: a completion made in here may send the next write, which is then left to the tick. */
            if ((f->tune & OBBT_TUNE_PUMP) && InterlockedCompareExchange(&f->pumping, 1, 0) == 0) {
                ObbtPump(f);
                InterlockedExchange(&f->pumping, 0);
            }
            return;
        }
        break;
    }

    case IOCTL_BTHX_READ_HCI: {
        u8 type = 0;

        if (obbt_bthx_read(in, ObbtClamp32(inSize), ObbtClamp32(outSize), &type) != 0) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }
        if (f->failed) {
            st = STATUS_DEVICE_NOT_CONNECTED;
            break;
        }
        /* reads may be pended before D0 completes: the timer serves them once the radio is up */
        st = WdfRequestForwardToIoQueue(request, type == OBBT_PKT_EVT ? f->readEvt : f->readAcl);
        if (NT_SUCCESS(st)) {
            /* an element may wait in the ring for this read: with interrupts no tick comes soon to hand it over */
            if (f->ready && InterlockedCompareExchange(&f->pumping, 1, 0) == 0) {
                ObbtPump(f);
                InterlockedExchange(&f->pumping, 0);
            }
            return;
        }
        break;
    }

    default:
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }
done:
    WdfRequestCompleteWithInformation(request, st, NT_SUCCESS(st) ? info : 0);
}

VOID ObbtPdoIoctl(WDFQUEUE queue, WDFREQUEST request, size_t outLen, size_t inLen, ULONG code)
{
    ObbtPdoDispatch(queue, request, outLen, inLen, code);
}

VOID ObbtPdoInternalIoctl(WDFQUEUE queue, WDFREQUEST request, size_t outLen, size_t inLen, ULONG code)
{
    ObbtPdoDispatch(queue, request, outLen, inLen, code);
}

static NTSTATUS ObbtManualQueue(WDFDEVICE dev, WDFQUEUE *q)
{
    WDF_IO_QUEUE_CONFIG qc;

    WDF_IO_QUEUE_CONFIG_INIT(&qc, WdfIoQueueDispatchManual);
    qc.PowerManaged = WdfFalse;
    return WdfIoQueueCreate(dev, &qc, WDF_NO_OBJECT_ATTRIBUTES, q);
}

NTSTATUS ObbtCreatePdo(WDFDEVICE fdoDevice)
{
    PWDFDEVICE_INIT init;
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_DEVICE_PNP_CAPABILITIES pnpCaps;
    WDF_DEVICE_POWER_CAPABILITIES powerCaps;
    WDF_IO_QUEUE_CONFIG qc;
    WDFDEVICE child = NULL;
    WDFQUEUE queue;
    UNICODE_STRING hwId, compatId, instanceId, text, location;
    POBBT_FDO f = ObbtGetFdo(fdoDevice);
    POBBT_PDO pdo;
    NTSTATUS st;

    init = WdfPdoInitAllocate(fdoDevice);
    if (!init)
        return STATUS_INSUFFICIENT_RESOURCES;

    RtlInitUnicodeString(&hwId, OBBT_PDO_HARDWARE_ID);
    RtlInitUnicodeString(&compatId, OBBT_PDO_COMPATIBLE_ID);
    RtlInitUnicodeString(&instanceId, L"00");
    RtlInitUnicodeString(&text, L"OpenBoot Apple N1 Bluetooth HCI transport");
    RtlInitUnicodeString(&location, L"Apple N1 Bluetooth function");

    WdfDeviceInitSetDeviceType(init, FILE_DEVICE_BUS_EXTENDER);
    st = WdfPdoInitAssignDeviceID(init, &hwId);
    if (NT_SUCCESS(st))
        st = WdfPdoInitAddHardwareID(init, &hwId);
    if (NT_SUCCESS(st))
        st = WdfPdoInitAddCompatibleID(init, &compatId);
    if (NT_SUCCESS(st))
        st = WdfPdoInitAssignInstanceID(init, &instanceId);
    if (NT_SUCCESS(st))
        st = WdfPdoInitAddDeviceText(init, &text, &location, 0x409);
    if (!NT_SUCCESS(st)) {
        WdfDeviceInitFree(init);
        return st;
    }
    WdfPdoInitSetDefaultLocale(init, 0x409);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, OBBT_REQ);
    WdfDeviceInitSetRequestAttributes(init, &attr);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, OBBT_PDO);
    st = WdfDeviceCreate(&init, &attr, &child);
    if (!NT_SUCCESS(st)) {
        if (init)
            WdfDeviceInitFree(init);
        return st;
    }
    pdo = ObbtGetPdo(child);
    pdo->fdo = f;
    f->pdo = child;

    WDF_DEVICE_PNP_CAPABILITIES_INIT(&pnpCaps);
    pnpCaps.Removable = WdfFalse;
    pnpCaps.SurpriseRemovalOK = WdfTrue;
    pnpCaps.Address = 0;
    pnpCaps.UINumber = 0;
    WdfDeviceSetPnpCapabilities(child, &pnpCaps);

    WDF_DEVICE_POWER_CAPABILITIES_INIT(&powerCaps);
    powerCaps.DeviceD1 = WdfFalse;
    powerCaps.DeviceD2 = WdfFalse;
    powerCaps.WakeFromD0 = WdfFalse;
    powerCaps.WakeFromD1 = WdfFalse;
    powerCaps.WakeFromD2 = WdfFalse;
    powerCaps.WakeFromD3 = WdfFalse;
    powerCaps.DeviceState[PowerSystemWorking] = PowerDeviceD0;
    powerCaps.DeviceState[PowerSystemSleeping1] = PowerDeviceD3;
    powerCaps.DeviceState[PowerSystemSleeping2] = PowerDeviceD3;
    powerCaps.DeviceState[PowerSystemSleeping3] = PowerDeviceD3;
    powerCaps.DeviceState[PowerSystemHibernate] = PowerDeviceD3;
    powerCaps.DeviceState[PowerSystemShutdown] = PowerDeviceD3;
    WdfDeviceSetPowerCapabilities(child, &powerCaps);

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qc, WdfIoQueueDispatchParallel);
    qc.PowerManaged = WdfFalse;
    qc.EvtIoDeviceControl = ObbtPdoIoctl;
    qc.EvtIoInternalDeviceControl = ObbtPdoInternalIoctl;
    st = WdfIoQueueCreate(child, &qc, WDF_NO_OBJECT_ATTRIBUTES, &queue);
    if (NT_SUCCESS(st))
        st = ObbtManualQueue(child, &f->readEvt);
    if (NT_SUCCESS(st))
        st = ObbtManualQueue(child, &f->readAcl);
    if (NT_SUCCESS(st))
        st = ObbtManualQueue(child, &f->pend[OBBT_HCI_TX]);
    if (NT_SUCCESS(st))
        st = ObbtManualQueue(child, &f->pend[OBBT_ACL_TX]);
    if (NT_SUCCESS(st))
        st = ObbtManualQueue(child, &f->pend[OBBT_LE_TX]);
    if (!NT_SUCCESS(st))
        return st;

    return WdfFdoAddStaticChild(fdoDevice, child);
}
