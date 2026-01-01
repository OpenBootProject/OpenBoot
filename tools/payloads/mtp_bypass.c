// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "result.h"

#define ASC 0x294600000ULL
#define MBOX 0x294608000ULL
#define DART 0x294800000ULL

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

u64 payload_main(struct payload_result *result)
{
    result->magic = PAYLOAD_MAGIC;
    payload_stage(result, 1);
    payload_write32(DART + 0xc00, 1);
    payload_write32(DART + 0x1000, 6);
    payload_write32(MBOX + 0x114, payload_read32(MBOX + 0x114) | 1);
    payload_write32(ASC + 0x44, payload_read32(ASC + 0x44) | 0x10);
    payload_write64(MBOX + 0x800, (6ULL << 52) | 0x220);
    payload_write64(MBOX + 0x808, 0);
    payload_write32(ASC + 0x1004, 0x10);
    payload_write32(ASC + 0x1014, 1);
    payload_stage(result, 2);
    u64 deadline = ticks() + frequency() * 3;
    while ((payload_read32(MBOX + 0x114) & (1U << 17)) && (long)(ticks() - deadline) < 0)
        ;
    result->values[0] = payload_read32(ASC + 0x48);
    result->values[1] = payload_read32(MBOX + 0x110);
    result->values[2] = payload_read32(MBOX + 0x114);
    result->values[3] = payload_read32(DART + 0x1000);
    result->values[4] = payload_read32(DART + 0x100);
    result->values[5] = payload_read32(DART + 0x170);
    if (!(result->values[2] & (1U << 17))) {
        result->values[6] = payload_read64(MBOX + 0x838);
        result->values[7] = payload_read64(MBOX + 0x830);
        payload_stage(result, 4);
        return 0;
    }
    payload_stage(result, 0x40);
    return 0x40;
}
