/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* SMC message codec (smc_proto.h). Pure. */

#include "smc_proto.h"

u32 smc_fourcc(const char k[4])
{
    return (u32)(u8)k[0] << 24 | (u32)(u8)k[1] << 16 | (u32)(u8)k[2] << 8 | (u32)(u8)k[3];
}

void smc_fourcc_str(u32 key, char out[5])
{
    for (u32 i = 0; i < 4; i++) {
        u8 b = (u8)(key >> (24 - 8 * i));
        out[i] = (b >= 0x20 && b <= 0x7e) ? (char)b : '?';
    }
    out[4] = 0;
}

bool smc_op_allowed(u8 op)
{
    return op == SMC_OP_READ_KEY || op == SMC_OP_GET_KEY_BY_INDEX || op == SMC_OP_GET_KEY_INFO;
}

int smc_enc_read_key(u32 key, u8 size, u64 *cmd)
{
    if (size < 1 || size > 120)
        return SMC_PROTO_EINVAL;
    *cmd = SMC_OP_READ_KEY | (u64)size << 16 | (u64)key << 32;
    return 0;
}

int smc_enc_get_key_by_index(u32 index, u64 *cmd)
{
    *cmd = SMC_OP_GET_KEY_BY_INDEX | (u64)index << 32;
    return 0;
}

int smc_enc_get_key_info(u32 key, u64 *cmd)
{
    *cmd = SMC_OP_GET_KEY_INFO | (u64)key << 32;
    return 0;
}

u64 smc_with_id(u64 cmd, u8 id)
{
    return (cmd & ~0xf000ULL) | (u64)(id & 0xf) << 12;
}

void smc_dec_reply(u64 msg, struct smc_reply *r)
{
    r->result = (u8)msg;
    r->id = (u8)((msg >> 12) & 0xf);
    r->size_raw = (u16)(msg >> 16);
    r->value = (u32)(msg >> 32);
}

bool smc_reply_is_notification(const struct smc_reply *r)
{
    return r->result == SMC_RESULT_NOTIFICATION;
}

u32 smc_key_from_index_value(u32 value)
{
    return value >> 24 | (value >> 8 & 0xff00u) | (value << 8 & 0xff0000u) | value << 24;
}

void smc_small_data(u32 value, u8 size, u8 out[4])
{
    u8 n = size < 4 ? size : 4;
    for (u8 i = 0; i < n; i++)
        out[i] = (u8)(value >> (8 * i));
}

u8 smc_reply_len(const struct smc_reply *r)
{
    return (u8)r->size_raw;
}
