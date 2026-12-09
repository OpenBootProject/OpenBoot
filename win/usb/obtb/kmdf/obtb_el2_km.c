/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_el2_km.c: see obtb_el2_km.h. */
#include "obtb_el2_km.h"
#include <intrin.h>

#ifndef ARM64_SYSREG
#define ARM64_SYSREG(op0, op1, crn, crm, op2) \
    ((((op0) & 1) << 14) | (((op1) & 7) << 11) | (((crn) & 15) << 7) | (((crm) & 15) << 3) | ((op2) & 7))
#endif
#define OBTB_SYSREG_DAIF ARM64_SYSREG(3, 3, 4, 2, 1) /* DAIF: D bit 9, A bit 8, I bit 7, F bit 6 */
#define OBTB_DAIF_IF 0xC0ull

/* obhid_hvc_msvc.asm: hvc #0 with regs[0..3] as x0..x3, in and out */
extern void ObhidHvcRegs(ULONG64 *Regs);

static void KmHvc(void *ctx, uint64_t regs[4])
{
    UNREFERENCED_PARAMETER(ctx);
    ObhidHvcRegs((ULONG64 *)regs);
}

static uint64_t KmNow(void *ctx)
{
    UNREFERENCED_PARAMETER(ctx);
    return KeQueryInterruptTime();
}

/* the performance counter in ns, for the whole-call time of each hypercall (obtb_el2.h hvc_ns_max) */
static uint64_t KmNowNs(void *ctx)
{
    LARGE_INTEGER f;
    ULONGLONG c, hz;

    UNREFERENCED_PARAMETER(ctx);
    c = (ULONGLONG)KeQueryPerformanceCounter(&f).QuadPart;
    hz = (ULONGLONG)f.QuadPart;
    if (!hz)
        return 0;
    return (c / hz) * 1000000000ull + (c % hz) * 1000000000ull / hz;
}

/* the timed window of one hypercall (obtb_el2.h): IRQ and FIQ masked, the old DAIF handed back and written as it was. At most one
 * TB_PWR call (EL2 bounds it at ~25 us) and two performance-counter reads run inside. */
static uint64_t KmQuietBegin(void *ctx)
{
    uint64_t daif;

    UNREFERENCED_PARAMETER(ctx);
    daif = (uint64_t)_ReadStatusReg(OBTB_SYSREG_DAIF);
    _WriteStatusReg(OBTB_SYSREG_DAIF, (__int64)(daif | OBTB_DAIF_IF));
    return daif;
}

static void KmQuietEnd(void *ctx, uint64_t saved)
{
    UNREFERENCED_PARAMETER(ctx);
    _WriteStatusReg(OBTB_SYSREG_DAIF, (__int64)saved);
}

static void KmWait(void *ctx, uint32_t us)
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

void ObtbEl2Init(struct obtb_el2 *e, unsigned port)
{
    RtlZeroMemory(e, sizeof(*e));
    e->hvc = KmHvc;
    e->now100ns = KmNow;
    e->wait_us = KmWait;
    e->now_ns = KmNowNs;
    e->quiet_begin = KmQuietBegin;
    e->quiet_end = KmQuietEnd;
    e->port = port;
}

NTSTATUS ObtbEl2Status(enum obtb_el2_out o)
{
    switch (o) {
    case OBTB_EL2_OK: return STATUS_SUCCESS;
    case OBTB_EL2_ABSENT: return STATUS_NOT_IMPLEMENTED;
    case OBTB_EL2_ABI: return STATUS_REVISION_MISMATCH;
    case OBTB_EL2_BADARG: return STATUS_INVALID_PARAMETER;
    case OBTB_EL2_ORDER: return STATUS_INVALID_DEVICE_STATE;
    case OBTB_EL2_BUSY: return STATUS_DEVICE_BUSY;
    case OBTB_EL2_TIMEOUT: return STATUS_IO_TIMEOUT;
    case OBTB_EL2_HW: return STATUS_DEVICE_HARDWARE_ERROR;
    default: return STATUS_UNSUCCESSFUL;
    }
}
