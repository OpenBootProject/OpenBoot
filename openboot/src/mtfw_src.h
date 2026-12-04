/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Where the built-in trackpad's firmware image comes from (installer plan, task 2.3): the measured install slot's trackpad blob when the boot has an authoritative slot
 * (measured, or the parent's through the forward) that carries one that validates, else the blob linked into the image (ui_mtfw.h). Pure: no MMIO, no print.
 * Owner rule: the trackpad firmware MUST load. The embedded blob is untouched and stays the fallback; a slot blob that fails any check is never used. */
#ifndef MTFW_SRC_H
#define MTFW_SRC_H
#include "types.h"
#include "obslot.h"

enum mtfw_src { MTFW_SRC_NONE, MTFW_SRC_EMBEDDED, MTFW_SRC_SLOT };

struct mtfw_sel {
    const u8 *ptr;
    u32 len;
    u32 crc32;            /* of the first len bytes: the embedded blob's build-time value, or computed here for a slot blob after its sha256 matched */
    enum mtfw_src src;
    const char *rejected; /* why a slot blob was not taken (a string literal), NULL when none was offered or it was taken */
};

/* slot: the boot's authoritative slot view, or NULL. A view with tp_size 0 offers no blob (not a rejection). A blob is taken only when tp is set, 0 < tp_size <=
 * OBSLOT_TP_MAX and the sha256 of the tp_size bytes at tp equals tp_sha256 (re-checked here although obslot_parse did it). Rejections: "no-pointer", "size", "sha256".
 * emb / emb_len / emb_crc: the linked blob (emb_len 0 = a MTFW_NONE build: src NONE when the slot gives nothing). */
void mtfw_select(struct mtfw_sel *out, const struct obslot_view *slot, const u8 *emb, u32 emb_len, u32 emb_crc);

/* The i-th little-endian 64-bit word of the selected blob, zero past len: what the upload copies into the pool (the embedded array is padded to 8 with zeros, a slot blob
 * has no padding and may be unaligned). */
u64 mtfw_word(const struct mtfw_sel *s, u32 i);

const char *mtfw_src_name(enum mtfw_src s); /* "slot" "embedded" "none" */

/* The slot of this boot (obslot_boot_get); weak default NULL, overridden in obslot_boot_hw.c. */
const struct obslot_view *mtfw_slot_view(void);

#endif
