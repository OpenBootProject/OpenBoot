/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "dbg/dbg_fbshot.h"

struct enc {
    u8 *out;
    u32 cap, len;
    u32 lit_at, lit_n; /* the open literal record: its control byte and its pixel count */
    u32 run_n;         /* the pending equal pixels, run_v each, not written yet */
    u16 run_v;
    bool full;
};

static u16 rgb565(u32 p, bool d30)
{
    if (d30) /* x2r10g10b10: the top bits of each 10-bit channel */
        return (p >> 25 & 0x1f) << 11 | (p >> 14 & 0x3f) << 5 | (p >> 5 & 0x1f);
    return (p >> 19 & 0x1f) << 11 | (p >> 10 & 0x3f) << 5 | (p >> 3 & 0x1f);
}

static bool room(struct enc *e, u32 n)
{
    if (e->cap - e->len < n)
        e->full = true;
    return !e->full;
}

static void lit_close(struct enc *e)
{
    if (e->lit_n) {
        e->out[e->lit_at] = e->lit_n - 1;
        e->lit_n = 0;
    }
}

static void lit_add(struct enc *e, u16 v)
{
    if (!room(e, e->lit_n ? 2 : 3))
        return;
    if (!e->lit_n)
        e->lit_at = e->len++;
    e->out[e->len++] = v;
    e->out[e->len++] = v >> 8;
    if (++e->lit_n == 128)
        lit_close(e);
}

static void run_flush(struct enc *e)
{
    if (e->run_n >= 2) {
        lit_close(e);
        if (room(e, 3)) {
            e->out[e->len++] = 0x80 + e->run_n - 2;
            e->out[e->len++] = e->run_v;
            e->out[e->len++] = e->run_v >> 8;
        }
    } else if (e->run_n == 1) {
        lit_add(e, e->run_v);
    }
    e->run_n = 0;
}

static void push(struct enc *e, u16 v)
{
    if (e->run_n && v == e->run_v && e->run_n < 129) {
        e->run_n++;
        return;
    }
    run_flush(e);
    e->run_v = v;
    e->run_n = 1;
}

int fbshot_encode(const struct fbshot_src *s, u32 scale, u8 *out, u32 cap, struct fbshot_out *res)
{
    struct enc e = {.out = out, .cap = cap};
    u32 row[FBSHOT_MAX_W];

    *res = (struct fbshot_out){0};
    if (scale < FBSHOT_SCALE_MIN || scale > FBSHOT_SCALE_MAX)
        return FBSHOT_ERR_GEOM;
    res->w = s->width / scale;
    res->h = s->height / scale;
    if (!res->w || !res->h || res->w > FBSHOT_MAX_W)
        return FBSHOT_ERR_GEOM;
    for (u32 y = 0; y < res->h && !e.full; y++) {
        if (s->row(s->ctx, y * scale + scale / 2, scale / 2, scale, res->w, row))
            return FBSHOT_ERR_READ;
        for (u32 x = 0; x < res->w; x++)
            push(&e, rgb565(row[x], s->depth30));
    }
    run_flush(&e);
    lit_close(&e);
    if (e.full)
        return FBSHOT_ERR_SIZE;
    res->bytes = e.len;
    return FBSHOT_OK;
}
