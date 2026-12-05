// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* bridge_emit.h - writes the "bridge container": what the UMD would hand to the monitor so that a submission made on the host can be run on the M5.
 *
 * AGXRPL01 (win/gpu/agxkmd/core/agx_render_replay.h) extended as DESIGN-2 item 4: the segments are the UMD's allocations at their GPU VAs (plus the
 * application's render target as a zero segment), nrel = 0 (every address is already a GPU VA), rec = the user block of pass 0, and
 *   header flags (+0x0c) bit 0 = "submission", u32 abi_off at +0x2c, u32 abi_len at +0x30,
 *   the UNMODIFIED agx_submit blob (ABI v2) after the segment bodies, at abi_off.
 * Today's loader (agx_rpl_open) ignores flags, the reserved words and trailing bytes, so the same file is a plain replay on an old image.
 * Test tooling: lives next to the tests, not in the UMD. */
#ifndef BRIDGE_EMIT_H
#define BRIDGE_EMIT_H

#include <stddef.h>
#include <stdint.h>
#include "agxumd_gen.h"

#define BRIDGE_FLAG_SUBMISSION 1u
#define BRIDGE_ABI_OFF_WORD 0x2cu
#define BRIDGE_ABI_LEN_WORD 0x30u

/* 0 or -1.  *out is malloc'd.  Segment bytes are read through lock / unlock of the generator's allocations. */
int bridge_emit(agx_kmt *k, const agx_gen_result *res, const uint8_t *user_block, const void *abi, size_t abi_len, uint8_t **out, size_t *out_len);
/* "%08x\n" of the zlib CRC-32 of the container: the .crc sidecar the monitor's loader requires */
void bridge_crc_sidecar(const void *container, size_t len, char out[10]);

#endif
