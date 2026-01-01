// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "result.h"

u64 payload_main(struct payload_result *result)
{
    result->magic = PAYLOAD_MAGIC;
    payload_stage(result, 1);
    result->values[0] = payload_read32(0x294600044);
    result->values[1] = payload_read32(0x294600048);
    result->values[2] = payload_read32(0x294608110);
    result->values[3] = payload_read32(0x294608114);
    result->values[4] = payload_read32(0x294b34014);
    result->values[5] = payload_read32(0x294b3402c);
    result->values[6] = payload_read32(0x294800100);
    result->values[7] = payload_read32(0x294800170);
    result->values[8] = payload_read32(0x294800174);
    result->values[9] = payload_read32(0x2948001c0);
    result->values[10] = payload_read32(0x294801000);
    result->values[11] = payload_read32(0x294801400);
    result->values[12] = payload_read32(0x294800200);
    result->values[13] = payload_read32(0x294800000);
    payload_stage(result, 2);
    return 0;
}
