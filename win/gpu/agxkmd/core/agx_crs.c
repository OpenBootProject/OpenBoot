/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The compact resource-list records: see agx_crs.h. */
#include <string.h>
#include "agx_crs.h"

struct out {
    char *b;
    size_t cap, len; /* cap includes the NUL */
};

static int put_c(struct out *o, char c)
{
    if (o->len + 1 >= o->cap)
        return 0;
    o->b[o->len++] = c;
    o->b[o->len] = 0;
    return 1;
}

static int put_s(struct out *o, const char *s)
{
    size_t n = strlen(s);

    if (o->len + n + 1 > o->cap)
        return 0;
    memcpy(o->b + o->len, s, n + 1);
    o->len += n;
    return 1;
}

static int put_num(struct out *o, uint64_t v, int hex)
{
    char t[24];
    unsigned n = 0;
    const unsigned base = hex ? 16u : 10u;

    if (hex && !put_s(o, "0x"))
        return 0;
    do {
        unsigned d = (unsigned)(v % base);

        t[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        v /= base;
    } while (v != 0);
    while (n)
        if (!put_c(o, t[--n]))
            return 0;
    return 1;
}

/* a value printed as `tr` or `tr/raw` */
static int put_pair(struct out *o, uint64_t tr, uint64_t raw, int hex)
{
    if (!put_num(o, tr, hex))
        return 0;
    if (tr != raw)
        return put_c(o, '/') && put_num(o, raw, hex);
    return 1;
}

static int put_item(struct out *o, unsigned k, const struct agx_crs_pair *p)
{
    const struct agx_crs_res *t = &p->tr, *r = &p->raw;

    if (t->type == AGX_CRS_MEMORY) {
        return put_c(o, 'M') && put_num(o, k, 0) && put_c(o, ' ') && put_pair(o, t->start, r->start, 1) && put_c(o, '+') && put_pair(o, t->len, r->len, 1);
    } else if (t->type == AGX_CRS_INTERRUPT) {
        return put_c(o, 'I') && put_num(o, k, 0) && put_s(o, " v") && put_pair(o, t->vector, r->vector, 0) && put_s(o, " L") && put_pair(o, t->level, r->level, 0) && put_s(o, " a") &&
               put_pair(o, t->affinity, r->affinity, 1) && put_s(o, " f") && put_pair(o, t->flags, r->flags, 1) && put_s(o, " s") && put_pair(o, t->share, r->share, 0) && put_s(o, " g") &&
               put_pair(o, t->group, r->group, 0);
    }
    return put_c(o, 'X') && put_num(o, k, 0) && put_s(o, " t") && put_pair(o, t->type, r->type, 0);
}

unsigned agx_crs_format(const struct agx_crs_pair *p, unsigned n, const char *tag, char rec[][AGX_CRS_REC], unsigned maxrec)
{
    unsigned nrec = 0, k = 0;

    if (n == 0 || maxrec == 0)
        return 0;
    while (k < n && nrec < maxrec) {
        struct out o = {rec[nrec], AGX_CRS_REC, 0};
        unsigned first = k;

        o.b[0] = 0;
        (void)put_s(&o, "agxsys: crs ");
        (void)put_s(&o, tag);
        (void)put_c(&o, ' ');
        for (; k < n; k++) {
            struct out save = o;
            int ok;

            if (k != first && !put_c(&o, ' ')) {
                o = save;
                break;
            }
            ok = put_item(&o, k, &p[k]);
            if (!ok) {
                o = save;
                o.b[o.len] = 0;
                break;
            }
        }
        if (k == first) { /* one item alone does not fit (cannot happen with the item sizes above): skip it so the loop ends */
            k++;
        }
        nrec++;
        if (k < n && nrec == maxrec) { /* cut: say how many were left out, over the end of the last record if it must */
            struct out o2 = {rec[nrec - 1], AGX_CRS_REC, strlen(rec[nrec - 1])};
            char tmp[24];
            struct out t = {tmp, sizeof tmp, 0};

            (void)put_s(&t, " +");
            (void)put_num(&t, n - k, 0);
            (void)put_s(&t, " more");
            if (o2.len + t.len + 1 > o2.cap)
                o2.len = o2.cap - t.len - 1;
            memcpy(o2.b + o2.len, tmp, t.len + 1);
        }
    }
    return nrec;
}

unsigned agx_crs_log(agx_os *os, const char *tag, const struct agx_crs_pair *p, unsigned n)
{
    char rec[8][AGX_CRS_REC];
    unsigned nrec = agx_crs_format(p, n, tag, rec, 8);

    for (unsigned i = 0; i < nrec; i++)
        agx_log(os, "%s\n", rec[i]);
    return nrec;
}
