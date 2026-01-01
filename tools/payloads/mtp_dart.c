// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "result.h"

#define DART_BASE 0x294800000ULL
#define DART_VM_BASE 0x10000004000ULL
#define PAGE 0x4000ULL

static int text_equal(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static u32 adt_u32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static u64 adt_skip(u64 offset, u32 depth)
{
    if (depth > 16)
        return 0;
    const u8 *node = (const u8 *)offset;
    u32 properties = adt_u32(node);
    u32 children = adt_u32(node + 4);
    u64 cursor = offset + 8;
    for (u32 i = 0; i < properties; i++) {
        u32 size = adt_u32((const u8 *)cursor + 32) & 0x7fffffff;
        cursor += 36 + ((size + 3) & ~3U);
    }
    for (u32 i = 0; i < children; i++) {
        cursor = adt_skip(cursor, depth + 1);
        if (!cursor)
            return 0;
    }
    return cursor;
}

static u64 adt_node(u64 offset, const char *parent, const char *target, u32 depth)
{
    if (depth > 16)
        return 0;
    const u8 *node = (const u8 *)offset;
    u32 properties = adt_u32(node);
    u32 children = adt_u32(node + 4);
    u64 cursor = offset + 8;
    const char *name = 0;
    for (u32 i = 0; i < properties; i++) {
        const char *property = (const char *)cursor;
        u32 size = adt_u32((const u8 *)cursor + 32) & 0x7fffffff;
        cursor += 36;
        if (text_equal(property, "name"))
            name = (const char *)cursor;
        cursor += (size + 3) & ~3U;
    }
    if (!name)
        return 0;
    char path[96];
    u32 at = 0;
    while (parent[at] && at < sizeof(path) - 2) {
        path[at] = parent[at];
        at++;
    }
    path[at++] = '/';
    u32 start = at;
    while (name[at - start] && at < sizeof(path) - 1) {
        path[at] = name[at - start];
        at++;
    }
    path[at] = 0;
    if (text_equal(path, target))
        return offset;
    for (u32 i = 0; i < children; i++) {
        u64 found = adt_node(cursor, path, target, depth + 1);
        if (found)
            return found;
        cursor = adt_skip(cursor, depth + 1);
        if (!cursor)
            return 0;
    }
    return 0;
}

static u64 find_mtp(u64 root)
{
    return adt_node(root, "", "/device-tree/arm-io/mtp", 0);
}

static const u8 *adt_property(u64 offset, const char *wanted, u32 *length)
{
    const u8 *node = (const u8 *)offset;
    u32 properties = adt_u32(node);
    u64 cursor = offset + 8;
    for (u32 i = 0; i < properties; i++) {
        const char *name = (const char *)cursor;
        u32 size = adt_u32((const u8 *)cursor + 32) & 0x7fffffff;
        cursor += 36;
        if (text_equal(name, wanted)) {
            *length = size;
            return (const u8 *)cursor;
        }
        cursor += (size + 3) & ~3U;
    }
    return 0;
}

static void cache_clean(u64 address, u64 size)
{
    for (u64 at = address; at < address + size; at += 64)
        asm volatile("dc civac, %0" ::"r"(at) : "memory");
    asm volatile("dsb sy" ::: "memory");
}

static u64 pte(u64 pa)
{
    return ((pa >> 4) & 0x3ffffffc00ULL) | 1;
}

static u64 fail(struct payload_result *result, u64 stage, u64 value)
{
    result->values[13] = value;
    payload_stage(result, stage);
    return stage;
}

u64 payload_main(struct payload_result *result, u8 *workspace, u64 adt)
{
    result->magic = PAYLOAD_MAGIC;
    payload_stage(result, 1);
    result->values[0] = payload_read32(DART_BASE + 0x200);
    if (result->values[0] & 1)
        return fail(result, 0x11, result->values[0]);

    u64 mtp = find_mtp(adt);
    if (!mtp)
        return fail(result, 0x12, adt);
    u32 length = 0;
    const u8 *ranges = adt_property(mtp, "segment-ranges", &length);
    if (!ranges || length != 96)
        return fail(result, 0x13, length);
    payload_stage(result, 2);

    u64 *root = (u64 *)workspace;
    u64 *fw_l2 = (u64 *)(workspace + PAGE);
    u64 *fw_l1 = (u64 *)(workspace + 2 * PAGE);
    u64 *pool_l2 = (u64 *)(workspace + 3 * PAGE);
    u64 *pool_l1 = (u64 *)(workspace + 4 * PAGE);
    root[0] = pte((u64)fw_l2);
    fw_l2[0] = pte((u64)fw_l1);
    root[(DART_VM_BASE >> 36) & 0x7ff] = pte((u64)pool_l2);
    pool_l2[(DART_VM_BASE >> 25) & 0x7ff] = pte((u64)pool_l1);
    u32 mapped = 0;
    for (u32 segment = 0; segment < 3;) {
        const u8 *range = ranges + segment * 32;
        u64 pa = payload_read64((u64)range);
        u64 iova = payload_read64((u64)range + 8);
        u64 end_pa = pa + (payload_read64((u64)range + 24) & 0xffffffff);
        u64 end_iova = iova + (end_pa - pa);
        result->values[3 + segment * 2] = pa;
        result->values[4 + segment * 2] = iova | ((end_pa - pa) << 32);
        while (++segment < 3) {
            range = ranges + segment * 32;
            u64 next_pa = payload_read64((u64)range);
            u64 next_iova = payload_read64((u64)range + 8);
            if (next_pa != end_pa || next_iova != end_iova)
                break;
            end_pa = next_pa + (payload_read64((u64)range + 24) & 0xffffffff);
            end_iova = next_iova + (end_pa - next_pa);
        }
        u64 size = (end_pa - pa + PAGE - 1) & ~(PAGE - 1);
        if ((pa | iova) & (PAGE - 1)) {
            result->values[13] = iova;
            continue;
        }
        for (u64 offset = 0; offset < size; offset += PAGE) {
            u32 index = ((iova + offset) >> 14) & 0x7ff;
            fw_l1[index] = pte(pa + offset);
            mapped++;
        }
    }
    for (u32 page = 0; page < 16; page++) {
        u32 index = ((DART_VM_BASE + page * PAGE) >> 14) & 0x7ff;
        pool_l1[index] = pte((u64)workspace + 0x20000 + page * PAGE);
        mapped++;
    }
    cache_clean((u64)workspace, 0x60000);
    payload_stage(result, 3);

    payload_write32(DART_BASE + 0xc00, 1);
    payload_write32(DART_BASE + 0x1400, 1 | ((((u64)root >> 14) & 0xfffffffULL) << 2));
    payload_write32(DART_BASE + 0x1000, 9);
    payload_write32(DART_BASE + 0x80, 0x100);
    for (u32 wait = 0; wait < 100000; wait++) {
        if (!(payload_read32(DART_BASE + 0x80) & 0x80000000))
            break;
        if (wait == 99999)
            return fail(result, 0x20, payload_read32(DART_BASE + 0x80));
    }
    result->values[9] = mapped;
    result->values[10] = payload_read32(DART_BASE + 0x1400);
    result->values[11] = payload_read32(DART_BASE + 0x1000);
    if (!(result->values[10] & 1) || !(result->values[11] & 1))
        return fail(result, 0x21, result->values[10] | (result->values[11] << 32));
    result->values[12] = (u64)workspace + 0x20000;
    payload_stage(result, 4);
    return 0;
}
