/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obusbc: plain KMDF function driver for the OBUC000<port> ACPI node. D0Entry replugs the port through the core (teardown, then
 * bring-up); there is no power control, so D0Exit has no callback. Resource and _DSM contract: ACPI node of the USB passthrough
 * plan, (memory windows in the order DWC3, CONFIG, PIPE, PHY; _DSM fn 1 returns 16-byte tunable records). */
#include "obusbc_drv.h"

#include <acpiioct.h>

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD EvtObusbcDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE EvtObusbcPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE EvtObusbcReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY EvtObusbcD0Entry;

#define OBC_TUNABLE_DSM_FN 1u
#define OBC_DSM_ARGS_SIZE 60u /* header 16, UUID buffer 20, revision 8, function 8, empty package 8 */
C_ASSERT(FIELD_OFFSET(ACPI_EVAL_INPUT_BUFFER_COMPLEX, Argument) + 20 + 8 + 8 + 8 == OBC_DSM_ARGS_SIZE);

/* 7c6e0f7a-0b3e-4c0f-9f43-0b0b5d9c0b01 in ACPI buffer byte order */
static const UCHAR ObcDsmUuid[16] = {0x7a, 0x0f, 0x6e, 0x7c, 0x3e, 0x0b, 0x0f, 0x4c, 0x9f, 0x43, 0x0b, 0x0b, 0x5d, 0x9c, 0x0b, 0x01};

/* The only register access of the driver. An access outside the window is dropped and remembered, never forwarded. */
static volatile ULONG *ObcReg(POBUSBC_DEVICE dev, enum obusbc_win w, u32 off)
{
    struct obusbc_map *m = &dev->map[w];
    if (!m->va || off < m->bias || off - m->bias + sizeof(ULONG) > m->len) {
        dev->oob = TRUE;
        return NULL;
    }
    return (volatile ULONG *)(m->va + (off - m->bias));
}

static u32 ObcRd32(void *ctx, enum obusbc_win w, u32 off)
{
    volatile ULONG *r = ObcReg(ctx, w, off);
    return r ? READ_REGISTER_ULONG((PULONG)r) : 0;
}

static void ObcWr32(void *ctx, enum obusbc_win w, u32 off, u32 v)
{
    volatile ULONG *r = ObcReg(ctx, w, off);
    if (r)
        WRITE_REGISTER_ULONG((PULONG)r, v);
}

static void ObcDelayUs(void *ctx, u32 us)
{
    UNREFERENCED_PARAMETER(ctx);
    if (us <= 50) {
        KeStallExecutionProcessor(us);
    } else {
        LARGE_INTEGER t;
        t.QuadPart = -(LONGLONG)us * 10;
        KeDelayExecutionThread(KernelMode, FALSE, &t);
    }
}

/* _DSM(UUID, 0, 1, {}) on the parent ACPI device; the answer is one Buffer of 16-byte tunable records. */
static NTSTATUS ObcReadTunables(WDFDEVICE device, POBUSBC_DEVICE dev)
{
    UCHAR in[OBC_DSM_ARGS_SIZE] = {0};
    UCHAR out[FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument) + FIELD_OFFSET(ACPI_METHOD_ARGUMENT, Data) +
              OBUSBC_MAX_TUNABLES * sizeof(struct obusbc_tunable)] = {0};
    PACPI_EVAL_INPUT_BUFFER_COMPLEX req = (PACPI_EVAL_INPUT_BUFFER_COMPLEX)in;
    PACPI_METHOD_ARGUMENT arg = req->Argument;
    PACPI_EVAL_OUTPUT_BUFFER res = (PACPI_EVAL_OUTPUT_BUFFER)out;
    WDF_MEMORY_DESCRIPTOR inDesc, outDesc;
    ULONG_PTR got = 0;
    NTSTATUS st;

    req->Signature = ACPI_EVAL_INPUT_BUFFER_COMPLEX_SIGNATURE;
    req->MethodNameAsUlong = 'MSD_';
    req->Size = sizeof(in);
    req->ArgumentCount = 4;
    arg->Type = ACPI_METHOD_ARGUMENT_BUFFER;
    arg->DataLength = sizeof(ObcDsmUuid);
    RtlCopyMemory((PVOID)arg->Data, ObcDsmUuid, sizeof(ObcDsmUuid));
    arg = ACPI_METHOD_NEXT_ARGUMENT(arg);
    ACPI_METHOD_SET_ARGUMENT_INTEGER(arg, 0);
    arg = ACPI_METHOD_NEXT_ARGUMENT(arg);
    ACPI_METHOD_SET_ARGUMENT_INTEGER(arg, OBC_TUNABLE_DSM_FN);
    arg = ACPI_METHOD_NEXT_ARGUMENT(arg);
    arg->Type = ACPI_METHOD_ARGUMENT_PACKAGE;
    arg->DataLength = 0;

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inDesc, in, sizeof(in));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&outDesc, out, sizeof(out));
    st = WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(device), NULL, IOCTL_ACPI_EVAL_METHOD, &inDesc, &outDesc, NULL, &got);
    if (!NT_SUCCESS(st))
        return st;

    arg = res->Argument;
    if (res->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE || res->Count != 1 || arg->Type != ACPI_METHOD_ARGUMENT_BUFFER ||
        arg->DataLength % sizeof(struct obusbc_tunable) || arg->DataLength > sizeof(dev->tun))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    RtlCopyMemory(dev->tun, (PVOID)arg->Data, arg->DataLength);
    dev->cfg.tun = dev->tun;
    dev->cfg.ntun = arg->DataLength / sizeof(struct obusbc_tunable);
    return STATUS_SUCCESS;
}

NTSTATUS EvtObusbcPrepareHardware(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
    POBUSBC_DEVICE dev = ObcGetDevice(device);
    ULONG n = WdfCmResourceListGetCount(translated);
    ULONG w = 0;

    UNREFERENCED_PARAMETER(raw);
    for (ULONG i = 0; i < n; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(translated, i);
        if (d->Type != CmResourceTypeMemory)
            continue;
        if (w == OBUSBC_W_COUNT)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        dev->map[w].len = d->u.Memory.Length;
        dev->map[w].bias = (w == OBUSBC_W_DWC3) ? OBUSBC_DWC3_GLOBAL_BASE : 0;
        dev->map[w].va = MmMapIoSpaceEx(d->u.Memory.Start, d->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
        if (!dev->map[w].va)
            return STATUS_INSUFFICIENT_RESOURCES;
        w++;
    }
    if (w != OBUSBC_W_COUNT)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    return ObcReadTunables(device, dev);
}

NTSTATUS EvtObusbcReleaseHardware(WDFDEVICE device, WDFCMRESLIST translated)
{
    POBUSBC_DEVICE dev = ObcGetDevice(device);

    UNREFERENCED_PARAMETER(translated);
    for (ULONG w = 0; w < OBUSBC_W_COUNT; w++) {
        if (dev->map[w].va)
            MmUnmapIoSpace((PVOID)dev->map[w].va, dev->map[w].len);
        dev->map[w].va = NULL;
    }
    return STATUS_SUCCESS;
}

/* The gates read LastRc and Replugs from the service's Parameters key; a failed registry write does not fail the start. */
static void ObcPublish(ULONG rc, ULONG replugs)
{
    static const UNICODE_STRING lastRc = RTL_CONSTANT_STRING(L"LastRc");
    static const UNICODE_STRING count = RTL_CONSTANT_STRING(L"Replugs");
    WDFKEY key;

    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return;
    WdfRegistryAssignULong(key, &lastRc, rc);
    WdfRegistryAssignULong(key, &count, replugs);
    WdfRegistryClose(key);
}

NTSTATUS EvtObusbcD0Entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
    POBUSBC_DEVICE dev = ObcGetDevice(device);
    struct obusbc_os os = {dev, ObcRd32, ObcWr32, ObcDelayUs};
    int rc;

    UNREFERENCED_PARAMETER(previous);
    dev->oob = FALSE;
    rc = obusbc_replug(&os, &dev->cfg, &dev->state);
    ObcPublish((ULONG)rc, dev->state.replugs);
    if (rc != OBUSBC_OK)
        return STATUS_UNSUCCESSFUL;
    return dev->oob ? STATUS_DEVICE_CONFIGURATION_ERROR : STATUS_SUCCESS;
}

NTSTATUS EvtObusbcDeviceAdd(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attr;
    WDFDEVICE device;

    UNREFERENCED_PARAMETER(driver);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = EvtObusbcPrepareHardware;
    pnp.EvtDeviceReleaseHardware = EvtObusbcReleaseHardware;
    pnp.EvtDeviceD0Entry = EvtObusbcD0Entry;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, OBUSBC_DEVICE);
    return WdfDeviceCreate(&init, &attr, &device);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driverObject, PUNICODE_STRING registryPath)
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, EvtObusbcDeviceAdd);
    return WdfDriverCreate(driverObject, registryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
