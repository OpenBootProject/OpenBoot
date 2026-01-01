/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "earlybuf.h"
#include "string.h"

void earlybuf_init(struct earlybuf *b)
{
    if (b) {
        b->len = 0;
        b->dropped = 0;
    }
}

void earlybuf_put(struct earlybuf *b, const void *p, size_t n)
{
    size_t room, take;

    if (!b || !p || !n)
        return;
    room = b->len < EARLYBUF_SIZE ? EARLYBUF_SIZE - b->len : 0;
    take = n < room ? n : room;
    memcpy(b->data + b->len, p, take);
    b->len += (u32)take;
    if (n > take) {
        size_t lost = n - take;

        b->dropped = lost > 0xffffffffu - b->dropped ? 0xffffffffu : b->dropped + (u32)lost;
    }
}

size_t earlybuf_drain(struct earlybuf *b, void (*sink)(const void *p, size_t n))
{
    static const char head[] = "[early console: ";
    static const char tail[] = " bytes dropped]\n";
    char notice[sizeof head + 10 + sizeof tail];
    char digits[10];
    size_t kept, nl = 0, nd = 0;
    u32 lost, v;
    char copy[EARLYBUF_SIZE];

    if (!b || !sink)
        return 0;
    kept = b->len;
    lost = b->dropped;
    memcpy(copy, b->data, kept);
    b->len = 0;
    b->dropped = 0;
    if (kept)
        sink(copy, kept);
    if (lost) {
        for (v = lost; v; v /= 10)
            digits[nd++] = (char)('0' + v % 10);
        memcpy(notice, head, sizeof head - 1);
        nl = sizeof head - 1;
        while (nd)
            notice[nl++] = digits[--nd];
        memcpy(notice + nl, tail, sizeof tail - 1);
        nl += sizeof tail - 1;
        sink(notice, nl);
    }
    return kept;
}
