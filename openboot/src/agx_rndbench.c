// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx_rndbench.c: see agx_rndbench.h */
#include "agx_rndbench.h"

unsigned agx_rb_count(uint64_t arg, int *clamped)
{
    if (clamped)
        *clamped = 0;
    if (arg == 0)
        return AGX_RB_DEFAULT;
    if (arg > AGX_RB_MAXREP) {
        if (clamped)
            *clamped = 1;
        return AGX_RB_MAXREP;
    }
    return (unsigned)arg;
}

uint64_t agx_rb_ticks_to_ns(uint64_t ticks, uint64_t freq)
{
    if (freq == 0)
        return 0;
    return (ticks / freq) * 1000000000ull + (ticks % freq) * 1000000000ull / freq; /* the remainder is below freq (< 2^32 in practice): the product fits */
}

void agx_rb_us_split(uint64_t ns, uint64_t *whole, unsigned *frac3)
{
    if (whole)
        *whole = ns / 1000u;
    if (frac3)
        *frac3 = (unsigned)(ns % 1000u);
}

void agx_rb_stat_calc(const uint64_t *v, unsigned n, struct agx_rb_stat *out)
{
    uint64_t a[AGX_RB_MAXREP];

    out->n = 0;
    out->min = out->med = out->max = 0;
    if (n > AGX_RB_MAXREP)
        n = AGX_RB_MAXREP;
    if (n == 0)
        return;
    for (unsigned i = 0; i < n; i++) { /* insertion sort of a copy */
        unsigned j = i;

        while (j > 0 && a[j - 1] > v[i]) {
            a[j] = a[j - 1];
            j--;
        }
        a[j] = v[i];
    }
    out->n = n;
    out->min = a[0];
    out->max = a[n - 1];
    out->med = (n & 1u) ? a[n / 2] : a[n / 2 - 1] / 2 + a[n / 2] / 2 + ((a[n / 2 - 1] & 1u) & (a[n / 2] & 1u));
}

void agx_rb_poll_init(struct agx_rb_poll *out)
{
    out->t_ta = out->t_3d = 0;
    out->ta_seen = out->d3_seen = out->timed_out = out->order_bad = out->ev = 0;
    out->ev_wr = 0;
    out->polls = 0;
}

void agx_rb_poll_ev(const volatile uint32_t *stamp, unsigned qta, unsigned q3d, uint32_t want_ta, uint32_t want_3d, agx_rb_clock_fn clk, void *ctx, uint64_t t0,
                    uint64_t timeout_ticks, uint64_t max_polls, const volatile uint32_t *evwr, uint32_t evseen, struct agx_rb_poll *out)
{
    uint64_t n = out->polls;

    out->ev = 0;
    for (;;) {
        const uint64_t now = clk(ctx); /* before the reads: the time is never earlier than the stamp write */

        n++;
        if (!out->ta_seen && stamp[qta] == want_ta) {
            out->ta_seen = 1;
            out->t_ta = now - t0;
        }
        if (!out->d3_seen && stamp[q3d] == want_3d) {
            out->d3_seen = 1;
            out->t_3d = now - t0;
            if (!out->ta_seen) { /* the 3D cannot finish before its TA: read the TA word once more; if it is still not there, say so */
                if (stamp[qta] == want_ta) {
                    out->ta_seen = 1;
                    out->t_ta = now - t0;
                } else
                    out->order_bad = 1;
            }
        }
        if (out->ta_seen && out->d3_seen)
            break;
        if (out->order_bad)
            break;
        if (now - t0 >= timeout_ticks || n >= max_polls) {
            out->timed_out = 1;
            break;
        }
        if (evwr != NULL) { /* the only addition to the loop: one load of the event ring's write index per pass, after the stamp checks (never delays a stamp time) */
            const uint32_t w = *evwr;

            if (w != evseen) {
                out->ev = 1;
                out->ev_wr = w;
                break;
            }
        }
    }
    out->polls = n;
}

void agx_rb_poll_stamps(const volatile uint32_t *stamp, unsigned qta, unsigned q3d, uint32_t want_ta, uint32_t want_3d, agx_rb_clock_fn clk, void *ctx, uint64_t t0,
                        uint64_t timeout_ticks, uint64_t max_polls, struct agx_rb_poll *out)
{
    agx_rb_poll_init(out);
    agx_rb_poll_ev(stamp, qta, q3d, want_ta, want_3d, clk, ctx, t0, timeout_ticks, max_polls, NULL, 0, out);
}

void agx_rb_grow_init(struct agx_rb_grow *g)
{
    g->n = 0;
    g->t_first = g->svc_total = g->svc_at_ta = g->svc_at_3d = 0;
}

void agx_rb_grow_add(struct agx_rb_grow *g, uint64_t t_seen, unsigned k, uint64_t svc0, uint64_t svc1)
{
    if (k == 0)
        return;
    if (g->n == 0)
        g->t_first = t_seen;
    g->n += k;
    g->svc_total += svc1 >= svc0 ? svc1 - svc0 : 0;
}

void agx_rb_grow_note_stamps(struct agx_rb_grow *g, const struct agx_rb_poll *p, _Bool *ta_noted, _Bool *d3_noted)
{
    if (p->ta_seen && !*ta_noted) {
        *ta_noted = 1;
        g->svc_at_ta = g->svc_total;
    }
    if (p->d3_seen && !*d3_noted) {
        *d3_noted = 1;
        g->svc_at_3d = g->svc_total;
    }
}

void agx_rb_opt_decode(uint64_t arg, struct agx_rb_opt *o)
{
    o->n = agx_rb_count(arg & 0xffu, &o->clamped);
    o->gap_ms = (unsigned)((arg >> 8) & 0xffu);
    o->keep = (arg & AGX_RB_OPT_KEEP) != 0;
    o->svc = (arg & AGX_RB_OPT_SVC) != 0;
    o->idleoff = (arg & AGX_RB_OPT_IDLEOFF) != 0;
    o->warm = (arg & AGX_RB_OPT_WARM) != 0;
    o->fender = (arg & AGX_RB_OPT_FENDER) != 0;
    o->bad = (arg >> 21) != 0;
}

int agx_rb_idle_ticks(_Bool prev_3d_seen, uint64_t t0_prev, uint64_t t3d_prev, uint64_t t0, uint64_t *out)
{
    const uint64_t prev = t0_prev + t3d_prev;

    if (!prev_3d_seen || t0 < prev)
        return 0;
    *out = t0 - prev;
    return 1;
}

void agx_rb_poll_svc(const volatile uint32_t *stamp, unsigned qta, unsigned q3d, uint32_t want_ta, uint32_t want_3d, agx_rb_clock_fn clk, void *ctx, uint64_t t0,
                     uint64_t timeout_ticks, uint64_t max_polls, agx_rb_svc_fn svc, void *svc_ctx, struct agx_rb_svc *acct, struct agx_rb_poll *out)
{
    uint64_t n = out->polls;
    _Bool ta_noted = 0, d3_noted = 0;

    acct->passes = acct->worked = 0;
    acct->total = acct->at_ta = acct->at_3d = 0;
    for (;;) {
        const uint64_t now = clk(ctx); /* before the reads, as in agx_rb_poll_ev */
        uint64_t s0, s1;
        unsigned w;

        n++;
        if (!out->ta_seen && stamp[qta] == want_ta) {
            out->ta_seen = 1;
            out->t_ta = now - t0;
        }
        if (!out->d3_seen && stamp[q3d] == want_3d) {
            out->d3_seen = 1;
            out->t_3d = now - t0;
            if (!out->ta_seen) {
                if (stamp[qta] == want_ta) {
                    out->ta_seen = 1;
                    out->t_ta = now - t0;
                } else
                    out->order_bad = 1;
            }
        }
        if (out->ta_seen && !ta_noted) {
            ta_noted = 1;
            acct->at_ta = acct->total;
        }
        if (out->d3_seen && !d3_noted) {
            d3_noted = 1;
            acct->at_3d = acct->total;
        }
        if ((out->ta_seen && out->d3_seen) || out->order_bad)
            break;
        if (now - t0 >= timeout_ticks || n >= max_polls) {
            out->timed_out = 1;
            break;
        }
        s0 = clk(ctx);
        w = svc(svc_ctx);
        s1 = clk(ctx);
        acct->passes++;
        acct->worked += w != 0;
        acct->total += s1 >= s0 ? s1 - s0 : 0;
    }
    out->polls = n;
}

uint64_t agx_rb_le(const uint8_t *p, unsigned n)
{
    uint64_t v = 0;

    for (unsigned i = 0; i < n && i < 8; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}
