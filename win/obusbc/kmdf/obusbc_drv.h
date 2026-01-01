/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obusbc KMDF glue: the device context. The glue maps the four windows of the OBUC ACPI node and hands the register
 * sequence to the core (../core) through struct obusbc_os; it holds no register offset of its own. */
#ifndef OBUSBC_DRV_H
#define OBUSBC_DRV_H

#include <ntddk.h>
#include <wdf.h>

#include "obusbc.h"

struct obusbc_map {
    volatile UCHAR *va;
    SIZE_T len;
    ULONG bias; /* offset of the window's first byte in the core's register numbering */
};

typedef struct _OBUSBC_DEVICE {
    struct obusbc_map map[OBUSBC_W_COUNT];
    struct obusbc_tunable tun[OBUSBC_MAX_TUNABLES];
    struct obusbc_cfg cfg;
    struct obusbc_state state;
    BOOLEAN oob; /* the core asked for a register outside its window; the access was dropped */
} OBUSBC_DEVICE, *POBUSBC_DEVICE;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(OBUSBC_DEVICE, ObcGetDevice)

#endif
