/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Interrupt bookkeeping and storm guard of agxsys: see agx_irqg.h. */
#include <string.h>
#include "agx_irqg.h"

void agx_irqg_init(struct agx_irqg *g, unsigned n, uint32_t limit, uint64_t window)
{
    memset(g, 0, sizeof *g);
    g->n = n > AGX_IRQG_MAXV ? AGX_IRQG_MAXV : n;
    g->limit = limit ? limit : AGX_IRQG_DEF_LIMIT;
    g->window = window ? window : AGX_IRQG_DEF_WINDOW;
}

enum agx_irqg_ret agx_irqg_isr(struct agx_irqg *g, unsigned i, uint64_t now, int found_work)
{
    struct agx_irqg_vec *v;

    if (i >= g->n)
        return AGX_IRQG_DISABLED;
    v = &g->v[i];
    if (v->disabled)
        return AGX_IRQG_DISABLED;
    v->intr++;
    if (found_work)
        v->work++;
    else
        v->spurious++;
    if (!v->pending) {
        v->pending = 1;
        v->t_pending = now;
    }
    /* the storm window: restarts when it ran out, counts interrupts and the ones that found work */
    if (v->win_n == 0 || now < v->win_start || now - v->win_start > g->window) {
        v->win_start = now;
        v->win_n = 0;
        v->win_work = 0;
    }
    v->win_n++;
    if (found_work)
        v->win_work++;
    if (v->win_n > g->limit && v->win_work == 0) {
        v->disabled = 1;
        v->storm_t = now;
        g->storms++;
        return AGX_IRQG_STORM;
    }
    return AGX_IRQG_OK;
}

unsigned agx_irqg_dpc(struct agx_irqg *g, uint64_t now)
{
    unsigned served = 0;

    g->dpc_total++;
    for (unsigned i = 0; i < g->n; i++) {
        struct agx_irqg_vec *v = &g->v[i];

        if (!v->pending)
            continue;
        v->pending = 0;
        v->dpc_runs++;
        if (now >= v->t_pending && now - v->t_pending > v->max_lat)
            v->max_lat = now - v->t_pending;
        served++;
    }
    return served;
}

uint32_t agx_irqg_total_intr(const struct agx_irqg *g)
{
    uint32_t s = 0;

    for (unsigned i = 0; i < g->n; i++)
        s += g->v[i].intr;
    return s;
}

uint32_t agx_irqg_total_work(const struct agx_irqg *g)
{
    uint32_t s = 0;

    for (unsigned i = 0; i < g->n; i++)
        s += g->v[i].work;
    return s;
}

static uint64_t to_us(uint64_t t, uint32_t unit_ns)
{
    return t * unit_ns / 1000u;
}

void agx_irqg_log_vec(const struct agx_irqg *g, unsigned i, uint32_t unit_ns, agx_os *os)
{
    const struct agx_irqg_vec *v;

    if (i >= g->n)
        return;
    v = &g->v[i];
    agx_log(os, "agxsys: irq[%u] vec %u raw %u role %u %s: isr %u work %u spurious %u dpc %u maxlat %llu us%s\n", i, (unsigned)v->vector, (unsigned)v->raw, (unsigned)v->role,
            v->disabled ? "STORM-STOPPED" : v->connected ? "connected" : "not connected", (unsigned)v->intr, (unsigned)v->work, (unsigned)v->spurious, (unsigned)v->dpc_runs,
            (unsigned long long)to_us(v->max_lat, unit_ns), v->disabled ? ", poll serves it" : "");
}

void agx_irqg_log_total(const struct agx_irqg *g, uint32_t unit_ns, agx_os *os)
{
    uint64_t mx = 0;

    for (unsigned i = 0; i < g->n; i++)
        if (g->v[i].max_lat > mx)
            mx = g->v[i].max_lat;
    agx_log(os, "agxsys: irq total: %u vector(s), isr %u work %u, dpc runs %u, storms %u (limit %u per %llu us), longest isr-to-dpc %llu us\n", g->n, (unsigned)agx_irqg_total_intr(g),
            (unsigned)agx_irqg_total_work(g), (unsigned)g->dpc_total, (unsigned)g->storms, (unsigned)g->limit, (unsigned long long)to_us(g->window, unit_ns),
            (unsigned long long)to_us(mx, unit_ns));
}
