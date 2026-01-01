// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "result.h"

#define DRD 0x2aa280000ULL
#define POWER 0x2aaa80000ULL
#define PIPE 0x2aaa84000ULL

static u64 ticks(void)
{
    u64 value;
    asm volatile("mrs %0, cntvct_el0" : "=r"(value));
    return value;
}

static u64 frequency(void)
{
    u64 value;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(value));
    return value;
}

static void mdelay(u32 milliseconds)
{
    u64 deadline = ticks() + (u64)milliseconds * frequency() / 1000;
    while ((long)(ticks() - deadline) < 0)
        ;
}

static int wait_mask(u64 address, u32 mask, u32 expected, u32 milliseconds)
{
    for (u32 i = 0; i < milliseconds; i++) {
        if ((payload_read32(address) & mask) == expected)
            return 0;
        mdelay(1);
    }
    return -1;
}

static void rmw(u64 address, u32 clear, u32 set)
{
    payload_write32(address, (payload_read32(address) & ~clear) | set);
}

u64 payload_main(struct payload_result *result)
{
    result->magic = PAYLOAD_MAGIC;
    payload_stage(result, 1);
    result->values[0] = payload_read32(POWER);
    rmw(PIPE + 0x1c, 1, 0x10);
    rmw(POWER, 0, 0x30);
    int off = wait_mask(POWER + 0x08, 2, 2, 200);
    result->values[1] = (u32)off;
    if (!off)
        rmw(POWER + 0x14, 0xf, 2);
    rmw(POWER + 0x10, 0xf, off ? 0 : 0x0c);
    int sleep = off ? -1 : wait_mask(POWER + 0x04, 1U << 20, 1U << 20, 200);
    result->values[2] = (u32)sleep;
    rmw(POWER + 0x10, 0xf, 0);
    rmw(POWER, 0x30, 0);
    rmw(PIPE + 0x1c, 0x10, 1);
    int d0 = (off || sleep) ? -1 : wait_mask(POWER + 0x08, 1, 1, 200);
    result->values[3] = (u32)d0;
    if (!d0)
        rmw(POWER + 0x14, 0xf, 0x0d);
    result->values[4] = payload_read32(POWER);
    result->values[5] = payload_read32(POWER + 0x10);
    result->values[6] = payload_read32(POWER + 0x08);
    result->values[7] = payload_read32(POWER + 0x04);
    result->values[8] = payload_read32(POWER + 0x14);
    u32 cap = payload_read32(DRD) & 0xff;
    result->values[9] = payload_read32(DRD + cap + 0x38);
    payload_write32(DRD + cap + 0x38, 1);
    result->values[10] = payload_read32(DRD + cap + 0x38);
    result->values[11] = payload_read32(DRD + cap);
    result->values[12] = payload_read32(DRD + cap + 4);
    result->values[13] = payload_read32(PIPE + 0x1c);
    payload_stage(result, 2);
    return off ? 0x10 : sleep ? 0x20 : d0 ? 0x30 : 0;
}
