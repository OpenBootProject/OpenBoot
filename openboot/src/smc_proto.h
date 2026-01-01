/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* SMC message codec: encode of the read-only requests (READ_KEY, GET_KEY_BY_INDEX,
 * GET_KEY_INFO), reply decode, FourCC helpers. Pure: types.h only, no clock, no MMIO.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC
 * with EL2-backed registers), later a native Windows driver.
 *
 * Layout (PROVEN, design D§5.1.1; m1n1 fw/smc.py:9-53):
 *   read key    0x10 | id << 12 | size << 16 | key << 32
 *   by index    0x12 | id << 12 | index << 32
 *   key info    0x13 | id << 12 | key << 32
 * Reply: result [7:0], id [15:12], size_raw [31:16] (logged only), value [63:32].
 * WRITE_KEY, RW_KEY and INITIALIZE have no encoder here on purpose.
 * The upper bound 120 for a read size (zETM) is a design choice; the shmem is one 16 KiB page
 * (smc_session.h), so reads over 4 bytes (shmem) need the caller to check shmem bounds. */
#ifndef SMC_PROTO_H
#define SMC_PROTO_H

#include "types.h"

#define SMC_OP_READ_KEY         0x10 /* PROVEN openboot/src/smc.c:10; m1n1 fw/smc.py:9-53 */
#define SMC_OP_GET_KEY_BY_INDEX 0x12
#define SMC_OP_GET_KEY_INFO     0x13
#define SMC_RESULT_NOTIFICATION 0x18 /* a reply RESULT, never sent */
#define SMC_PROTO_EINVAL (-22)

u32 smc_fourcc(const char k[4]);
void smc_fourcc_str(u32 key, char out[5]);
bool smc_op_allowed(u8 op);
int smc_enc_read_key(u32 key, u8 size, u64 *cmd);
int smc_enc_get_key_by_index(u32 index, u64 *cmd);
int smc_enc_get_key_info(u32 key, u64 *cmd);
u64 smc_with_id(u64 cmd, u8 id);

struct smc_reply {
    u8 result;
    u8 id;
    u16 size_raw;
    u32 value;
};

void smc_dec_reply(u64 msg, struct smc_reply *r);
bool smc_reply_is_notification(const struct smc_reply *r);
u32 smc_key_from_index_value(u32 value);
void smc_small_data(u32 value, u8 size, u8 out[4]);
/* The reply's bits 23:16 are the data length the SMC returns: PROVEN, macOS AppleSMCKeysEndpoint
 * _keyEndpointHandler (kext code) L262-268 stores bits 31:16 at this+0x624 and _readKeyGated (kext code)
 * L49-58 uses its low byte as the copy length (longer than the request -> 0x87, nothing copied). */
u8 smc_reply_len(const struct smc_reply *r); /* (u8)r->size_raw */

#endif
