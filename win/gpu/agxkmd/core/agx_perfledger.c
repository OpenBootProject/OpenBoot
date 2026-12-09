// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* See agx_perfledger.h. */
#include "agx_perfledger.h"

#include <string.h>

static const char *const g_stage[AGX_PLS_N] = {"ddi_thr", "cache0", "prepare", "kick_ta", "ta", "ta_3d", "d3", "end_seen", "cache1", "report", "total"};

const char *agx_pl_stage_name(unsigned stage)
{
    return stage < AGX_PLS_N ? g_stage[stage] : "?";
}

void agx_pl_init(struct agx_pl *pl)
{
    memset(pl, 0, sizeof *pl);
}

unsigned agx_pl_bucket(uint64_t us)
{
    unsigned b = 0;

    while (us != 0 && b < AGX_PL_BUCKETS - 1u) {
        us >>= 1;
        b++;
    }
    return b;
}

static void copy_name(char *dst, const char *src)
{
    unsigned i = 0;

    memset(dst, 0, AGX_PL_NAME);   /* the whole buffer is copied into a ledger slot: nothing behind the NUL may be stack garbage */
    if (src != NULL)
        for (; i + 1u < AGX_PL_NAME && src[i] != 0; i++)
            dst[i] = (src[i] > 32 && src[i] < 127 && src[i] != '=') ? src[i] : '_'; /* keeps the key=value line one token per field */
    if (i == 0) {
        memcpy(dst, "unknown", 8);
        return;
    }
    dst[i] = 0;
}

struct agx_pl_proc *agx_pl_find(struct agx_pl *pl, uint32_t pid, const char *img)
{
    char nm[AGX_PL_NAME];

    copy_name(nm, img);
    for (unsigned i = 0; i < AGX_PL_PROCS; i++)
        if (pl->p[i].used && pl->p[i].pid == pid && strcmp(pl->p[i].img, nm) == 0)
            return &pl->p[i];
    return NULL;
}

struct agx_pl_proc *agx_pl_slot(struct agx_pl *pl, uint32_t pid, const char *img)
{
    struct agx_pl_proc *free_s = NULL, *low = NULL;
    char nm[AGX_PL_NAME];

    copy_name(nm, img);
    for (unsigned i = 0; i < AGX_PL_PROCS; i++) {
        struct agx_pl_proc *p = &pl->p[i];

        if (!p->used) {
            if (free_s == NULL)
                free_s = p;
            continue;
        }
        if (p->pid == pid) {
            if (strcmp(p->img, nm) == 0)
                return p;
            /* the same pid with another image: the old process is gone and the number was reused */
            memset(p, 0, sizeof *p);
            p->used = 1;
            p->pid = pid;
            memcpy(p->img, nm, sizeof p->img);
            return p;
        }
        if (low == NULL || p->jobs < low->jobs)
            low = p;
    }
    if (free_s == NULL) {
        free_s = low;
        pl->evicted++;
    }
    memset(free_s, 0, sizeof *free_s);
    free_s->used = 1;
    free_s->pid = pid;
    memcpy(free_s->img, nm, sizeof free_s->img);
    return free_s;
}

static void stat_add(struct agx_pl_stat *s, int64_t us)
{
    uint64_t v;

    if (us < 0)
        return;
    v = (uint64_t)us;
    s->n++;
    s->sum_us += v;
    if (v > s->max_us)
        s->max_us = v;
    s->hist[agx_pl_bucket(v)]++;
}

void agx_pl_job(struct agx_pl_proc *p, const struct agx_pl_job *j)
{
    unsigned ps;

    p->jobs++;
    p->passes += j->passes > 1u ? j->passes : 1u;
    if (j->passes > 1u)
        p->chains++;
    p->c0_bytes += j->c0_bytes;
    p->c1_bytes += j->c1_bytes;
    for (unsigned i = 0; i < AGX_PLS_N; i++)
        stat_add(&p->st[i], j->us[i]);
    if (j->pstate != 0xffffffffu) {
        ps = j->pstate < AGX_PL_PSTATES ? j->pstate : AGX_PL_PSTATES - 1u;
        p->pstate[ps]++;
    }
    if (j->powered == 1u)
        p->powered++;
}

/* ---- formatting: a tiny bounded appender (no printf in the core) ---- */
struct sb {
    char *b;
    size_t cap, n;
};

static void sb_c(struct sb *s, char c)
{
    if (s->n + 1u < s->cap)
        s->b[s->n++] = c;
}

static void sb_s(struct sb *s, const char *t)
{
    while (*t != 0)
        sb_c(s, *t++);
}

static void sb_u(struct sb *s, uint64_t v)
{
    char t[24];
    unsigned n = 0;

    do {
        t[n++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v != 0 && n < sizeof t);
    while (n != 0)
        sb_c(s, t[--n]);
}

static size_t sb_end(struct sb *s)
{
    if (s->cap != 0)
        s->b[s->n < s->cap ? s->n : s->cap - 1u] = 0;
    return s->n;
}

static void sb_init(struct sb *s, char *buf, size_t cap)
{
    s->b = buf;
    s->cap = cap;
    s->n = 0;
}

size_t agx_pl_fmt_head(const struct agx_pl_proc *p, char *buf, size_t cap)
{
    struct sb s;
    unsigned first = 1;

    sb_init(&s, buf, cap);
    sb_s(&s, "PL v1 pid="); sb_u(&s, p->pid);
    sb_s(&s, " img="); sb_s(&s, p->img);
    sb_s(&s, " jobs="); sb_u(&s, p->jobs);
    sb_s(&s, " passes="); sb_u(&s, p->passes);
    sb_s(&s, " chains="); sb_u(&s, p->chains);
    sb_s(&s, " c0kib="); sb_u(&s, p->c0_bytes >> 10);
    sb_s(&s, " c1kib="); sb_u(&s, p->c1_bytes >> 10);
    sb_s(&s, " pst=");
    for (unsigned i = 0; i < AGX_PL_PSTATES; i++) {
        if (p->pstate[i] == 0)
            continue;
        if (!first)
            sb_c(&s, ',');
        first = 0;
        sb_u(&s, i); sb_c(&s, ':'); sb_u(&s, p->pstate[i]);
    }
    if (first)
        sb_c(&s, '-');
    sb_s(&s, " pow="); sb_u(&s, p->powered);
    return sb_end(&s);
}

size_t agx_pl_fmt_stages(const struct agx_pl_proc *p, unsigned which, char *buf, size_t cap)
{
    static const unsigned lo[4] = {0, AGX_PLS_DDI_THR, AGX_PLS_TA, AGX_PLS_CACHE1};
    static const unsigned hi[4] = {0, AGX_PLS_KICK_TA + 1u, AGX_PLS_END_SEEN + 1u, AGX_PLS_TOTAL + 1u};
    struct sb s;

    sb_init(&s, buf, cap);
    if (which < 1u || which > 3u)
        return sb_end(&s);
    sb_s(&s, "PL v1 pid="); sb_u(&s, p->pid);
    sb_s(&s, " s"); sb_u(&s, which);
    for (unsigned i = lo[which]; i < hi[which]; i++) {
        sb_c(&s, ' '); sb_s(&s, g_stage[i]); sb_c(&s, '=');
        sb_u(&s, p->st[i].n); sb_c(&s, ':'); sb_u(&s, p->st[i].sum_us); sb_c(&s, ':'); sb_u(&s, p->st[i].max_us);
    }
    return sb_end(&s);
}

size_t agx_pl_fmt_hist(const struct agx_pl_proc *p, unsigned stage, char *buf, size_t cap)
{
    struct sb s;

    sb_init(&s, buf, cap);
    if (stage >= AGX_PLS_N || p->st[stage].n == 0)
        return sb_end(&s);
    sb_s(&s, "PLH v1 pid="); sb_u(&s, p->pid);
    sb_c(&s, ' '); sb_s(&s, g_stage[stage]);
    for (unsigned b = 0; b < AGX_PL_BUCKETS; b++) {
        if (p->st[stage].hist[b] == 0)
            continue;
        sb_c(&s, ' '); sb_u(&s, b); sb_c(&s, ':'); sb_u(&s, p->st[stage].hist[b]);
    }
    return sb_end(&s);
}
