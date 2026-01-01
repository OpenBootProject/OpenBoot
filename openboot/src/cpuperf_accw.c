/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* ACC counter-bank witness decode; see cpuperf_accw.h for labels. Pure, no libc. */
#include "cpuperf_accw.h"

u32 accw_n_limit(u32 complex)
{
    if (complex < 2)
        return 20;
    return complex == 2 ? 22 : 0;
}

u64 accw_pa(u32 complex, bool bank1, u32 n)
{
    if (complex >= ACCW_NCOMPLEX || n >= accw_n_limit(complex))
        return 0;
    return 0x210e20000ULL + (u64)complex * 0x1000000ULL + (bank1 ? ACCW_BANK1_OFF : ACCW_BANK0_OFF) + 8ULL * n;
}

struct accw_result accw_decode(u32 complex, const u64 *before, const u64 *after, u32 count)
{
    struct accw_result r = {ACCW_BAD_ARGS, 0, 0, 0};
    if (!before || !after || count == 0 || count > accw_n_limit(complex))
        return r;
    u32 ngrown = 0, first = 0;
    for (u32 i = 0; i < count; i++) {
        if (after[i] < before[i]) {
            r.rc = ACCW_BACKWARDS;
            r.n = i;
            r.grown_mask = 0;
            r.delta = 0;
            return r;
        }
        if (after[i] > before[i]) {
            if (ngrown++ == 0)
                first = i;
            r.grown_mask |= 1u << i; /* count <= 22 */
        }
    }
    r.rc = ngrown == 0 ? ACCW_NONE : ngrown == 1 ? ACCW_ONE : ACCW_SEVERAL;
    if (r.rc == ACCW_ONE) {
        r.n = first;
        r.delta = after[first] - before[first];
    }
    return r;
}

struct wbuf {
    char *b;
    size_t cap, len;
};

static void wput(struct wbuf *w, char c)
{
    if (w->cap && w->len + 1 < w->cap)
        w->b[w->len] = c;
    w->len++;
}

static void wstr(struct wbuf *w, const char *s)
{
    while (*s)
        wput(w, *s++);
}

static void wdec(struct wbuf *w, u64 v)
{
    char t[20];
    u32 n = 0;
    do {
        t[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n)
        wput(w, t[--n]);
}

static void whex(struct wbuf *w, u64 v)
{
    char t[16];
    u32 n = 0;
    do {
        t[n++] = "0123456789abcdef"[v & 15];
        v >>= 4;
    } while (v);
    while (n)
        wput(w, t[--n]);
}

size_t accw_format(u32 complex, const struct accw_result *r, char *buf, size_t cap)
{
    struct wbuf w = {buf, cap, 0};
    wstr(&w, "accw c");
    wdec(&w, complex);
    switch (r->rc) {
    case ACCW_ONE:
        wstr(&w, " one n=");
        wdec(&w, r->n);
        wstr(&w, " psc=");
        wdec(&w, r->n);
        wstr(&w, " delta=");
        wdec(&w, r->delta);
        break;
    case ACCW_NONE:
        wstr(&w, " none");
        break;
    case ACCW_SEVERAL:
        wstr(&w, " several mask=0x");
        whex(&w, r->grown_mask);
        break;
    case ACCW_BACKWARDS:
        wstr(&w, " backwards n=");
        wdec(&w, r->n);
        break;
    default:
        wstr(&w, " bad-args");
        break;
    }
    if (cap) {
        size_t end = w.len < cap ? w.len : cap - 1;
        buf[end] = 0;
        return end;
    }
    return 0;
}
