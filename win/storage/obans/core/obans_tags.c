/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obans tags: guest slot t of the vANS IO queue is the tag, lowest free first. The bitmap changes by OBANS_CAS64 / OBANS_AND64 only, so a tag can be
 * taken by a submitter that holds no lock while a completion frees another (obans_os.h). */
#include "obans.h"

int obans_tag_get_below(struct obans *a, u32 limit)
{
    if (limit > a->tags)
        limit = a->tags;
    for (u32 tries = 0; tries < 64; tries++) { /* a lost CAS means another processor took a tag: bounded, a caller that loses 64 times answers BUSY */
        bool lost = false;
        for (u32 w = 0; w * 64u < limit && !lost; w++) {
            u32 end = limit - w * 64u < 64u ? limit - w * 64u : 64u;
            u64 used = *(volatile u64 *)&a->used[w];
            u32 b = 0;
            while (b < end && (used >> b & 1))
                b++;
            if (b >= end)
                continue; /* this word is full: the next one */
            if (OBANS_CAS64(&a->used[w], used, used | 1ull << b))
                return (int)(w * 64u + b);
            lost = true;
        }
        if (!lost)
            return -1;
    }
    return -1;
}

int obans_tag_get(struct obans *a)
{
    return obans_tag_get_below(a, a->tags);
}

void obans_tag_put(struct obans *a, u32 t)
{
    a->t[t].state = OBANS_T_FREE; /* before the bit: whoever takes the tag next finds it free */
    OBANS_AND64(&a->used[t >> 6], ~(1ull << (t & 63u)));
}
