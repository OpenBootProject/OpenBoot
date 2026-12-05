// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DISPLAY.md 17 (119): DisplayMode 2 miss counters (agx_dmiss.h) */
#include "agx_dmiss.h"

struct mtxt {
    char *o;
    uint32_t cap, len;
};

static void mt_ch(struct mtxt *t, char c)
{
    if (t->len + 1u < t->cap)
        t->o[t->len++] = c;
}

static void mt_str(struct mtxt *t, const char *s)
{
    while (*s)
        mt_ch(t, *s++);
}

static void mt_dec(struct mtxt *t, int64_t v)
{
    char d[24];
    unsigned n = 0;
    uint64_t u = v < 0 ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;

    if (v < 0)
        mt_ch(t, '-');
    do {
        d[n++] = (char)('0' + u % 10u);
        u /= 10u;
    } while (u && n < sizeof d);
    while (n)
        mt_ch(t, d[--n]);
}

static void mt_kv(struct mtxt *t, const char *k, int64_t v)
{
    mt_str(t, k);
    mt_dec(t, v);
}

void agx_dmiss_init(struct agx_dmiss *m)
{
    uint8_t *p = (uint8_t *)m;
    uint32_t i;

    for (i = 0; i < sizeof *m; i++)
        p[i] = 0;
}

void agx_dmiss_reset(struct agx_dmiss *m)
{
    uint32_t since = m->since_tick, gap = m->gap;
    _Bool seen = m->seen, hc = m->have_count;
    uint64_t lc = m->last_count;
    int64_t gp = m->gone_prev_ns;

    agx_dmiss_init(m);
    m->since_tick = since;
    m->gap = gap;
    m->seen = seen;
    m->have_count = hc;
    m->last_count = lc;
    m->gone_prev_ns = gp;
}

void agx_dmiss_tick(struct agx_dmiss *m, uint64_t count, uint32_t step, int64_t late_us)
{
    int32_t l = late_us > 0x7fffffffll ? 0x7fffffff : late_us < -0x7fffffffll ? -0x7fffffff : (int32_t)late_us;

    if (m->have_count && step) {
        uint64_t d = count - m->last_count;

        if (count < m->last_count || d < step)
            m->slip0++; /* the count stood still: dxgkrnl saw no new vsync at this tick */
        else if (d > step)
            m->slip2++; /* the count jumped: a vsync dxgkrnl saw twice */
    }
    m->have_count = 1;
    m->last_count = count;
    if (m->ticks == 0 || l < m->late_min_us)
        m->late_min_us = l;
    if (m->ticks == 0 || l > m->late_max_us)
        m->late_max_us = l;
    m->late_sum_us += l;
    m->ticks++;
    if (m->since_tick == 0) {
        if (m->gap < 0xffffffffu)
            m->gap++;
    } else {
        if (m->since_tick > 1u)
            m->multi += m->since_tick - 1u; /* more than one present in one period (the BLTQUEUE releases one per vsync) */
        m->gap = 0;
    }
    m->since_tick = 0;
}

void agx_dmiss_present(struct agx_dmiss *m, uint64_t after_us, uint64_t ddi_us)
{
    if (m->gap) {
        if (m->seen && m->gap <= AGX_DMISS_GAP_MAX)
            m->empty += m->gap;
        else if (m->seen)
            m->idle++;
        m->gap = 0;
    }
    m->seen = 1;
    m->since_tick++;
    m->presents++;
    if (after_us > m->arr_max_us)
        m->arr_max_us = after_us > 0xffffffffull ? 0xffffffffu : (uint32_t)after_us;
    if (ddi_us > m->ddi_max_us)
        m->ddi_max_us = ddi_us > 0xffffffffull ? 0xffffffffu : (uint32_t)ddi_us;
    m->ddi_sum_us += ddi_us;
}

void agx_dmiss_progress(struct agx_dmiss *m, uint64_t us)
{
    if (us > m->prog_max_us)
        m->prog_max_us = us > 0xffffffffull ? 0xffffffffu : (uint32_t)us;
    m->prog_sum_us += us;
    m->progs++;
}

void agx_dmiss_coalesce(struct agx_dmiss *m, enum agx_dmiss_why why)
{
    m->coal[(unsigned)why < 3u ? (unsigned)why : 2u]++;
}

void agx_dmiss_post(struct agx_dmiss *m)
{
    m->posts++;
}

void agx_dmiss_gone(struct agx_dmiss *m, int64_t t_ns, uint32_t hz)
{
    int64_t per = 1000000000ll / (hz ? (int64_t)hz : 60), d = t_ns - m->gone_prev_ns;

    if (m->gone_prev_ns && d > 0 && d < per + per / 2) {
        /* consecutive DCP frames only: a gap of two periods or more is an idle panel, not its cadence */
        uint32_t us = (uint32_t)(d / 1000);

        if (m->g2g_n == 0 || us < m->g2g_min_us)
            m->g2g_min_us = us;
        if (us > m->g2g_max_us)
            m->g2g_max_us = us;
        m->g2g_sum_us += us;
        m->g2g_n++;
    }
    m->gone_prev_ns = t_ns;
    agx_dflip_drift_add(&m->gone, t_ns, hz);
}

_Bool agx_dmiss_active(const struct agx_dmiss *m)
{
    return m->presents || m->empty || m->slip0 || m->slip2 || m->coal[0] || m->coal[1] || m->coal[2] ? 1 : 0;
}

/* three lines, each under the crumb record's 184 bytes with the "ck <ms> dod: dm2 miss <n> (119) x: " head */
uint32_t agx_dmiss_line_a(char *buf, uint32_t n, const struct agx_dmiss *m)
{
    struct mtxt t = {buf, n, 0};

    if (!buf || !n)
        return 0;
    mt_kv(&t, "ticks ", m->ticks);
    mt_kv(&t, " pres ", m->presents);
    mt_kv(&t, " empty ", m->empty);
    mt_kv(&t, " idle ", m->idle);
    mt_kv(&t, " multi ", m->multi);
    mt_kv(&t, " slip0 ", m->slip0);
    mt_kv(&t, " slip2 ", m->slip2);
    mt_kv(&t, " late ", m->ticks ? m->late_sum_us / (int64_t)m->ticks : 0);
    mt_kv(&t, "/", m->late_min_us);
    mt_kv(&t, "/", m->late_max_us);
    mt_str(&t, " us");
    buf[t.len] = 0;
    return t.len;
}

uint32_t agx_dmiss_line_b(char *buf, uint32_t n, const struct agx_dmiss *m)
{
    struct mtxt t = {buf, n, 0};

    if (!buf || !n)
        return 0;
    mt_kv(&t, "arr max ", m->arr_max_us);
    mt_kv(&t, " ddi ", m->presents ? (int64_t)(m->ddi_sum_us / m->presents) : 0);
    mt_kv(&t, "/", m->ddi_max_us);
    mt_kv(&t, " prog ", m->progs ? (int64_t)(m->prog_sum_us / m->progs) : 0);
    mt_kv(&t, "/", m->prog_max_us);
    mt_kv(&t, " us; coal inflight ", m->coal[AGX_DMISS_COAL_INFLIGHT]);
    mt_kv(&t, " tick ", m->coal[AGX_DMISS_COAL_TICK]);
    mt_kv(&t, " other ", m->coal[AGX_DMISS_COAL_OTHER]);
    mt_kv(&t, " posts ", m->posts);
    buf[t.len] = 0;
    return t.len;
}

uint32_t agx_dmiss_line_c(char *buf, uint32_t n, const struct agx_dmiss *m, uint32_t hz)
{
    struct mtxt t = {buf, n, 0};
    int64_t dr = agx_dflip_drift_ns_per_s(&m->gone), per_us = 1000000ll / (hz ? (int64_t)hz : 60);

    if (!buf || !n)
        return 0;
    mt_kv(&t, "gone ", m->gone.n);
    mt_kv(&t, " g2g n ", m->g2g_n);
    mt_kv(&t, " ", m->g2g_n ? (int64_t)(m->g2g_sum_us / m->g2g_n) : 0);
    mt_kv(&t, "/", m->g2g_min_us);
    mt_kv(&t, "/", m->g2g_max_us);
    mt_kv(&t, " us drift ", dr / 1000);
    mt_kv(&t, " us/s beat ", per_us ? dr / per_us : 0);
    mt_kv(&t, " mHz wraps ", m->gone.wraps);
    buf[t.len] = 0;
    return t.len;
}

_Bool agx_dmiss_band(const struct agx_fb_rect *r, uint32_t n, uint32_t w, uint32_t h, uint32_t *y0, uint32_t *y1)
{
    uint32_t i, a = 0xffffffffu, b = 0;

    if (!r || !n || !y0 || !y1)
        return 0;
    for (i = 0; i < n; i++) {
        if (r[i].left < 0 || r[i].top < 0 || r[i].left >= r[i].right || r[i].top >= r[i].bottom || (uint32_t)r[i].right > w || (uint32_t)r[i].bottom > h)
            return 0;
        if ((uint32_t)r[i].top < a)
            a = (uint32_t)r[i].top;
        if ((uint32_t)r[i].bottom > b)
            b = (uint32_t)r[i].bottom;
    }
    *y0 = a;
    *y1 = b;
    return 1;
}
