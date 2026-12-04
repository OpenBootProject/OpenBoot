/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The source of the trackpad firmware image (mtfw_src.h). */
#include "mtfw_src.h"
#include "sha256.h"
#include <string.h>
#include "dbg/dbg_util.h"

__attribute__((weak)) const struct obslot_view *mtfw_slot_view(void)
{
    return NULL;
}

const char *mtfw_src_name(enum mtfw_src s)
{
    return s == MTFW_SRC_SLOT ? "slot" : s == MTFW_SRC_EMBEDDED ? "embedded" : "none";
}

void mtfw_select(struct mtfw_sel *out, const struct obslot_view *slot, const u8 *emb, u32 emb_len, u32 emb_crc)
{
    u8 sha[32];

    out->ptr = emb;
    out->len = emb_len;
    out->crc32 = emb_crc;
    out->src = emb_len ? MTFW_SRC_EMBEDDED : MTFW_SRC_NONE;
    out->rejected = NULL;
    if (!slot || !slot->tp_size)
        return;
    if (!slot->tp) {
        out->rejected = "no-pointer";
        return;
    }
    if (slot->tp_size > OBSLOT_TP_MAX) {
        out->rejected = "size";
        return;
    }
    sha256(slot->tp, slot->tp_size, sha);
    if (memcmp(sha, slot->tp_sha256, 32)) {
        out->rejected = "sha256";
        return;
    }
    out->ptr = slot->tp;
    out->len = slot->tp_size;
    out->crc32 = dbg_crc32(0, slot->tp, slot->tp_size);
    out->src = MTFW_SRC_SLOT;
}

u64 mtfw_word(const struct mtfw_sel *s, u32 i)
{
    u64 w = 0;
    u64 off = (u64)i * 8;

    if (off < s->len) {
        u32 n = s->len - (u32)off < 8 ? s->len - (u32)off : 8;

        memcpy(&w, s->ptr + off, n); /* little endian target and host: the first byte is the low byte */
    }
    return w;
}
