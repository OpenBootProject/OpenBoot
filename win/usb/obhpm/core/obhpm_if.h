/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* OBHPM_IF: what obhpm publishes to obtb and obatc (architecture B, doc 21 section 3.2). A kernel-mode client opens the device
 * interface GUID_OBHPM_IF, sends IOCTL_OBHPM_GET_IF and receives this table. Nothing here polls: the producer bumps plug_count on
 * every HPM plug event and the consumer only compares counts. */
#ifndef OBHPM_IF_H
#define OBHPM_IF_H

#include <ntddk.h>
#include <initguid.h>

/* {6f1c2b5e-3a47-4d0e-9b6f-0b0b5d9c0b11} */
DEFINE_GUID(GUID_OBHPM_IF, 0x6f1c2b5e, 0x3a47, 0x4d0e, 0x9b, 0x6f, 0x0b, 0x0b, 0x5d, 0x9c, 0x0b, 0x11);

#define IOCTL_OBHPM_GET_IF CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)
#define OBHPM_IF_VERSION 1u

struct obhpm_cable_state {
    ULONG connected;      /* 0 or 1 */
    ULONG plug_count;     /* incremented on every plug event; the first event after attach counts as 1 */
    ULONG data_status;    /* raw HPM data status word, decoded by tbcore hpm_decode */
    ULONG cable_active;   /* 0 passive, 1 active */
    ULONG orientation;    /* 0 normal, 1 flipped */
    ULONG force_teardown; /* set by obhpm when obtb must tear down before the next bring-up */
};

typedef struct _OBHPM_IF {
    ULONG version;
    PVOID ctx;
    NTSTATUS (*get_state)(PVOID ctx, struct obhpm_cable_state *out);
} OBHPM_IF, *POBHPM_IF;

#endif
