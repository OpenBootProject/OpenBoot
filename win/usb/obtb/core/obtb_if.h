/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* OBTB_IF: what obtb publishes to obatc, agxkmd and the apciec EL2 path (architecture B, doc 21 section 3.2). Opened as a
 * device interface. The entries are declared so the consumers can be written; obtb answers STATUS_NOT_IMPLEMENTED for now. */
#ifndef OBTB_IF_H
#define OBTB_IF_H

#include <ntddk.h>
#include <initguid.h>

/* {6f1c2b5e-3a47-4d0e-9b6f-0b0b5d9c0b13} */
DEFINE_GUID(GUID_OBTB_IF, 0x6f1c2b5e, 0x3a47, 0x4d0e, 0x9b, 0x6f, 0x0b, 0x0b, 0x5d, 0x9c, 0x0b, 0x13);

#define IOCTL_OBTB_GET_IF CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)
#define OBTB_IF_VERSION 1u

typedef struct _OBTB_IF {
    ULONG version;
    PVOID ctx;
    NTSTATUS (*force_teardown)(PVOID ctx);
    NTSTATUS (*query_dp_in)(PVOID ctx, ULONG adapter, ULONG *atc_m, ULONG *dpin_k);
    NTSTATUS (*dp_alloc_bw)(PVOID ctx, ULONG adapter, ULONG mbps);
} OBTB_IF, *POBTB_IF;

#endif
