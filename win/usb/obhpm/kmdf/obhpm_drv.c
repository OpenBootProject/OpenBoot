/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obhpm: Type-C connector model of ports 2 and 3 (architecture B, doc 21). SKELETON: it publishes OBHPM_IF with an all-zero cable
 * state ("nothing connected") and touches no hardware. The source of events is the EL2 queue (E2, doc 21 section 3.1); until that
 * channel exists there is nothing to read, so plug_count stays 0. Port 1 (the debug link) is never described to this driver. */
#include <ntddk.h>
#include <wdf.h>

#include "obhpm_if.h"

typedef struct _OBHPM_DEVICE {
    struct obhpm_cable_state cable;
    OBHPM_IF itf;
} OBHPM_DEVICE, *POBHPM_DEVICE;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(OBHPM_DEVICE, ObhGetDevice)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD EvtObhpmDeviceAdd;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL EvtObhpmIoctl;

static NTSTATUS ObhGetState(PVOID ctx, struct obhpm_cable_state *out)
{
    POBHPM_DEVICE dev = (POBHPM_DEVICE)ctx;

    if (!out)
        return STATUS_INVALID_PARAMETER;
    *out = dev->cable; /* a torn read is harmless: consumers compare plug_count and re-read */
    return STATUS_SUCCESS;
}

VOID EvtObhpmIoctl(WDFQUEUE queue, WDFREQUEST request, size_t outLen, size_t inLen, ULONG code)
{
    POBHPM_DEVICE dev = ObhGetDevice(WdfIoQueueGetDevice(queue));
    POBHPM_IF out;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(inLen);
    if (code != IOCTL_OBHPM_GET_IF || WdfRequestGetRequestorMode(request) != KernelMode) {
        WdfRequestComplete(request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }
    st = WdfRequestRetrieveOutputBuffer(request, sizeof(OBHPM_IF), (PVOID *)&out, NULL);
    if (!NT_SUCCESS(st) || outLen < sizeof(OBHPM_IF)) {
        WdfRequestComplete(request, NT_SUCCESS(st) ? STATUS_BUFFER_TOO_SMALL : st);
        return;
    }
    *out = dev->itf;
    WdfRequestCompleteWithInformation(request, STATUS_SUCCESS, sizeof(OBHPM_IF));
}

NTSTATUS EvtObhpmDeviceAdd(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_IO_QUEUE_CONFIG qc;
    WDFDEVICE device;
    POBHPM_DEVICE dev;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(driver);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, OBHPM_DEVICE);
    st = WdfDeviceCreate(&init, &attr, &device);
    if (!NT_SUCCESS(st))
        return st;
    dev = ObhGetDevice(device);
    dev->itf.version = OBHPM_IF_VERSION;
    dev->itf.ctx = dev;
    dev->itf.get_state = ObhGetState;

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qc, WdfIoQueueDispatchParallel);
    qc.EvtIoDeviceControl = EvtObhpmIoctl;
    st = WdfIoQueueCreate(device, &qc, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(st))
        return st;
    st = WdfDeviceCreateDeviceInterface(device, &GUID_OBHPM_IF, NULL);
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "obhpm: add st=%08x (skeleton, no hardware)\n", (unsigned)st);
    return st;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driverObject, PUNICODE_STRING registryPath)
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, EvtObhpmDeviceAdd);
    return WdfDriverCreate(driverObject, registryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
