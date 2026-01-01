// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The HID minidriver IOCTLs that mshidkmdf passes down to this lower filter. */
#include "obhid_kmdf.h"

#define HID_VERSION_1_11 0x0111
#define HID_DESC_TYPE_HID 0x21
#define HID_DESC_TYPE_REPORT 0x22

/* The packet of WRITE_REPORT, SET_OUTPUT_REPORT, SET_FEATURE (to the device) and GET_FEATURE (from it). */
static NTSTATUS GetXferPacket(WDFREQUEST Request, BOOLEAN ToDevice, HID_XFER_PACKET **Packet)
{
    PIRP irp = WdfRequestWdmGetIrp(Request);
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    ULONG size = ToDevice ? sp->Parameters.DeviceIoControl.InputBufferLength
                          : sp->Parameters.DeviceIoControl.OutputBufferLength;

    if (size < sizeof(HID_XFER_PACKET) || irp->UserBuffer == NULL) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    *Packet = irp->UserBuffer;
    return STATUS_SUCCESS;
}

static NTSTATUS CopyToOutput(WDFREQUEST Request, const VOID *Src, size_t Len, ULONG_PTR *Info)
{
    PVOID out;
    NTSTATUS status = WdfRequestRetrieveOutputBuffer(Request, Len, &out, NULL);

    if (NT_SUCCESS(status)) {
        RtlCopyMemory(out, Src, Len);
        *Info = Len;
    }
    return status;
}

static NTSTATUS GetDeviceDescriptor(POBHID_DEVICE Dev, WDFREQUEST Request, ULONG_PTR *Info)
{
    HID_DESCRIPTOR hid = {0};

    hid.bLength = sizeof(HID_DESCRIPTOR);
    hid.bDescriptorType = HID_DESC_TYPE_HID;
    hid.bcdHID = HID_VERSION_1_11;
    hid.bNumDescriptors = 1;
    hid.DescriptorList[0].bReportType = HID_DESC_TYPE_REPORT;
    hid.DescriptorList[0].wReportLength = (USHORT)Dev->desc_len;
    return CopyToOutput(Request, &hid, sizeof(hid), Info);
}

static NTSTATUS GetDeviceAttributes(WDFREQUEST Request, ULONG_PTR *Info)
{
    HID_DEVICE_ATTRIBUTES attrs = {0};

    attrs.Size = sizeof(attrs);
    attrs.VendorID = OBHID_VID;
    attrs.ProductID = OBHID_PID;
    attrs.VersionNumber = OBHID_VER;
    return CopyToOutput(Request, &attrs, sizeof(attrs), Info);
}

/* Output reports (LEDs) are accepted so kbdhid is satisfied; nothing is sent to the device. */
static NTSTATUS WriteReport(POBHID_DEVICE Dev, WDFREQUEST Request, ULONG_PTR *Info)
{
    HID_XFER_PACKET *packet;
    NTSTATUS status = GetXferPacket(Request, TRUE, &packet);

    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (packet->reportId != OBHID_RID_KBD) {
        return STATUS_NOT_SUPPORTED;
    }
    WdfSpinLockAcquire(Dev->lock);
    Dev->core.diag.out_reports++;
    WdfSpinLockRelease(Dev->lock);
    *Info = packet->reportBufferLen;
    return STATUS_SUCCESS;
}

static NTSTATUS GetFeature(POBHID_DEVICE Dev, WDFREQUEST Request, ULONG_PTR *Info)
{
    HID_XFER_PACKET *packet;
    NTSTATUS status = GetXferPacket(Request, FALSE, &packet);
    int len;

    if (!NT_SUCCESS(status)) {
        return status;
    }
    WdfSpinLockAcquire(Dev->lock);
    len = obhid_feature_get(&Dev->core.ptp, packet->reportId, packet->reportBuffer, packet->reportBufferLen);
    if (len < 0) {
        Dev->core.diag.last_error = (uint32_t)STATUS_INVALID_PARAMETER;
    } else {
        Dev->core.diag.feat_get++;
    }
    WdfSpinLockRelease(Dev->lock);
    if (len < 0) {
        return STATUS_INVALID_PARAMETER;
    }
    packet->reportBufferLen = len;
    *Info = len;
    return STATUS_SUCCESS;
}

static NTSTATUS SetFeature(POBHID_DEVICE Dev, WDFREQUEST Request, ULONG_PTR *Info)
{
    HID_XFER_PACKET *packet;
    NTSTATUS status = GetXferPacket(Request, TRUE, &packet);
    int rc;

    if (!NT_SUCCESS(status)) {
        return status;
    }
    WdfSpinLockAcquire(Dev->lock);
    rc = obhid_core_feature_set(&Dev->core, packet->reportBuffer, packet->reportBufferLen);
    if (rc < 0) {
        Dev->core.diag.last_error = (uint32_t)STATUS_INVALID_PARAMETER;
    } else {
        Dev->core.diag.feat_set++;
        Dev->core.diag.input_mode = Dev->core.ptp.mode;
    }
    WdfSpinLockRelease(Dev->lock);
    if (rc < 0) {
        return STATUS_INVALID_PARAMETER;
    }
    ObhidDeliverReports(Dev);   /* the Input Mode switch may have queued the all-up report; delivered outside the lock */
    *Info = packet->reportBufferLen;
    return STATUS_SUCCESS;
}

/* IOCTL_HID_GET_INPUT_REPORT (PROVEN shared/hidclass.h:161): the last report of a collection, from the core. The packet
 * layout (reportBuffer[0] = report id) is INFERRED (G1§5.5); whether base/base+1 differ is UNRESOLVED (U-G1-3), C12 measures. */
static NTSTATUS GetInputReport(POBHID_DEVICE Dev, WDFREQUEST Request, ULONG_PTR *Info)
{
    HID_XFER_PACKET *packet;
    NTSTATUS status = GetXferPacket(Request, FALSE, &packet);
    int len;

    if (!NT_SUCCESS(status)) {
        return status;
    }
    WdfSpinLockAcquire(Dev->lock);
    len = obhid_core_input_report(&Dev->core, packet->reportId, packet->reportBuffer, packet->reportBufferLen);
    if (len < 0) {
        Dev->core.diag.last_error = (uint32_t)STATUS_INVALID_PARAMETER;
    }
    WdfSpinLockRelease(Dev->lock);
    if (len < 0) {
        return STATUS_INVALID_PARAMETER;
    }
    packet->reportBufferLen = len;
    *Info = len;
    return STATUS_SUCCESS;
}

/* IOCTL_HID_GET_STRING: the string id is the low word of Type3InputBuffer, passed by value (G1§3.2), not a buffer. */
static NTSTATUS GetString(WDFREQUEST Request, ULONG_PTR *Info)
{
    WDF_REQUEST_PARAMETERS p;
    WCHAR buf[64];
    ULONG t3;
    uint32_t n;

    WDF_REQUEST_PARAMETERS_INIT(&p);
    WdfRequestGetParameters(Request, &p);
    t3 = (ULONG)(ULONG_PTR)p.Parameters.DeviceIoControl.Type3InputBuffer;
    n = obhid_string_utf16(t3, (uint16_t *)buf, sizeof(buf));
    if (n == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    return CopyToOutput(Request, buf, n, Info);
}

static VOID CompleteRead(WDFREQUEST Request, const UCHAR *Report, ULONG Len)
{
    ULONG_PTR info = 0;
    NTSTATUS status = CopyToOutput(Request, Report, Len, &info);

    WdfRequestCompleteWithInformation(Request, status, info);
}

/* The single report deliverer (final review M3). The timer DPC, ReadReport, SetFeature and D0Entry all call it, the last
 * two at PASSIVE_LEVEL, where a DPC can preempt them between a pop and its completion. So exactly one caller (the owner,
 * Dev->dlv.delivering) pops and completes; a caller that finds a delivery running sets Dev->again and returns, and the owner
 * makes one more pass for it. Both flags live under Dev->lock. Pops and completions therefore happen in queue order, and
 * no lock is held across a completion: an inline HIDCLASS resubmit (ReadReport from inside the completion) only forwards
 * the request and sets again, so it neither recurses nor deadlocks. */
VOID ObhidDeliverReports(POBHID_DEVICE Dev)
{
    BOOLEAN owner;

    WdfSpinLockAcquire(Dev->lock);
    owner = obhid_deliver_enter(&Dev->dlv) != 0;
    WdfSpinLockRelease(Dev->lock);

    while (owner) {
        for (;;) {
            WDFREQUEST request;
            UCHAR report[OBHID_REPORT_MAX];
            int len;

            if (!NT_SUCCESS(WdfIoQueueRetrieveNextRequest(Dev->read_queue, &request))) {
                break;
            }
            WdfSpinLockAcquire(Dev->lock);
            len = obhid_queue_pop(&Dev->core.q, report, sizeof(report));
            WdfSpinLockRelease(Dev->lock);
            if (len == 0) {
                WdfRequestRequeue(request);
                break;
            }
            CompleteRead(request, report, len);
        }
        /* A report or request that came in during the pass set again; the check and the release are one locked step. */
        WdfSpinLockAcquire(Dev->lock);
        owner = obhid_deliver_leave(&Dev->dlv) != 0;
        WdfSpinLockRelease(Dev->lock);
    }
}

/* Every READ_REPORT waits in read_queue; the deliverer pairs it with the next queued report (now, or on the next push). */
static VOID ReadReport(POBHID_DEVICE Dev, WDFREQUEST Request)
{
    NTSTATUS status = WdfRequestForwardToIoQueue(Request, Dev->read_queue);

    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }
    ObhidDeliverReports(Dev);
}

#ifdef OBHID_TEST_INPUT
/* The codes of obhid_inject.h (what the probe block keys on) are the WDK's. */
C_ASSERT(IOCTL_HID_GET_STRING == OBHID_IOCTL_GET_STRING);
C_ASSERT(IOCTL_HID_GET_INDEXED_STRING == OBHID_IOCTL_GET_INDEXED_STRING);
C_ASSERT(IOCTL_HID_GET_INPUT_REPORT == OBHID_IOCTL_GET_INPUT_REPORT);
C_ASSERT(IOCTL_HID_SEND_IDLE_NOTIFICATION_REQUEST == OBHID_IOCTL_SEND_IDLE);

#define OBHID_PROBE_NO_DELTA 0x7FFFFFFF     /* rbuf_delta: not measured */

/* Debug probe (D§14 A9): for the four probed IOCTLs only, one record of the callback's lengths, Type3InputBuffer (low 32
 * bits) and, for GET_INPUT_REPORT, the packet's report length and id and reportBuffer minus the system address of
 * Irp->MdlAddress (settles U-G1-3). Lengths and ids only, no report content. The request is not touched. */
static VOID ProbeIoctl(POBHID_DEVICE Dev, WDFREQUEST Request, size_t OutputBufferLength, size_t InputBufferLength,
                       ULONG IoControlCode)
{
    struct obhid_dbg_io rec;
    WDF_REQUEST_PARAMETERS p;

    if (IoControlCode != IOCTL_HID_GET_STRING && IoControlCode != IOCTL_HID_GET_INDEXED_STRING &&
        IoControlCode != IOCTL_HID_GET_INPUT_REPORT && IoControlCode != IOCTL_HID_SEND_IDLE_NOTIFICATION_REQUEST) {
        return;
    }
    RtlZeroMemory(&rec, sizeof(rec));
    rec.ioctl = IoControlCode;
    rec.inlen = (uint32_t)InputBufferLength;
    rec.outlen = (uint32_t)OutputBufferLength;
    WDF_REQUEST_PARAMETERS_INIT(&p);
    WdfRequestGetParameters(Request, &p);
    rec.t3 = (uint32_t)(ULONG_PTR)p.Parameters.DeviceIoControl.Type3InputBuffer;
    rec.rbuf_delta = OBHID_PROBE_NO_DELTA;
    if (IoControlCode == IOCTL_HID_GET_INPUT_REPORT) {
        HID_XFER_PACKET *packet;

        if (NT_SUCCESS(GetXferPacket(Request, FALSE, &packet))) {
            PIRP irp = WdfRequestWdmGetIrp(Request);

            rec.rlen = packet->reportBufferLen;
            rec.rid = packet->reportId;
            if (irp->MdlAddress != NULL) {
                PVOID base = MmGetSystemAddressForMdlSafe(irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);

                if (base != NULL) {
                    LONG64 delta = (LONG64)((ULONG_PTR)packet->reportBuffer - (ULONG_PTR)base);

                    if (delta > -(LONG64)OBHID_PROBE_NO_DELTA && delta < (LONG64)OBHID_PROBE_NO_DELTA) {
                        rec.rbuf_delta = (int32_t)delta;     /* outside the s32 range stays "not measured" */
                    }
                }
            }
        }
    }
    WdfSpinLockAcquire(Dev->lock);
    (void)obhid_probe_io(&Dev->probe, &rec);
    WdfSpinLockRelease(Dev->lock);
}
#endif

/* The default queue is driver-managed (not power-managed); no handler here touches MMIO, every answer comes from the core. */
VOID ObhidEvtIoInternalDeviceControl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutputBufferLength,
                                     size_t InputBufferLength, ULONG IoControlCode)
{
    POBHID_DEVICE dev = ObhidGetDevice(WdfIoQueueGetDevice(Queue));
    ULONG_PTR info = 0;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);
#ifdef OBHID_TEST_INPUT
    ProbeIoctl(dev, Request, OutputBufferLength, InputBufferLength, IoControlCode);
#endif

    switch (IoControlCode) {
    case IOCTL_HID_GET_DEVICE_DESCRIPTOR:
        status = GetDeviceDescriptor(dev, Request, &info);
        break;
    case IOCTL_HID_GET_REPORT_DESCRIPTOR:
        status = CopyToOutput(Request, dev->desc, dev->desc_len, &info);
        break;
    case IOCTL_HID_GET_DEVICE_ATTRIBUTES:
        status = GetDeviceAttributes(Request, &info);
        break;
    case IOCTL_HID_GET_STRING:
        status = GetString(Request, &info);
        break;
    case IOCTL_HID_GET_INDEXED_STRING:
        status = STATUS_INVALID_PARAMETER;      /* no index table (D§14 A4) */
        break;
    case IOCTL_HID_GET_INPUT_REPORT:
        status = GetInputReport(dev, Request, &info);
        break;
    case IOCTL_HID_DEVICERESET_NOTIFICATION:
        /* Held, never completed by a trigger (R-d7, U8 open); the framework cancels it at removal. */
        status = WdfRequestForwardToIoQueue(Request, dev->reset_queue);
        if (NT_SUCCESS(status)) {
            return;
        }
        break;
    case IOCTL_HID_READ_REPORT:
        ReadReport(dev, Request);
        return;
    case IOCTL_HID_WRITE_REPORT:
    case IOCTL_HID_SET_OUTPUT_REPORT:
        status = WriteReport(dev, Request, &info);
        break;
    case IOCTL_HID_GET_FEATURE:
        status = GetFeature(dev, Request, &info);
        break;
    case IOCTL_HID_SET_FEATURE:
        status = SetFeature(dev, Request, &info);
        break;
    case IOCTL_HID_ACTIVATE_DEVICE:
    case IOCTL_HID_DEACTIVATE_DEVICE:
    case IOCTL_HID_SEND_IDLE_NOTIFICATION_REQUEST:      /* accepted and ignored: no idle power state is modelled (D§14 A5) */
        status = STATUS_SUCCESS;
        break;
    default:
        status = STATUS_NOT_SUPPORTED;
        break;
    }
    WdfRequestCompleteWithInformation(Request, status, info);
}
