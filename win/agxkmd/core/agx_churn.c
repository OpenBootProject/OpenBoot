/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Render-context churn telemetry: see agx_churn.h. */
#include "agx_churn.h"

static void copy_name(char *dst, const char *src)
{
    unsigned i = 0;

    if (src == NULL || src[0] == 0)
        src = "(unknown)";
    for (; src[i] != 0 && i < AGX_CHURN_NAME - 1; i++)
        dst[i] = src[i];
    dst[i] = 0;
}

static _Bool same(const char *a, const char *b)
{
    unsigned i;

    if (b == NULL || b[0] == 0)
        b = "(unknown)";
    for (i = 0; i < AGX_CHURN_NAME - 1; i++) {
        if (a[i] != b[i])
            return 0;
        if (a[i] == 0)
            return 1;
    }
    return 1; /* both longer than the kept part: equal as far as it goes */
}

void agx_churn_init(struct agx_churn *c)
{
    *c = (struct agx_churn){0};
}

static struct agx_churn_proc *find(struct agx_churn *c, const char *image)
{
    unsigned i;
    struct agx_churn_proc *p;

    for (i = 0; i < c->nproc; i++)
        if (same(c->p[i].name, image))
            return &c->p[i];
    if (c->nproc < AGX_CHURN_PROCS - 1u) { /* the last entry is the "(other)" bucket */
        p = &c->p[c->nproc++];
        *p = (struct agx_churn_proc){0};
        p->life_min_ms = UINT64_MAX;
        copy_name(p->name, image);
        return p;
    }
    p = &c->p[AGX_CHURN_PROCS - 1u];
    if (c->nproc < AGX_CHURN_PROCS) {
        c->nproc = AGX_CHURN_PROCS;
        *p = (struct agx_churn_proc){0};
        p->life_min_ms = UINT64_MAX;
        copy_name(p->name, "(other)");
    }
    return p;
}

void agx_churn_create(struct agx_churn *c, const char *image, uint64_t now_ms)
{
    struct agx_churn_proc *p = find(c, image);

    p->creates++;
    if (c->creates == 0)
        c->first_ms = now_ms;
    c->ring[c->creates % AGX_CHURN_RATE] = now_ms;
    c->creates++;
    c->last_ms = now_ms;
}

void agx_churn_refuse(struct agx_churn *c, const char *image)
{
    find(c, image)->refused++;
    c->refused++;
}

void agx_churn_destroy(struct agx_churn *c, const char *image, uint64_t life_ms, uint32_t submits)
{
    struct agx_churn_proc *p = find(c, image);

    p->destroys++;
    p->submits += submits;
    if (submits == 0)
        p->no_submit++;
    p->life_sum_ms += life_ms;
    if (life_ms < p->life_min_ms)
        p->life_min_ms = life_ms;
    if (life_ms > p->life_max_ms)
        p->life_max_ms = life_ms;
    c->destroys++;
}

unsigned agx_churn_rate(const struct agx_churn *c, uint64_t now_ms)
{
    unsigned n = 0, i, have = c->creates < AGX_CHURN_RATE ? c->creates : AGX_CHURN_RATE;

    for (i = 0; i < have; i++)
        if (now_ms >= c->ring[i] && now_ms - c->ring[i] < 1000u)
            n++;
    return n;
}

_Bool agx_churn_storm_due(struct agx_churn *c, uint64_t now_ms)
{
    if (agx_churn_rate(c, now_ms) < AGX_CHURN_STORM)
        return 0;
    if (c->storm_logged_ms != 0 && now_ms >= c->storm_logged_ms && now_ms - c->storm_logged_ms < AGX_CHURN_STORM_EVERY_MS)
        return 0;
    c->storm_logged_ms = now_ms ? now_ms : 1;
    return 1;
}

void agx_churn_report(const struct agx_churn *c, struct agx_dsink *s, uint64_t now_ms)
{
    unsigned order[AGX_CHURN_PROCS], i, j, n = c->nproc;

    agx_diag_pre(s, "churn:");
    agx_diag_kd(s, "creates", c->creates);
    agx_diag_kd(s, "destroys", c->destroys);
    agx_diag_kd(s, "refused", c->refused);
    agx_diag_kd(s, "live", c->creates >= c->destroys ? c->creates - c->destroys : 0);
    agx_diag_kd(s, "creates_last_s", agx_churn_rate(c, now_ms));
    if (c->creates > 1 && c->last_ms > c->first_ms)
        agx_diag_kd(s, "avg_per_s", (uint64_t)c->creates * 1000u / (c->last_ms - c->first_ms));
    agx_diag_nl(s);
    for (i = 0; i < n; i++)
        order[i] = i;
    for (i = 1; i < n; i++) /* busiest first (insertion sort, at most 8) */
        for (j = i; j > 0 && c->p[order[j]].creates > c->p[order[j - 1]].creates; j--) {
            unsigned t = order[j];

            order[j] = order[j - 1];
            order[j - 1] = t;
        }
    for (i = 0; i < n; i++) {
        const struct agx_churn_proc *p = &c->p[order[i]];

        agx_diag_pre(s, "churn ");
        agx_dsink_str(s, p->name);
        agx_dsink_ch(s, ':');
        agx_diag_kd(s, "creates", p->creates);
        agx_diag_kd(s, "destroys", p->destroys);
        agx_diag_kd(s, "refused", p->refused);
        agx_diag_kd(s, "never_submitted", p->no_submit);
        agx_diag_kd(s, "submits", p->submits);
        if (p->destroys != 0) {
            agx_diag_kd(s, "life_ms_min", p->life_min_ms);
            agx_diag_kd(s, "avg", p->life_sum_ms / p->destroys);
            agx_diag_kd(s, "max", p->life_max_ms);
        }
        agx_diag_nl(s);
    }
}
