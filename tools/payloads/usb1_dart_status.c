// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "result.h"

#define DART 0x2aaf80000ULL
#define DRD 0x2aa280000ULL
#define IOVA 0x10000004000ULL

u64 payload_main(struct payload_result *result)
{
    result->magic = PAYLOAD_MAGIC;
    payload_stage(result, 1);
    result->values[0] = payload_read32(DART + 0x100);
    result->values[1] = payload_read32(DART + 0x170);
    result->values[2] = payload_read32(DART + 0x174);
    result->values[3] = payload_read32(DART + 0x1c0);
    result->values[4] = payload_read32(DART + 0x200);
    result->values[5] = payload_read32(DART + 0x1004);
    u32 ttbr = payload_read32(DART + 0x1404);
    result->values[6] = ttbr;
    result->values[7] = payload_read32(DART + 0x80);
    u32 caplength = payload_read32(DRD) & 0xff;
    result->values[8] = payload_read32(DRD + caplength);
    result->values[9] = payload_read32(DRD + caplength + 4);
    u64 root = ((u64)(ttbr >> 2) & 0xfffffffULL) << 14;
    u64 l2 = payload_read64(root + ((IOVA >> 36) & 0x7ff) * 8);
    result->values[10] = l2;
    u64 l1 = ((l2 >> 10) & 0x3fffffffULL) << 14;
    u64 leaf = payload_read64(l1 + ((IOVA >> 25) & 0x7ff) * 8);
    result->values[11] = leaf;
    u64 page = ((leaf >> 10) & 0x3fffffffULL) << 14;
    result->values[12] = payload_read64(page + ((IOVA >> 14) & 0x7ff) * 8);
    result->values[13] = root;
    payload_stage(result, 2);
    return 0;
}
