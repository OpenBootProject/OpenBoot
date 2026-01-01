/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "el2_crumb_core.h"

static u64 rd64(const volatile u8 *p)
{
    u64 v = 0;

    for (int i = 7; i >= 0; i--)
        v = (v << 8) | p[i];
    return v;
}

static u32 rd32(const volatile u8 *p)
{
    return (u32)rd64(p) & 0xffffffffu;
}

static u32 put_str(char *line, u32 cap, u32 n, const char *s)
{
    while (*s && n + 1 < cap)
        line[n++] = *s++;
    return n;
}

static u32 put_dec(char *line, u32 cap, u32 n, u32 v)
{
    char t[11];
    int k = 0;

    do {
        t[k++] = (char)('0' + v % 10);
        v /= 10;
    } while (v && k < 11);
    while (k && n + 1 < cap)
        line[n++] = t[--k];
    return n;
}

u32 crumb_follow_next(struct crumb_follow *f, const volatile u8 *page, char *line, u32 cap)
{
    u64 next_seq;
    u32 count, best_i = 0, best_seq = 0, n;
    bool found = false;

    if (cap < 32 || rd64(page) != CRUMB_MAGIC)
        return 0;
    next_seq = rd64(page + 8);
    count = rd32(page + 0x10);
    if (count > CRUMB_MAX)
        return 0;
    if (f->any && next_seq != 0 && next_seq <= f->last_seq) { /* the driver started a new ring: begin again */
        f->last_seq = 0;
        f->any = false;
        f->restarts++;
    }
    for (u32 i = 0; i < count; i++) {
        const volatile u8 *rec = page + CRUMB_DATA + (u64)i * CRUMB_REC;
        u32 seq = rd32(rec);

        if (f->any && seq <= f->last_seq)
            continue;
        if (!found || seq < best_seq) {
            found = true;
            best_i = i;
            best_seq = seq;
        }
    }
    if (!found)
        return 0;
    {
        const volatile u8 *rec = page + CRUMB_DATA + (u64)best_i * CRUMB_REC;
        u32 len = (u32)(rd64(rec) >> 32) & 0xffffu;

        if (len > CRUMB_TEXT - 1) /* a torn or garbage record: skip it, do not stall on it */
            len = 0;
        if (f->any && best_seq > f->last_seq + 1)
            f->gaps += best_seq - f->last_seq - 1;
        n = put_str(line, cap, 0, "crumb seq=");
        n = put_dec(line, cap, n, best_seq);
        n = put_str(line, cap, n, " ");
        for (u32 k = 0; k < len && n + 2 < cap; k++) {
            u8 c = rec[8 + k];

            if (c == 0)
                break;
            line[n++] = (c < 0x20 || c == 0x7f) ? '?' : (char)c;
        }
        line[n++] = '\n';
        line[n] = 0;
        f->last_seq = best_seq;
        f->any = true;
        f->printed++;
    }
    return n;
}

u32 crumb_follow_next_isr(struct crumb_follow *f, const volatile u8 *page, char *line, u32 cap)
{
    u32 total, n;

    if (cap < 48 || rd64(page) != CRUMB_MAGIC)
        return 0;
    total = rd32(page + CRUMB_ISR_OFF);
    if (total < f->isr_last) { /* a new driver load zeroed the page */
        f->isr_last = 0;
        f->restarts++;
    }
    if (total == f->isr_last)
        return 0;
    if (total - f->isr_last > CRUMB_ISR_SLOTS) { /* the ring holds the last 14: the rest was overwritten */
        u32 lost = total - f->isr_last - CRUMB_ISR_SLOTS;

        f->isr_lost += lost;
        f->isr_last = total - CRUMB_ISR_SLOTS;
        n = put_str(line, cap, 0, "crumb isr lost=");
        n = put_dec(line, cap, n, lost);
        n = put_str(line, cap, n, " total=");
        n = put_dec(line, cap, n, total);
        line[n++] = '\n';
        line[n] = 0;
        return n;
    }
    n = f->isr_last + 1;
    {
        const volatile u8 *slot = page + CRUMB_ISR_OFF + 8 + (u64)((n - 1) % CRUMB_ISR_SLOTS) * CRUMB_ISR_SLOT;
        u32 seq = rd32(slot), k = 0;
        u32 o;

        f->isr_last = n; /* a slot that is not (yet) published as n is passed over once: no stall on a half-written one */
        if (seq != n)
            return 0;
        o = put_str(line, cap, 0, "crumb isr n=");
        o = put_dec(line, cap, o, n);
        o = put_str(line, cap, o, " ");
        for (; k < CRUMB_ISR_SLOT - 9 && o + 2 < cap; k++) {
            u8 c = slot[8 + k];

            if (c == 0)
                break;
            line[o++] = (c < 0x20 || c == 0x7f) ? '?' : (char)c;
        }
        line[o++] = '\n';
        line[o] = 0;
        return o;
    }
}
