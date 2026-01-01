// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#ifndef OPENBOOT_PAYLOAD_RESULT_H
#define OPENBOOT_PAYLOAD_RESULT_H

typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long u64;

struct payload_result {
    u64 magic;
    u64 stage;
    u64 values[14];
    char log[192];
};

#define PAYLOAD_MAGIC 0x4c59414f444c5053ULL

static void payload_stage(struct payload_result *result, u64 stage)
{
    result->stage = stage;
    asm volatile("dsb sy" ::: "memory");
}

static u32 payload_read32(u64 address)
{
    u32 value;
    asm volatile("dsb sy" ::: "memory");
    value = *(volatile u32 *)address;
    asm volatile("dsb sy" ::: "memory");
    return value;
}

static void payload_write32(u64 address, u32 value)
{
    asm volatile("dsb sy" ::: "memory");
    *(volatile u32 *)address = value;
    asm volatile("dsb sy" ::: "memory");
}

static u64 payload_read64(u64 address)
{
    u64 value;
    asm volatile("dsb sy" ::: "memory");
    value = *(volatile u64 *)address;
    asm volatile("dsb sy" ::: "memory");
    return value;
}

static void payload_write64(u64 address, u64 value)
{
    asm volatile("dsb sy" ::: "memory");
    *(volatile u64 *)address = value;
    asm volatile("dsb sy" ::: "memory");
}

#endif
