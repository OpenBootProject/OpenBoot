// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "result.h"

u64 payload_main(struct payload_result *result, u64 workspace, u64 adt, u64 address)
{
    (void)workspace;
    (void)adt;
    result->magic = PAYLOAD_MAGIC;
    payload_stage(result, 1);
    const u8 *source = (const u8 *)address;
    for (u32 i = 0; i < 14; i++)
        result->values[i] = payload_read64(address + i * 8);
    for (u32 i = 0; i < sizeof(result->log); i++)
        result->log[i] = source[i];
    result->log[sizeof(result->log) - 1] = 0;
    payload_stage(result, 2);
    return 0;
}
