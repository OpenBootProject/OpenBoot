// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* obhid KMDF glue: device context and the functions shared by the glue files. The report logic is win/input/obhid/core, its shared headers are shared/obhid. */
#ifndef OBHID_KMDF_H
#define OBHID_KMDF_H

#include <ntddk.h>
#include <wdf.h>
#include <hidport.h>
#include "obhid.h"
#include "obhid_inject.h"

/* Same value as the EL2 side (openboot/src/el2_guest_cfg.h); a Windows driver cannot include that header. */
#define EL2_HVC_FID_OBHID_CLAIM 0xC6000002ULL
#define EL2_HVC_FID_OBHID_TEST  0xC6000003ULL

#define OBHID_MBOX_MIN_SIZE 0x4000
#define OBHID_DC_MIN_SIZE   0x1000
#define OBHID_DESC_MAX      2048

typedef struct _OBHID_DEVICE {
    struct obhid_core core;
    WDFSPINLOCK lock;           /* the timer and the HID IOCTL path share the core under this lock */
    WDFTIMER timer;
    WDFQUEUE read_queue;        /* READ_REPORT requests waiting for a report */
    WDFQUEUE reset_queue;       /* DEVICERESET_NOTIFICATION requests, held until removal (never completed by a trigger) */
    struct obhid_deliver dlv;   /* under lock: single-owner state of ObhidDeliverReports (obhid_deliver_enter/leave) */
    volatile UCHAR *va[2];      /* mapped windows, OBHID_WIN_MBOX and OBHID_WIN_DC */
    ULONG collections;
    ULONG desc_len;
    UCHAR desc[OBHID_DESC_MAX];
#ifdef OBHID_TEST_INPUT
    struct obhid_inject inj;
    struct obhid_dbg_page *dbg_page;
    ULONG dbg_state;            /* OBHID_DBG_* below */
    ULONG dbg_wait;             /* polls until the next registration attempt */
    struct obhid_dbg_probe probe;   /* D0 and IOCTL probe block, copied to the page by every poll (under lock) */
#endif
} OBHID_DEVICE, *POBHID_DEVICE;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(OBHID_DEVICE, ObhidGetDevice)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD ObhidEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE ObhidEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE ObhidEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY ObhidEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT ObhidEvtD0Exit;
EVT_WDF_TIMER ObhidEvtTimer;
EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL ObhidEvtIoInternalDeviceControl;

/* Completes waiting READ_REPORT requests with queued reports, in queue order, through a single owner (delivering/again);
 * any caller at IRQL <= DISPATCH_LEVEL; the caller holds no lock. The only place that pops the report queue. */
VOID ObhidDeliverReports(POBHID_DEVICE Dev);

/* hvc #0 with x0..x3 in; returns x0, stores x1 to *OutX1 (may be NULL). */
LONG64 ObhidHvc(ULONG64 Fid, ULONG64 X1, ULONG64 X2, ULONG64 X3, ULONG64 *OutX1);

#endif
