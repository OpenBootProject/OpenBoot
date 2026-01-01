/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obans PRPs (design 6.3). A scatter list becomes PRPs directly when its first element may start at any 4-byte offset and every
 * later element starts on a page, and every element but the last ends on a page. Anything else goes through the bounce buffer. */
#include "obans.h"

#define PG 4096u

/* the effective length of element i of a transfer of bytes: the list may be longer than the transfer, never shorter */
static u32 elen(const struct obans_sg *sg, u32 i, u32 *left)
{
    u32 n = sg[i].len < *left ? sg[i].len : *left;
    *left -= n;
    return n;
}

bool obans_prp_direct_ok(const struct obans_sg *sg, u32 n_sg, u32 bytes)
{
    u32 left = bytes, first = 1;
    u64 prev_end = 0;
    for (u32 i = 0; i < n_sg && left; i++) {
        u32 n = elen(sg, i, &left);
        if (!n)
            continue;
        if (first) {
            if (sg[i].pa & 3)
                return false;
            first = 0;
        } else if (sg[i].pa & (PG - 1) || prev_end & (PG - 1)) { /* a later element starts on a page, and so does the one before it ends */
            return false;
        }
        prev_end = sg[i].pa + n;
    }
    return left == 0 && !first;
}

static void put64(u8 *p, u64 v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (u8)(v >> (8 * i));
}

void obans_prp_fill(const struct obans_sg *sg, u32 n_sg, u32 bytes, u64 list_pa, u8 *list, u64 *prp1, u64 *prp2)
{
    u32 left = bytes, np = 0;
    u64 second = 0;
    *prp1 = 0;
    *prp2 = 0;
    for (u32 i = 0; i < n_sg && left; i++) {
        u32 n = elen(sg, i, &left);
        u64 pa = sg[i].pa, end = sg[i].pa + n;
        if (!n)
            continue;
        if (!np) { /* page 0 holds the offset */
            *prp1 = pa;
            np = 1;
            pa = (pa & ~(u64)(PG - 1)) + PG;
        }
        for (; pa < end; pa += PG) { /* the list holds the pages from the second on */
            if (np == 1)
                second = pa;
            put64(list + 8 * (np - 1), pa);
            np++;
        }
    }
    if (np == 2)
        *prp2 = second;
    else if (np > 2)
        *prp2 = list_pa;
}
