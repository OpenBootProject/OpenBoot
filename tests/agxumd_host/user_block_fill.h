// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Test helpers for user blocks that agx_submit_validate accepts (they are built from the tables of agx_user_block.h / agx_user_seen.h, so a regenerated table follows).
 *  ub_fill_seen_ref: every word that is neither an address word nor must-be-zero gets its value from ONE captured scene (AGX_USER_SEEN_REF_TABLE: 64 x 64, one layer, one sample);
 *  ub_fill_valid:    a whole block: zero, the seen words from the reference, every address word that zero is refused in names addr, the stream word names stream.
 * Not a scene: nothing renders from ub_fill_valid. Includes are relative to this file so that the other test directories can use it. */
#ifndef USER_BLOCK_FILL_H
#define USER_BLOCK_FILL_H
#include <string.h>
#include "../../win/gpu/agxumd/agx_submit_abi.h"
#include "../../win/gpu/agxumd/agx_user_seen.h"

static inline void ub_fill_seen_ref(uint8_t *u)
{
    static const uint16_t off[] = { AGX_USER_SEEN_OFF_TABLE };
    static const uint64_t ref[] = { AGX_USER_SEEN_REF_TABLE };

    for (unsigned i = 0; i < AGX_USER_SEEN_WORD_COUNT; i++)
        memcpy(u + off[i], &ref[i], 8);
    {   /* the three size words are not on the list (agx_submit_abi.c): the 64 x 64 reference scene's values; the descriptor of the record must say 64 x 64 */
        const uint64_t wh = 64ull | 64ull << 32, zls = 63ull | 63ull << 16;

        memcpy(u + AGX_USER_OFF_RENDER_WIDTH, &wh, 8);
        memcpy(u + AGX_USER_OFF_TARGET_WIDTH, &wh, 8);
        memcpy(u + 0x3e0, &zls, 8);
    }
}

/* the three size words for a w x h target (the validator holds them to the record's descriptor) */
static inline void ub_fill_size(uint8_t *u, uint32_t w, uint32_t h)
{
    const uint64_t wh = (uint64_t)w | (uint64_t)h << 32, zls = (uint64_t)(w - 1) | (uint64_t)(h - 1) << 16;

    memcpy(u + AGX_USER_OFF_RENDER_WIDTH, &wh, 8);
    memcpy(u + AGX_USER_OFF_TARGET_WIDTH, &wh, 8);
    memcpy(u + 0x3e0, &zls, 8);
}

static inline void ub_fill_valid(uint8_t *u, uint64_t stream, uint64_t addr)
{
    static const uint16_t tab[] = { AGX_USER_ADDR_WORD_TABLE };
    static const uint8_t zok[] = { AGX_USER_ADDR_ZERO_OK_TABLE };

    memset(u, 0, AGX_USER_BLOCK_BYTES);
    ub_fill_seen_ref(u);
    for (unsigned i = 0; i < AGX_USER_ADDR_WORD_COUNT; i++)
        if (!zok[i])
            memcpy(u + tab[i], &addr, 8);
    memcpy(u + AGX_USER_OFF_STREAM_VA, &stream, 8);
}
#endif
