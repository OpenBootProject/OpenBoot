/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The Windows implementation of the tbcore platform ops table (openboot/src/tbcore/tbcore_ops.h). The only register access of
 * the driver: an address outside every mapped row is dropped and remembered, never forwarded. poll32 is bounded and is meant
 * for one bring-up step; it does not run in steady state. */
#include "obtb_drv.h"

#include <stdarg.h>

static volatile UCHAR *ObtbVaN(POBTB_DEVICE dev, uint64_t addr, SIZE_T n)
{
    for (ULONG i = 0; i < OBTB_ROW_COUNT; i++) {
        struct obtb_map *m = &dev->map[i];
        if (m->va && addr >= m->pa && addr - m->pa + n <= m->len && !(addr & (n - 1)))
            return m->va + (addr - m->pa);
    }
#ifdef OBTB_DPFWD
    {
        volatile UCHAR *v = ObtbDpfVa(dev, addr, n); /* the dp-regs windows of a forwarded tunnel (mapped at its bind only) */

        if (v)
            return v;
    }
#endif
    dev->oob = TRUE;
    return NULL;
}

#ifdef OBTB_DPFWD
volatile UCHAR *ObtbDpfVa(POBTB_DEVICE dev, uint64_t addr, SIZE_T n)
{
    for (ULONG i = 0; i < OBTB_DPF_NMAP; i++) {
        struct obtb_map *m = &dev->dpf.map[i];

        if (m->va && addr >= m->pa && addr - m->pa + n <= m->len && !(addr & (n - 1)))
            return m->va + (addr - m->pa);
    }
    return NULL;
}
#endif

static volatile ULONG *ObtbVa(POBTB_DEVICE dev, uint64_t addr)
{
    return (volatile ULONG *)ObtbVaN(dev, addr, sizeof(ULONG));
}

/* 64-bit accesses: the mailbox data words (the monitor that passed on hardware accesses them 64 bits wide). */
ULONG64 ObtbRead64(POBTB_DEVICE dev, uint64_t addr)
{
    volatile ULONG64 *r = (volatile ULONG64 *)ObtbVaN(dev, addr, sizeof(ULONG64));
    return r ? READ_REGISTER_ULONG64((PULONG64)r) : 0;
}

void ObtbWrite64(POBTB_DEVICE dev, uint64_t addr, ULONG64 val)
{
    volatile ULONG64 *r = (volatile ULONG64 *)ObtbVaN(dev, addr, sizeof(ULONG64));
    if (r)
        WRITE_REGISTER_ULONG64((PULONG64)r, val);
}

static uint32_t ObtbRead32(void *ctx, uint64_t addr)
{
    volatile ULONG *r = ObtbVa(ctx, addr);
    return r ? READ_REGISTER_ULONG((PULONG)r) : 0;
}

static void ObtbWrite32(void *ctx, uint64_t addr, uint32_t val)
{
    volatile ULONG *r = ObtbVa(ctx, addr);
    if (r)
        WRITE_REGISTER_ULONG((PULONG)r, val);
}

static void ObtbDelayUs(void *ctx, uint32_t us)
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

/* Re-read until the masked value matches or the failure bound expires. Sleeps between reads (no spin on the CPU). The bound is
 * measured on the interrupt-time clock: a sleep lasts at least one timer tick, far longer than the 100 us asked for. */
static int ObtbPoll32(void *ctx, uint64_t addr, uint32_t mask, uint32_t want, uint32_t timeout_us)
{
    ULONGLONG end = KeQueryInterruptTime() + (ULONGLONG)timeout_us * 10;

    for (;;) {
        if ((ObtbRead32(ctx, addr) & mask) == want)
            return TB_OK;
        if (KeQueryInterruptTime() >= end)
            return (ObtbRead32(ctx, addr) & mask) == want ? TB_OK : TB_ERR_TIMEOUT;
        ObtbDelayUs(ctx, 100);
    }
}

static void *ObtbAlloc(void *ctx, size_t size)
{
    UNREFERENCED_PARAMETER(ctx);
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, size, 'btbO');
}

static void ObtbFree(void *ctx, void *p)
{
    UNREFERENCED_PARAMETER(ctx);
    if (p)
        ExFreePoolWithTag(p, 'btbO');
}

static void ObtbLog(void *ctx, int level, const char *fmt, ...)
{
    va_list ap;

    UNREFERENCED_PARAMETER(level);
    va_start(ap, fmt);
#ifdef OBTB_BRINGUP
    ObtbLogV((POBTB_DEVICE)ctx, fmt, ap); /* DbgPrintEx and the ObLog mirror */
#else
    UNREFERENCED_PARAMETER(ctx);
    vDbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, fmt, ap);
#endif
    va_end(ap);
}

void ObtbOpsInit(POBTB_DEVICE dev)
{
    RtlZeroMemory(&dev->ops, sizeof(dev->ops));
    dev->ops.ctx = dev;
    dev->ops.read32 = ObtbRead32;
    dev->ops.write32 = ObtbWrite32;
    dev->ops.poll32 = ObtbPoll32;
    dev->ops.delay_us = ObtbDelayUs;
    dev->ops.alloc = ObtbAlloc;
    dev->ops.free = ObtbFree;
    dev->ops.log = ObtbLog;
    dev->ops.smc_write32 = NULL; /* the SMC rail key goes through the EL2 service, not wired yet */
}
