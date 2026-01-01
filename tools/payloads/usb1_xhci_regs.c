// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "result.h"

#define DRD 0x2aa280000ULL

u64 payload_main(struct payload_result *result)
{
    result->magic = PAYLOAD_MAGIC;
    payload_stage(result, 1);
    u32 cap = payload_read32(DRD) & 0xff;
    u64 op = DRD + cap;
    u64 rt = DRD + (payload_read32(DRD + 0x18) & ~0x1fU);
    result->values[0] = payload_read32(op);
    result->values[1] = payload_read32(op + 4);
    result->values[2] = payload_read32(op + 8);
    result->values[3] = payload_read32(op + 0x38);
    result->values[4] = payload_read32(op + 0x30);
    result->values[5] = payload_read32(op + 0x34);
    result->values[6] = payload_read32(op + 0x18);
    result->values[7] = payload_read32(op + 0x1c);
    result->values[8] = payload_read32(op + 0x14);
    result->values[9] = payload_read32(rt + 0x28);
    result->values[10] = payload_read32(rt + 0x38);
    result->values[11] = payload_read32(rt + 0x3c);
    result->values[12] = payload_read32(rt + 0x30);
    result->values[13] = payload_read32(rt + 0x34);
    payload_stage(result, 2);
    return 0;
}
