// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "result.h"

u64 payload_main(struct payload_result *result)
{
    result->magic = PAYLOAD_MAGIC;
    payload_stage(result, 1);
    result->values[0] = payload_read32(0x2aaa80000);
    result->values[1] = payload_read32(0x2aaa80004);
    result->values[2] = payload_read32(0x2aaa80008);
    result->values[3] = payload_read32(0x2aaa80010);
    result->values[4] = payload_read32(0x2aaa80014);
    result->values[5] = payload_read32(0x2aaa8400c);
    result->values[6] = payload_read32(0x2aaa8401c);
    result->values[7] = payload_read32(0x2aaa84020);
    result->values[8] = payload_read32(0x2aa200000);
    result->values[9] = payload_read32(0x2aa200028);
    u32 caplength = payload_read32(0x2aa280000) & 0xff;
    result->values[10] = payload_read32(0x2aa280000 + caplength);
    result->values[11] = payload_read32(0x2aa280000 + caplength + 4);
    result->values[12] = payload_read32(0x2aa28c110);
    result->values[13] = payload_read32(0x2aa28c120);
    payload_stage(result, 2);
    return 0;
}
