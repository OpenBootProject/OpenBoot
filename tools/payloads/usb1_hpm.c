// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "result.h"

void udelay(u32 microseconds)
{
    u64 start, frequency;
    asm volatile("mrs %0, cntvct_el0" : "=r"(start));
    asm volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    u64 deadline = start + (u64)microseconds * frequency / 1000000;
    while ((long)(start - deadline) < 0)
        asm volatile("mrs %0, cntvct_el0" : "=r"(start));
}

#include "../../openboot/src/dbg6_hpm.c"

#define SPMI_BASE 0x28a188000ULL
#define XHCI_BASE 0x2aa280000ULL

static void delay_rough(u32 count)
{
    for (volatile u32 i = 0; i < count; i++)
        asm volatile("yield");
}

static u32 portsc(u32 offset)
{
    u32 caplength = payload_read32(XHCI_BASE) & 0xff;
    return payload_read32(XHCI_BASE + caplength + offset);
}

u64 payload_main(struct payload_result *result)
{
    result->magic = PAYLOAD_MAGIC;
    payload_stage(result, 1);
    spmi_base = SPMI_BASE;
    dbg6_hpm_addr = 0x0a;
    u8 power = 0;
    int status = dbg6_hpm_read_port_reg(0x20, &power, 1);
    result->values[0] = (u32)status;
    result->values[1] = payload_read32(SPMI_BASE + 0x200);
    result->values[2] = payload_read32(SPMI_BASE + 0x210);
    result->values[3] = payload_read32(SPMI_BASE + 0x220);
    result->values[4] = power;
    if (status < 0)
        return (u32)status;

    u8 state[4] = {0}, data[5] = {0};
    u32 mode = 0;
    result->values[1] = dbg6_hpm_read_port_reg(0x1a, state, sizeof(state));
    result->values[2] = dbg6_hpm_read_port_reg(0x5f, data, sizeof(data));
    result->values[3] = dbg6_hpm_read_port_reg(0x03, (u8 *)&mode, 4);
    result->values[3] = mode;
    result->values[4] = (u32)state[0] | ((u32)state[1] << 8) | ((u32)state[2] << 16) |
                        ((u32)state[3] << 24);
    result->values[5] = (u64)data[0] | ((u64)data[1] << 8) | ((u64)data[2] << 16) |
                        ((u64)data[3] << 24) | ((u64)data[4] << 32);
    result->values[6] = power;
    result->values[0] |= (u64)(u32)tps_lock_status() << 32;
    payload_stage(result, 2);

    u8 reply = 0xff;
    u8 off = 0;
    status = tps_command("UFPf", &off, 1, &reply, 1);
    result->values[6] = (u32)status | ((u64)reply << 32);
    if (status)
        return (u32)status;
    payload_stage(result, 3);

    reply = 0xff;
    status = tps_command("SWDF", NULL, 0, &reply, 1);
    result->values[7] = (u32)status | ((u64)reply << 32);
    if (status)
        return (u32)status;
    reply = 0xff;
    status = tps_command("SWSr", NULL, 0, &reply, 1);
    result->values[8] = (u32)status | ((u64)reply << 32);
    if (status)
        return (u32)status;
    mdelay(5000);
    payload_stage(result, 3);

    for (u32 i = 0; i < sizeof(state); i++)
        state[i] = 0;
    for (u32 i = 0; i < sizeof(data); i++)
        data[i] = 0;
    power = 0;
    result->values[9] = (u64)state[0] | ((u64)state[1] << 8) | ((u64)state[2] << 16) |
                        ((u64)state[3] << 24);
    if (dbg6_hpm_read_port_reg(0x1a, state, sizeof(state)) == sizeof(state))
        result->values[9] = (u32)state[0] | ((u32)state[1] << 8) | ((u32)state[2] << 16) |
                            ((u32)state[3] << 24);
    result->values[10] = dbg6_hpm_read_port_reg(0x5f, data, sizeof(data));
    if (result->values[10] == sizeof(data))
        result->values[10] = (u64)data[0] | ((u64)data[1] << 8) | ((u64)data[2] << 16) |
                             ((u64)data[3] << 24) | ((u64)data[4] << 32);
    mode = 0;
    result->values[11] = dbg6_hpm_read_port_reg(0x03, (u8 *)&mode, 4);
    result->values[11] = mode;
    result->values[12] = portsc(0x400);
    result->values[13] = portsc(0x410);
    payload_stage(result, 4);
    return 0;
}
