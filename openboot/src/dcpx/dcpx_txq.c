/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The deferred out slot and the quiet log ring of the no-wait mode (dcpx_txq.h). Pure. */
#include "dcpx/dcpx_txq.h"

bool dcpx_txq_pending(const struct dcpx_txq *q)
{
    return q->n != 0;
}

bool dcpx_txq_put(struct dcpx_txq *q, u32 ep, u64 msg, u64 now_us)
{
    struct dcpx_txq_ent *e;

    if (q->n >= DCPX_TXQ_DEPTH) {
        q->refused++;
        return false;
    }
    e = &q->q[(q->head + q->n) % DCPX_TXQ_DEPTH];
    e->ep = ep;
    e->msg = msg;
    e->t_us = now_us;
    q->n++;
    q->deferred++;
    return true;
}

bool dcpx_txq_bell(struct dcpx_txq *q, u32 ep, u64 msg, u64 now_us)
{
    for (u32 i = 0; i < q->n; i++) {
        struct dcpx_txq_ent *e = &q->q[(q->head + i) % DCPX_TXQ_DEPTH];

        if (e->ep == ep && e->msg >> 48 == msg >> 48) {
            e->msg = msg;
            q->merged++;
            return true;
        }
    }
    return dcpx_txq_put(q, ep, msg, now_us);
}

u32 dcpx_txq_room(const struct dcpx_txq *q)
{
    return DCPX_TXQ_DEPTH - q->n;
}

int dcpx_txq_drain(struct dcpx_txq *q, u64 now_us, bool (*try)(void *ctx, u32 ep, u64 msg), void *ctx)
{
    int sent = 0;

    while (q->n && sent < DCPX_TXQ_PASS) {
        const struct dcpx_txq_ent *e = &q->q[q->head];

        if (!try(ctx, e->ep, e->msg))
            break;
        q->head = (q->head + 1) % DCPX_TXQ_DEPTH;
        q->n--;
        q->late++;
        sent++;
    }
    if (!q->n || now_us - q->q[q->head].t_us < DCPX_TXQ_CEIL_US) {
        q->stalled = false;
    } else if (!q->stalled) {
        q->stalled = true;
        q->stalls++;
    }
    return sent;
}

bool dcpx_lring_put(struct dcpx_lring *r, const char *s)
{
    char *d;
    u32 i;

    if (r->used) {
        u32 last = (r->used - 1) % DCPX_LRING_LINES;

        d = r->line[last];
        for (i = 0; i < DCPX_LRING_LEN - 1 && s[i] && s[i] == d[i]; i++)
            ;
        if (d[i] == 0 && (s[i] == 0 || i == DCPX_LRING_LEN - 1)) {
            r->rep[last]++;
            r->total++;
            return true;
        }
    }
    d = r->line[r->used % DCPX_LRING_LINES];
    for (i = 0; s[i] && i < DCPX_LRING_LEN - 1; i++)
        d[i] = s[i];
    d[i] = 0;
    r->rep[r->used % DCPX_LRING_LINES] = 0;
    r->used++;
    r->total++;
    return false;
}

u32 dcpx_lring_kept(const struct dcpx_lring *r)
{
    return r->used < DCPX_LRING_LINES ? r->used : DCPX_LRING_LINES;
}

const char *dcpx_lring_get(const struct dcpx_lring *r, u32 i)
{
    u32 k = dcpx_lring_kept(r), slot, n, v = 0;
    struct dcpx_lring *w = (struct dcpx_lring *)r; /* the view buffer is scratch of the reader */
    char dig[12];

    if (i >= k)
        return NULL;
    slot = (r->used - k + i) % DCPX_LRING_LINES;
    n = r->rep[slot];
    if (!n)
        return r->line[slot];
    for (u32 j = 0; r->line[slot][j]; j++)
        w->view[v++] = r->line[slot][j];
    w->view[v++] = ' ';
    w->view[v++] = '(';
    w->view[v++] = 'x';
    u32 nd = 0;
    while (n) {
        dig[nd++] = (char)('0' + n % 10);
        n /= 10;
    }
    while (nd)
        w->view[v++] = dig[--nd];
    w->view[v++] = ')';
    w->view[v] = 0;
    return w->view;
}
