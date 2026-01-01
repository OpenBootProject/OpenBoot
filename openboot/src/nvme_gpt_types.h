/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The GPT facts the window rules share (nvme_med_guard.c: med_window_check; nvme_derive.c: derive_window): the four Windows partition types
 * and the entry tests. Pure inline code, no state. */

#ifndef NVME_GPT_TYPES_H
#define NVME_GPT_TYPES_H

#include "types.h"
#include "string.h"
#include "nvme_gpt.h"

#define GPT_N_WIN_TYPES 4

/* ESP, MSR, Basic Data, Recovery: GPT type GUIDs in the on-disk byte order (first three fields little endian) */
static const u8 GPT_WIN_TYPE[GPT_N_WIN_TYPES][16] = {
    {0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11, 0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b},
    {0x16, 0xe3, 0xc9, 0xe3, 0x5c, 0x0b, 0xb8, 0x4d, 0x81, 0x7d, 0xf9, 0x2d, 0xf0, 0x02, 0x15, 0xae},
    {0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44, 0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7},
    {0xa4, 0xbb, 0x94, 0xde, 0xd1, 0x06, 0x40, 0x4d, 0xa1, 0x6a, 0xbf, 0xd5, 0x01, 0x79, 0xd6, 0xac},
};

static inline bool gpt_entry_used(const struct gpt_entry *e)
{
    for (int k = 0; k < 16; k++)
        if (e->type[k])
            return true;
    return false;
}

/* a used entry with a usable range lying wholly in [first, last] */
static inline bool gpt_entry_inside(const struct gpt_entry *e, u64 first, u64 last)
{
    return e->first <= e->last && e->first >= first && e->last <= last;
}

static inline bool gpt_entry_win_type(const struct gpt_entry *e)
{
    for (u32 t = 0; t < GPT_N_WIN_TYPES; t++)
        if (!memcmp(e->type, GPT_WIN_TYPE[t], 16))
            return true;
    return false;
}

/* the 128 on-disk bytes of an entry, as parse_array took them apart */
static inline void gpt_entry_pack(u8 out[128], const struct gpt_entry *e)
{
    memcpy(out, e->type, 16);
    memcpy(out + 16, e->uniq, 16);
    for (int i = 0; i < 8; i++) {
        out[32 + i] = (u8)(e->first >> (8 * i));
        out[40 + i] = (u8)(e->last >> (8 * i));
        out[48 + i] = (u8)(e->attr >> (8 * i));
    }
    memcpy(out + 56, e->name, 72);
}

#endif
