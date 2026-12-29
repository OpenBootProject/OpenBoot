// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* PERF.md section 9: LAT4 helpers (see agx_kicklat.h). Pure: no OS call, no device access beyond the CQ memory the caller hands in. */
#include "agx_kicklat.h"

void agx_kicklat_rec_decode(uint64_t rec0, unsigned *queue, uint64_t *ts, unsigned *type)
{
    /* F:0xbfd8:84-86: uVar23 = rec0 >> 9 & 0x7f (queue), uVar18 = (rec0 >> 8 & 0xffffffff00) | (rec0 >> 48 & 0xff) (the TS the slot table holds) */
    *queue = (unsigned)((rec0 >> 9) & 0x7fu);
    *ts = ((rec0 >> 8) & 0xffffffff00ULL) | ((rec0 >> 48) & 0xffu);
    *type = (unsigned)(rec0 & 7u);
}

uint64_t agx_kicklat_rec_encode(unsigned queue, uint64_t ts, unsigned type)
{
    return (uint64_t)(type & 7u) | (uint64_t)(queue & 0x7fu) << 9 | ((ts >> 8) & 0xffffffffULL) << 16 | (ts & 0xffu) << 48;
}

int agx_kicklat_cq_find(const volatile uint64_t *cq, uint32_t entries, uint32_t *cursor, int full, unsigned queue, uint64_t ts, uint64_t *start, uint64_t *end, uint64_t *near_rec0)
{
    uint32_t n, i, idx, lim;

    if (cq == NULL || entries == 0)
        return -1;
    lim = full ? entries : (AGX_KICKLAT_CQ_WINDOW < entries ? AGX_KICKLAT_CQ_WINDOW : entries);
    for (n = 0; n < lim; n++) {
        const volatile uint64_t *r;
        unsigned q, ty;
        uint64_t t, r0;

        idx = (*cursor + n) % entries;
        r = cq + (size_t)idx * 8u;
        r0 = r[0];
        if ((r0 | r[1]) == 0)
            continue;
        if (near_rec0 != NULL && n < AGX_KICKLAT_CQ_WINDOW)
            *near_rec0 = r0;
        agx_kicklat_rec_decode(r0, &q, &t, &ty);
        if (q != queue || t != ts)
            continue;
        *start = r[4] & AGX_KICKLAT_STAMP_MASK;
        *end = r[5] & AGX_KICKLAT_STAMP_MASK;
        i = (idx + 1) % entries;
        *cursor = i;
        return (int)idx;
    }
    return -1;
}

void agx_kicklat_arm(struct agx_kicklat *k)
{
    unsigned i;

    k->armed = 0;
    /* PERF.md section 12: keep the stamps of the job that just ended for the next job's gap / period / busy */
    if (k->found & 3u) {
        k->prev_start = (k->found & 1u) ? k->start[0] : k->start[1];
        k->prev_end = (k->found & 2u) ? k->end[1] : k->end[0];
    } else
        k->prev_start = k->prev_end = 0;
    k->kick0 = k->kick1 = k->done = 0;
    for (i = 0; i < AGX_KICKLAT_IRQS; i++)
        k->isr[i] = k->dpc[i] = 0;
    k->nisr = k->ndpc = 0;
    k->ts[0] = k->ts[1] = 0;
    k->q[0] = k->q[1] = 0;
    k->which = 0;
    k->start[0] = k->start[1] = k->end[0] = k->end[1] = 0;
    k->found = 0;
    k->near_rec0[0] = k->near_rec0[1] = 0;
    k->tlast = k->tlast_now = 0;
    k->gt0 = 0;
    k->pstate0 = k->pstate1 = 0;
    k->e71c0 = k->e71c1 = 0;
    k->spin_us = k->spin_hit = k->once = 0;
}

static int64_t us_of(int64_t ticks, uint64_t hz)
{
    if (hz == 0)
        return AGX_KICKLAT_NA;
    return ticks * 1000000 / (int64_t)hz;
}

static int64_t dus(uint64_t a, uint64_t b, uint64_t hz) /* b - a in us; NA when either is 0 */
{
    if (a == 0 || b == 0)
        return AGX_KICKLAT_NA;
    return us_of((int64_t)(b - a), hz);
}

/* M2-PREP 85: the CQ stamps tick at 24 MHz (the SoC timebase), whatever the QPC frequency; the old split divided them by the QPC rate */
#define ST_US(t) ((int64_t)(t) / (int64_t)(AGX_KICKLAT_STAMP_HZ / 1000000u))

/* a stamp in QPC ticks through the generic-timer value taken next to kick0 (same 24 MHz timebase as the stamps when EL2's CNTVOFF is 0) */
static uint64_t st_to_qpc(const struct agx_kicklat *k, uint64_t st, uint64_t hz)
{
    const int64_t d = (int64_t)(st - k->gt0);

    return k->kick0 + (uint64_t)(d * (int64_t)(hz / 1000u) / (int64_t)(AGX_KICKLAT_STAMP_HZ / 1000u));
}

void agx_kicklat_split(const struct agx_kicklat *k, uint64_t hz, struct agx_kicklat_us *o)
{
    const int ta = (k->found & 1u) != 0, d3 = (k->found & 2u) != 0;
    uint64_t last_end = 0, isr = 0, dpc = 0, end_q;
    unsigned i;

    o->kick = dus(k->kick0, k->kick1, hz);
    o->total = dus(k->kick0, k->done, hz);
    o->kick_ta = o->ta = o->ta_3d = o->d3 = o->end_isr = o->isr_dpc = o->dpc_done = o->end_done = AGX_KICKLAT_NA;
    o->stamp_off = AGX_KICKLAT_NA;
    o->gap = o->period = o->busy_pct = AGX_KICKLAT_NA;
    o->domain_ok = 0;
    if ((ta || d3) && k->prev_start != 0 && k->prev_end > k->prev_start) {
        const uint64_t first = ta ? k->start[0] : k->start[1];

        if (first > k->prev_start && first - k->prev_start < (uint64_t)AGX_KICKLAT_STAMP_HZ) { /* the previous job less than 1 s back: same run */
            o->period = ST_US(first - k->prev_start);
            o->gap = first >= k->prev_end ? ST_US(first - k->prev_end) : 0; /* overlap (a queued job) = no gap */
            o->busy_pct = (int64_t)((k->prev_end - k->prev_start) * 100u / (first - k->prev_start));
        }
    }
    if (ta) {
        o->ta = ST_US(k->end[0] - k->start[0]);
        last_end = k->end[0];
    }
    if (d3) {
        o->d3 = ST_US(k->end[1] - k->start[1]);
        last_end = k->end[1];
    }
    if (ta && d3)
        o->ta_3d = ST_US((int64_t)(k->start[1] - k->end[0]));
    /* the domain test: the first stamp lies within [kick, kick + 1 s] of the generic timer read at the kick (0 = no timer hook) */
    if (k->gt0 != 0 && (ta || d3)) {
        const int64_t off = (int64_t)((ta ? k->start[0] : k->start[1]) - k->gt0);

        o->stamp_off = ST_US(off);
        o->domain_ok = off >= 0 && off < (int64_t)AGX_KICKLAT_STAMP_HZ;
    }
    if (!o->domain_ok)
        return; /* only the GPU-side parts (stamp deltas) are meaningful; stamp_off shows the offset */
    if (ta)
        o->kick_ta = o->stamp_off;
    if (last_end == 0)
        return;
    end_q = st_to_qpc(k, last_end, hz);
    o->end_done = dus(end_q, k->done, hz);
    for (i = 0; i < k->nisr && i < AGX_KICKLAT_IRQS; i++)
        if (k->isr[i] >= end_q) {
            isr = k->isr[i];
            break;
        }
    if (isr == 0)
        return;
    o->end_isr = us_of((int64_t)(isr - end_q), hz);
    for (i = 0; i < k->ndpc && i < AGX_KICKLAT_IRQS; i++)
        if (k->dpc[i] >= isr) {
            dpc = k->dpc[i];
            break;
        }
    if (dpc == 0)
        return;
    o->isr_dpc = us_of((int64_t)(dpc - isr), hz);
    o->dpc_done = dus(dpc, k->done, hz);
}

/* PERF.md section 13: dmb ish between the entry and the count (same spelling as agx_fwring.c) */
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
static void js_dmb(void) { __dmb(_ARM64_BARRIER_ISH); }
#else
static void js_dmb(void) { __sync_synchronize(); }
#endif

void agx_jobstamp_push(struct agx_jobstamp_ring *r, const struct agx_kicklat *k, uint32_t owner)
{
    const uint64_t n = r->n;
    struct agx_jobstamp *e = &r->e[n % AGX_JOBSTAMP_RING];

    e->seq = n;
    r->owner[n % AGX_JOBSTAMP_RING] = (uint8_t)owner;
    e->found = k->found;
    e->which = k->which;
    e->ta_start = (k->found & 1u) ? k->start[0] : 0;
    e->ta_end = (k->found & 1u) ? k->end[0] : 0;
    e->d3_start = (k->found & 2u) ? k->start[1] : 0;
    e->d3_end = (k->found & 2u) ? k->end[1] : 0;
    js_dmb();
    r->n = n + 1;
}

unsigned agx_jobstamp_read(const struct agx_jobstamp_ring *r, uint64_t from, struct agx_jobstamp *out, unsigned cap, uint64_t *total)
{
    return agx_jobstamp_read_owner(r, from, out, cap, total, AGX_JOBSTAMP_ANY);
}

unsigned agx_jobstamp_read_owner(const struct agx_jobstamp_ring *r, uint64_t from, struct agx_jobstamp *out, unsigned cap, uint64_t *total, uint32_t owner)
{
    const uint64_t n0 = r->n;
    uint64_t lo = n0 > AGX_JOBSTAMP_RING ? n0 - AGX_JOBSTAMP_RING : 0, n1, s;
    unsigned k = 0, keep = 0, match = 0, skip;

    if (from > lo)
        lo = from;
    js_dmb();
    for (s = lo; s < n0; s++)
        if (owner == AGX_JOBSTAMP_ANY || r->owner[s % AGX_JOBSTAMP_RING] == (uint8_t)owner)
            match++;
    skip = match > cap ? match - cap : 0; /* the newest cap */
    for (s = lo; s < n0 && k < cap; s++) {
        if (owner != AGX_JOBSTAMP_ANY && r->owner[s % AGX_JOBSTAMP_RING] != (uint8_t)owner)
            continue;
        if (skip != 0) {
            skip--;
            continue;
        }
        out[k++] = r->e[s % AGX_JOBSTAMP_RING];
    }
    js_dmb();
    n1 = r->n;
    for (unsigned i = 0; i < k; i++)   /* the writer may have lapped the oldest while they were copied */
        if (out[i].seq + AGX_JOBSTAMP_RING >= n1 + 1 || n1 < AGX_JOBSTAMP_RING)
            out[keep++] = out[i];
    if (total)
        *total = n1;
    return keep;
}

/* NATIVE-PERF S0 (agx_kicklat.h): the GPU busy union */
static void kl_busy_interval(struct agx_kl_busy *b, uint64_t start, uint64_t end)
{
    uint64_t lo;

    if (end <= start || end - start > AGX_KICKLAT_STAMP_HZ * 60u) /* an interval over a minute is a garbage stamp, not a job */
        return;
    lo = start > b->mark ? start : b->mark;
    if (end > lo)
        b->ticks += end - lo;
    if (end > b->mark)
        b->mark = end;
    b->intervals++;
}

void agx_kl_busy_add(struct agx_kl_busy *b, const struct agx_kicklat *k)
{
    if (b == NULL || k == NULL || (k->found & 3u) == 0)
        return;
    if (k->found & 1u)
        kl_busy_interval(b, k->start[0], k->end[0]);
    if (k->found & 2u)
        kl_busy_interval(b, k->start[1], k->end[1]);
    b->jobs++;
}
