// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* rpl2bridge.h - turn an EXISTING agxgen / capture replay set (AGXRPL01 .rpl) into a bridge container (bridge_emit.h): the segments at their final VAs with the
 * relocation sites applied (the core's pure agx_rpl_apply against the staging-arena plan, i.e. the VAs the monitor stages them at), nrel = 0, rec = the set's own user
 * block, header flags bit 0 = "submission", abi_off / abi_len = one ABI v2 blob built with the UMD's builder (agx_submit_begin / _add_render / _finish) from the set's user
 * block and its render-target segment.
 *
 * Nothing is guessed: what the set does not say is listed in r2b_info.notes (AGX UNRESOLVED(...)).  What the blob would be refused for is reported with the exact word:
 * the validator is never loosened (agx_submit_validate: address words in the user half, must-be-zero words, the allow-list of values generated from 475 sets) and the
 * core's own staged-memory checks (agx_gpu_submit.c: every range of the record, every non-zero address word of the user block) are repeated here (r2b_check).
 * Test tooling: lives next to the tests, not in the UMD. */
#ifndef RPL2BRIDGE_H
#define RPL2BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#define R2B_FILE_MAX 0x100000u /* AGX_RPLF_MAX, the monitor's load buffer (openboot/src/agx_rplfile.h) */

struct r2b_info {
    uint32_t set_len, out_len, abi_off, abi_len, nseg, nrel_applied, relocs, unresolved, bad_sites;
    uint32_t width, height, tile_w, tile_h;
    uint64_t rt_va, rt_size, stream_va, stream_size, shaders_va, shaders_size;
    unsigned layout;      /* AGX_LAYOUT_* chosen */
    char notes[1024];     /* one line per thing the set does not say */
};

/* The parts of the ABI v2 record head that are the generator's POLICY and not facts of the set's memory (a set cannot say them): load action, clear colour, the state and the
 * shaders range.  rpl2bridge derives conservative values itself (LOAD, no state range, the largest code-heap segment); the parity gate hands the UMD generator's own choice in
 * so that the whole container can be compared byte for byte (everything else in the head comes from the set's user block and segments either way). */
struct r2b_head_hints {
    uint32_t load_action;
    uint32_t clear_rgba[4];            /* float bits */
    uint64_t state_va, shaders_va;
    uint32_t state_size, shaders_size;
    uint32_t target_format;            /* AGX_FMT_* of the target, 0 = RGBA8 (agx-rtsize) */
    int own_buffer_ok;                 /* a set outside the arena windows is converted too (the monitor stages it in its own buffer, one replay per boot) */
    /* P9HANG round 13 (replay of a two-record macOS job, tools/agxcap/gen_job.py): */
    int set_policy;                    /* 1 = keep the policy rpl2bridge derives from the set (load_action .. shaders above are ignored); only the fields below are used */
    uint64_t rt_va;                    /* rt_size != 0: the target of the (last) pass is [rt_va, +rt_size) when the set has no kind-2 segment (the core then checks only that it is staged) */
    uint32_t rt_size;
    const uint8_t *pre_rec;            /* non-NULL: one more render record BEFORE the set's own, with this user block (AGX_USER_BLOCK_BYTES, used as is: no relocation) */
    uint64_t pre_rt_va;                /* its target */
    uint32_t pre_rt_size;
    int any_value;                     /* validate with AGX_SUBMIT_LIM_REPLAY (the KMD's file render job does: macOS identifiers are on no captured-values list) */
};

/* 0 = container made (*out malloc'd).  Negative = refused, err names the reason (segment index, user-block word offset, limit and overshoot).
 * The container is only handed out when r2b_check passes on it. */
int r2b_convert(const uint8_t *set, size_t set_len, uint8_t **out, size_t *out_len, struct r2b_info *info, char *err, size_t errcap);
/* the same with the head policy of the caller (hints may be NULL = r2b_convert) */
int r2b_convert_ex(const uint8_t *set, size_t set_len, const struct r2b_head_hints *hints, uint8_t **out, size_t *out_len, struct r2b_info *info, char *err, size_t errcap);

/* Everything the monitor and the core check, on the host: header / flags / abi bounds / file limit / nrel 0 / segment count / arena windows, agx_submit_validate with
 * the monitor's limits ({0, 2^41, 2^40, 8, size of 8 passes}), then the core's staged-memory checks.  0 or negative with the reason in err. */
int r2b_check(const uint8_t *cont, size_t len, char *err, size_t errcap);

/* the user-block words the validator would refuse, named: offset, value, rule (reads the generated tables again, decides nothing). Returns how many words; text in out (at most 12 listed) */
unsigned r2b_explain_user(const uint8_t *user, uint64_t user_va_max, char *out, size_t cap);

/* zlib CRC-32 as "%08x\n" (the .crc sidecar) */
void r2b_crc_sidecar(const void *data, size_t len, char out[10]);
uint32_t r2b_crc32(const void *data, size_t len);

#endif
