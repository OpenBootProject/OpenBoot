// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DISPLAY.md 7 and 10 (068): display stage 2B, the pure part (agx_dflip.h). */
#include "agx_dflip.h"

const char *agx_dflip_err_name(int64_t x0)
{
    switch (x0) {
    case 0:
        return "ok";
    case AGX_DFLIP_E_NOT_SUPPORTED:
        return "not supported (no flip service in this monitor)";
    case AGX_DFLIP_E_INVALID:
        return "invalid";
    case AGX_DFLIP_E_DENIED:
        return "denied (not guest RAM)";
    case AGX_DFLIP_E_BUSY:
        return "busy";
    case AGX_DFLIP_E_NO_SESSION:
        return "no session (or the service is dead)";
    case AGX_DFLIP_E_DART:
        return "IOMMU map failed";
    case AGX_DFLIP_E_NO_PIPE:
        return "no live external display session";
    default:
        return "unknown";
    }
}

agx_status agx_dflip_probe_parse(int64_t x0, const uint64_t r[6], uint32_t w, uint32_t h, struct agx_dflip_probe *p, const char **why)
{
    const char *dummy;

    if (!why)
        why = &dummy;
    *why = "-";
    if (!p || !r) {
        *why = "no buffer";
        return AGX_EINVAL;
    }
    p->caps = (uint32_t)r[0];
    p->slots = (uint32_t)r[1];
    p->intid = (uint32_t)r[2];
    p->w = (uint32_t)r[3];
    p->h = (uint32_t)(r[3] >> 32);
    p->stride = (uint32_t)r[4];
    p->version = (uint32_t)(r[5] & 0xffffu);
    p->hz = (uint32_t)((r[5] >> 16) & 0xffffu);
    if (x0 != 0) {
        *why = agx_dflip_err_name(x0);
        return AGX_EINVAL;
    }
    if (p->version != AGX_DFLIP_VERSION) {
        *why = "unknown service version";
        return AGX_EINVAL;
    }
    if (!(p->caps & AGX_DFLIP_CAP_SHOW)) {
        *why = "no live display session (caps 0)";
        return AGX_EINVAL;
    }
    if (p->w != w || p->h != h) {
        *why = "the panel is not the boot mode";
        return AGX_EINVAL;
    }
    if (p->slots < 2) {
        *why = "fewer than 2 slots";
        return AGX_EINVAL;
    }
    return AGX_OK;
}

static _Bool hz_ok(uint32_t hz)
{
    return hz == 60u || hz == 120u;
}

uint32_t agx_dflip_refresh(const struct agx_dflip_probe *p, uint32_t reg_hz)
{
    if (hz_ok(reg_hz))
        return reg_hz;
    if (p && hz_ok(p->hz))
        return p->hz;
    return 60u;
}

void agx_dflip_show_args(uint8_t slot, uint32_t w, uint32_t h, uint32_t stride, uint64_t a[5])
{
    a[0] = slot;
    a[1] = (uint64_t)(w & 0xffffu) | ((uint64_t)(h & 0xffffu) << 16) | ((uint64_t)AGX_DFLIP_FMT_BGRA << 32);
    a[2] = stride;
    a[3] = 0; /* src rect: the whole panel */
    a[4] = 0; /* dst rect: the whole panel */
}

void agx_dflip_map_args(uint8_t slot, uint64_t pa, uint64_t bytes, uint64_t a[5])
{
    a[0] = slot;
    a[1] = pa;
    a[2] = bytes;
    a[3] = 0;
    a[4] = 0;
}

uint32_t agx_dflip_stride(uint32_t w)
{
    return (w * 4u + 63u) & ~63u;
}

uint64_t agx_dflip_surface_bytes(uint32_t w, uint32_t h, uint32_t stride)
{
    uint64_t n;

    if (w == 0 || h == 0 || (stride & 63u) || stride < w * 4u)
        return 0;
    n = ((uint64_t)stride * h + AGX_DFLIP_PAGE - 1) & ~(AGX_DFLIP_PAGE - 1);
    return n <= AGX_DFLIP_MAX_BYTES ? n : 0;
}

void agx_dflip_status_decode(const uint64_t r[6], struct agx_dflip_status *s)
{
    s->seq_sub = (uint32_t)r[0];
    s->seq_done = (uint32_t)r[1];
    s->state = (uint32_t)(r[2] & 0xffu);
    s->err = (uint32_t)(r[2] >> 8);
    s->t_done_us = r[3];
    s->shown = (uint32_t)r[4];
    s->committed = (uint32_t)(r[4] >> 32);
    s->events = (uint32_t)r[5];
}

/* ---- W3 (v2): displays 1..4 and the display events ---- */

uint32_t agx_dflip_x1(uint32_t op, uint32_t display)
{
    return (op & 0xffffu) | ((display & 0xffu) << AGX_DFLIP_DISP_SHIFT);
}

uint32_t agx_dflip_x1_op(uint32_t x1)
{
    return x1 & 0xffffu;
}

uint32_t agx_dflip_x1_display(uint32_t x1)
{
    return (x1 >> AGX_DFLIP_DISP_SHIFT) & 0xffu;
}

agx_status agx_dflip_xprobe_decode(int64_t x0, const uint64_t r[6], struct agx_dflip_xprobe *p)
{
    if (!p)
        return AGX_EINVAL;
    *p = (struct agx_dflip_xprobe){0};
    if (!r || x0 != 0)
        return AGX_EINVAL;
    p->attached = (r[0] & AGX_DFLIP_XP_ATTACHED) != 0;
    p->linked = (r[0] & AGX_DFLIP_XP_LINKED) != 0;
    p->modeset = (r[0] & AGX_DFLIP_XP_MODESET) != 0;
    p->dead = (r[0] & AGX_DFLIP_XP_DEAD) != 0;
    p->bound = (r[0] & AGX_DFLIP_XP_BOUND) != 0;
    p->flip = (r[0] & AGX_DFLIP_XP_FLIP) != 0;
    p->home = (r[0] & AGX_DFLIP_XP_HOME) != 0;
    p->link_stage = (uint32_t)((r[0] >> AGX_DFLIP_XP_STAGE_SHIFT) & 0xfu);
    p->state = (uint32_t)(r[1] & 0xffu);
    p->step = (uint32_t)((r[1] >> 8) & 0xffu);
    p->sess = (uint32_t)((r[1] >> 16) & 0xffu);
    p->pipes = (uint32_t)((r[1] >> 24) & 0xffu);
    p->hz = (uint32_t)(r[1] >> 32);
    p->w = (uint32_t)r[2];
    p->h = (uint32_t)(r[2] >> 32);
    p->mm_stage = (uint32_t)(r[3] & 0xffu);
    p->mm_why = (uint32_t)((r[3] >> 8) & 0xffu);
    p->mm_rc = (int32_t)(int8_t)((r[3] >> 16) & 0xffu);
    p->mm_picked = (uint32_t)((r[3] >> 24) & 0xffu);
    p->n_timings = (uint32_t)((r[3] >> 32) & 0xffffu);
    p->n_colors = (uint32_t)((r[3] >> 48) & 0xffffu);
    p->nslots = (uint32_t)(r[4] & 0xffu);
    p->home_slot = (uint32_t)((r[4] >> 8) & 0xffu);
    p->mode_gen = (uint32_t)(r[4] >> 32);
    return AGX_OK;
}

_Bool agx_dflip_probe_has_displays(const struct agx_dflip_probe *p)
{
    return p && (p->caps & AGX_DFLIP_CAP_DISPLAYS) ? 1 : 0;
}

void agx_dflip_modes_args(uint32_t index, uint64_t a[5])
{
    a[0] = index;
    a[1] = a[2] = a[3] = a[4] = 0;
}

agx_status agx_dflip_modes_decode(int64_t x0, const uint64_t r[6], struct agx_dflip_mode_entry *e)
{
    if (!e)
        return AGX_EINVAL;
    *e = (struct agx_dflip_mode_entry){0};
    if (!r || x0 != 0)
        return AGX_EINVAL;
    e->w = (uint32_t)r[0];
    e->h = (uint32_t)(r[0] >> 32);
    e->hz_q16 = (uint32_t)r[1];
    e->valid = (uint32_t)(r[1] >> 32) != 0;
    e->raw4 = (uint32_t)r[2];
    e->raw5 = (uint32_t)(r[2] >> 32);
    e->count = (uint32_t)r[3];
    return AGX_OK;
}

void agx_dflip_set_mode_args(uint32_t w, uint32_t h, uint32_t hz, uint64_t a[5])
{
    a[0] = (uint64_t)(w & 0xffffu) | ((uint64_t)(h & 0xffffu) << 16) | ((uint64_t)(hz & 0xffffu) << 32);
    a[1] = a[2] = a[3] = a[4] = 0;
}

agx_status agx_dflip_set_mode_decode(int64_t x0, const uint64_t r[6], _Bool *started)
{
    if (!started || !r || x0 != 0 || r[0] > 1u)
        return AGX_EINVAL;
    *started = r[0] == 1u;
    return AGX_OK;
}

void agx_dflip_edid_chunk_args(uint32_t idx, uint64_t a[5])
{
    a[0] = idx;
    a[1] = a[2] = a[3] = a[4] = 0;
}

agx_status agx_dflip_edid_chunk_decode(int64_t x0, const uint64_t r[6], uint32_t idx, uint8_t *buf, uint32_t cap, uint32_t *total)
{
    uint32_t len, off, n, i;

    if (!r || !total || x0 != 0)
        return AGX_EINVAL;
    *total = 0;
    if ((r[0] & 0xffffu) == 0 && (r[0] >> 16) == 0)
        return AGX_OK; /* none */
    if ((r[0] & 0xffffu) != 1u || (r[0] >> 32))
        return AGX_EINVAL;
    len = (uint32_t)(r[0] >> 16);
    if (!buf || len == 0 || len > 1024u || len % 128u || idx >= (len + AGX_DFLIP_EDID_CHUNK_BYTES - 1u) / AGX_DFLIP_EDID_CHUNK_BYTES)
        return AGX_EINVAL;
    off = idx * AGX_DFLIP_EDID_CHUNK_BYTES;
    n = len - off < AGX_DFLIP_EDID_CHUNK_BYTES ? len - off : AGX_DFLIP_EDID_CHUNK_BYTES;
    if (off + n > cap)
        return AGX_EINVAL;
    for (i = 0; i < n; i++)
        buf[off + i] = (uint8_t)(r[1 + i / 8u] >> (8u * (i % 8u)));
    *total = len;
    return AGX_OK;
}

void agx_dflip_ev_args(_Bool arm, uint64_t a[5])
{
    a[0] = arm ? 1u : 0u;
    a[1] = a[2] = a[3] = a[4] = 0;
}

agx_status agx_dflip_ev_decode(int64_t x0, const uint64_t r[6], uint32_t *mask, _Bool *armed)
{
    if (!mask || !armed || !r || x0 != 0)
        return AGX_EINVAL;
    *mask = (uint32_t)r[0];
    *armed = (r[1] & 1u) != 0;
    return AGX_OK;
}

/* ---- flip buffers (075) ---- */

void agx_dflip_ring_init(struct agx_dflip_ring *r, uint32_t nbuf)
{
    uint32_t i;

    r->nbuf = (uint8_t)(nbuf < 2u ? 2u : nbuf > AGX_DFLIP_NBUF_MAX ? AGX_DFLIP_NBUF_MAX : nbuf);
    r->front = AGX_DFLIP_SLOT_BOOT;
    r->inflight = AGX_DFLIP_NONE;
    for (i = 0; i < AGX_DFLIP_NBUF_MAX; i++)
        r->free_us[i] = 0;
    agx_dflip_ring_invalidate(r);
}

void agx_dflip_ring_invalidate(struct agx_dflip_ring *r)
{
    uint32_t i;

    for (i = 0; i < AGX_DFLIP_NBUF_MAX; i++) {
        r->stale[i] = 1;
        r->nd[i] = 0;
        r->ptr[i].left = r->ptr[i].top = r->ptr[i].right = r->ptr[i].bottom = 0;
    }
    r->pending = AGX_DFLIP_NONE;
}

uint8_t agx_dflip_ring_pick(const struct agx_dflip_ring *r)
{
    uint8_t best = AGX_DFLIP_NONE, i;

    if (r->pending < r->nbuf)
        return r->pending;
    for (i = 0; i < r->nbuf; i++) {
        if (i == r->front || i == r->inflight)
            continue;
        if (best == AGX_DFLIP_NONE || r->free_us[i] < r->free_us[best])
            best = i;
    }
    return best;
}

uint32_t agx_dflip_ring_plan(const struct agx_dflip_ring *r, uint8_t slot, const struct agx_fb_rect *cur, uint32_t n, _Bool cur_all, struct agx_fb_rect *out, uint32_t cap,
                             _Bool *all)
{
    uint32_t k = 0, i;

    *all = 0;
    if (slot >= r->nbuf || cur_all || r->stale[slot] || n > AGX_DFLIP_RECTS || (n && !cur) || !out || r->nd[slot] + n > cap) {
        *all = 1;
        return 0;
    }
    for (i = 0; i < r->nd[slot]; i++)
        out[k++] = r->dmg[slot][i];
    for (i = 0; i < n; i++)
        out[k++] = cur[i];
    return k;
}

void agx_dflip_ring_written(struct agx_dflip_ring *r, uint8_t slot, const struct agx_fb_rect *cur, uint32_t n, _Bool cur_all)
{
    _Bool every = (cur_all || n > AGX_DFLIP_RECTS || (n && !cur)) ? 1 : 0;
    uint32_t o, i;

    if (slot >= r->nbuf)
        return;
    for (o = 0; o < r->nbuf; o++) {
        if (o == slot || r->stale[o])
            continue;
        if (every || r->nd[o] + n > AGX_DFLIP_DMG) {
            r->stale[o] = 1;
            r->nd[o] = 0;
            continue;
        }
        for (i = 0; i < n; i++)
            r->dmg[o][r->nd[o]++] = cur[i];
    }
    r->stale[slot] = 0;
    r->nd[slot] = 0;
    if (slot != r->inflight && slot != r->front)
        r->pending = slot; /* the slot of the flip in flight (a late frame, two buffers) shows with that flip */
}

void agx_dflip_ring_damage(struct agx_dflip_ring *r, const struct agx_fb_rect *cur, uint32_t n, _Bool cur_all)
{
    _Bool every = (cur_all || n > AGX_DFLIP_RECTS || (n && !cur)) ? 1 : 0;
    uint32_t o, i;

    for (o = 0; o < r->nbuf; o++) {
        if (r->stale[o])
            continue;
        if (every || r->nd[o] + n > AGX_DFLIP_DMG) {
            r->stale[o] = 1;
            r->nd[o] = 0;
            continue;
        }
        for (i = 0; i < n; i++)
            r->dmg[o][r->nd[o]++] = cur[i];
    }
}

void agx_dflip_ring_posted(struct agx_dflip_ring *r, uint8_t slot)
{
    r->inflight = slot;
    if (r->pending == slot)
        r->pending = AGX_DFLIP_NONE;
}

void agx_dflip_ring_done(struct agx_dflip_ring *r, uint64_t t_us, uint32_t hold_us)
{
    uint8_t old = r->front;

    if (r->inflight == AGX_DFLIP_NONE)
        return;
    r->front = r->inflight;
    r->inflight = AGX_DFLIP_NONE;
    if (old < r->nbuf && old != r->front)
        r->free_us[old] = t_us + hold_us;
}

uint32_t agx_dflip_hold_us(uint32_t hz, uint32_t periods)
{
    uint32_t h = hz ? hz : 60u;

    return periods * ((1000000u + h / 2u) / h) + 500u;
}

/* ---- one swap at the display at a time (077) ---- */

uint32_t agx_dflip_gate_us(uint32_t hz, uint32_t pct)
{
    uint32_t h = hz ? hz : 60u;

    if (pct > 300u)
        pct = 300u;
    return (uint32_t)(((uint64_t)pct * 1000000u / 100u + h / 2u) / h);
}

uint32_t agx_dflip_hold_periods(uint32_t reg, _Bool el2_latch, uint32_t gate_us)
{
    if (reg <= 3u)
        return reg;
    return el2_latch && gate_us ? 0u : 1u;
}

uint64_t agx_dflip_gate_left(uint64_t now_us, uint64_t done_us, uint32_t gate_us)
{
    if (!gate_us || !done_us || now_us >= done_us + gate_us)
        return 0;
    return done_us + gate_us - now_us;
}

/* ---- 083 (DISPLAY.md 10.20) ---- */

uint8_t agx_dflip_ring_pick_now(const struct agx_dflip_ring *r, uint64_t now_us, uint64_t *free_at_us)
{
    uint8_t s = agx_dflip_ring_pick(r);

    if (free_at_us)
        *free_at_us = UINT64_MAX;
    if (s == AGX_DFLIP_NONE)
        return AGX_DFLIP_NONE;
    if (s == r->pending || r->free_us[s] <= now_us)
        return s;
    if (free_at_us)
        *free_at_us = r->free_us[s];
    return AGX_DFLIP_NONE;
}

enum agx_dflip_post agx_dflip_post_rule(_Bool pending, _Bool latch, uint32_t tick_n, uint32_t pend_tick, _Bool in_flight)
{
    if (!pending)
        return AGX_DFLIP_POST_IDLE;
    if (latch && tick_n == pend_tick)
        return AGX_DFLIP_POST_TICK;
    if (in_flight)
        return AGX_DFLIP_POST_FLIP;
    return AGX_DFLIP_POST_NOW;
}

uint32_t agx_dflip_hold_grid_us(uint32_t hz, _Bool gone, uint32_t margin_us)
{
    uint32_t cap = agx_dflip_hold_us(hz, 1u), h;

    if (gone)
        return 500u;
    h = margin_us + 1500u;
    return h > cap ? cap : h;
}

/* ---- the flip in flight ---- */

_Bool agx_dflip_seq_ge(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) >= 0;
}

enum agx_dflip_wait agx_dflip_wait_judge(uint32_t seq_want, uint32_t seq_done, uint32_t ev, uint64_t now_us, uint64_t show_us, uint64_t wait_us, uint32_t budget_us, _Bool late_ok)
{
    if (ev & AGX_DFLIP_EV_DEAD)
        return AGX_DFLIP_WAIT_DEAD;
    if (agx_dflip_seq_ge(seq_done, seq_want))
        return (ev & AGX_DFLIP_EV_FAIL) ? AGX_DFLIP_WAIT_FAIL : AGX_DFLIP_WAIT_READY;
    if (now_us >= show_us && now_us - show_us >= AGX_DFLIP_STALL_US)
        return AGX_DFLIP_WAIT_STALL;
    if (late_ok && now_us >= wait_us && now_us - wait_us >= budget_us)
        return AGX_DFLIP_WAIT_LATE;
    return AGX_DFLIP_WAIT_MORE;
}

uint32_t agx_dflip_budget_us(uint32_t hz)
{
    uint32_t b = 2000000u / (hz ? hz : 60u);

    return b < 34000u ? b : 34000u;
}

const char *agx_dflip_wait_name(enum agx_dflip_wait w)
{
    switch (w) {
        case AGX_DFLIP_WAIT_READY: return "ready";
        case AGX_DFLIP_WAIT_MORE: return "in flight";
        case AGX_DFLIP_WAIT_LATE: return "late";
        case AGX_DFLIP_WAIT_STALL: return "flips stalled (a flip in flight for 500 ms)";
        case AGX_DFLIP_WAIT_FAIL: return "a flip was refused (EV_FAIL): the boot framebuffer is on screen";
        case AGX_DFLIP_WAIT_DEAD: return "the service is dead (DEAD)";
        default: return "?";
    }
}

uint8_t agx_dflip_copy_slot(uint32_t shown)
{
    return shown < AGX_DFLIP_NBUF_MAX ? (uint8_t)shown : (uint8_t)AGX_DFLIP_SLOT_BOOT;
}

_Bool agx_dflip_health_due(uint64_t now_us, uint64_t start_us, uint64_t last_us, _Bool changed)
{
    uint64_t every = (now_us - start_us < 20000000ull) ? 1000000ull : 10000000ull;

    if (!changed)
        return 0;
    return last_us == 0 || now_us - last_us >= every;
}

/* ---- latency, period, patterns ---- */

void agx_dflip_lat_add(struct agx_dflip_lat *l, uint64_t us)
{
    static const uint32_t edge_ms[AGX_DFLIP_LAT_BUCKETS - 1] = {2, 4, 8, 16, 33, 66, 133};
    uint32_t b = 0, u = us > 0xffffffffull ? 0xffffffffu : (uint32_t)us;

    while (b < AGX_DFLIP_LAT_BUCKETS - 1 && us >= (uint64_t)edge_ms[b] * 1000u)
        b++;
    l->hist[b]++;
    if (l->n == 0 || u < l->min_us)
        l->min_us = u;
    if (u > l->max_us)
        l->max_us = u;
    l->n++;
    l->sum_us += us;
}

uint32_t agx_dflip_period_100ns(uint32_t hz)
{
    return hz ? (10000000u + hz / 2u) / hz : 0u;
}

agx_status agx_dflip_checker(uint8_t *fb, uint32_t pitch, uint32_t w, uint32_t h, uint32_t cell)
{
    uint32_t x, y;

    if (!fb || cell == 0 || w == 0 || pitch < w * 4u)
        return AGX_EINVAL;
    for (y = 0; y < h; y++) {
        uint32_t *row = (uint32_t *)(void *)(fb + (uint64_t)y * pitch);

        for (x = 0; x < w; x++)
            row[x] = (((x / cell) + (y / cell)) & 1u) ? 0x00000000u : 0x00ffffffu;
    }
    return AGX_OK;
}

/* ---- pacing (075) ---- */

uint64_t agx_dflip_tick_target(uint64_t anchor, uint32_t hz, uint64_t k)
{
    return anchor + k * 10000000ull / (hz ? hz : 60u);
}

uint64_t agx_dflip_tick_next(uint64_t now, uint64_t anchor, uint32_t hz, uint64_t *k, uint32_t *skipped)
{
    uint64_t t;

    (*k)++;
    t = agx_dflip_tick_target(anchor, hz, *k);
    if (t <= now) {
        /* passed over: jump straight to the first target after now */
        uint64_t h = hz ? hz : 60u, nk = ((now - anchor) * h) / 10000000ull + 1u;

        if (nk < *k)
            nk = *k;
        if (skipped)
            *skipped += (uint32_t)(nk - *k);
        *k = nk;
        t = agx_dflip_tick_target(anchor, hz, *k);
        while (t <= now) {
            (*k)++;
            if (skipped)
                (*skipped)++;
            t = agx_dflip_tick_target(anchor, hz, *k);
        }
    }
    return t - now;
}

uint64_t agx_dflip_ticks_100ns(uint64_t d, uint64_t f)
{
    return f ? (d / f) * 10000000ull + ((d % f) * 10000000ull) / f : 0;
}

const uint32_t agx_dflip_pace_edge_us[AGX_DFLIP_PACE_BUCKETS - 1] = {1000, 4000, 7333, 8000, 8667, 9333, 12500, 15667, 16333, 17000, 17667, 25000, 33333};

void agx_dflip_pace_add(struct agx_dflip_pace *p, uint64_t us)
{
    uint32_t b = 0, u = us > 0xffffffffull ? 0xffffffffu : (uint32_t)us;

    while (b < AGX_DFLIP_PACE_BUCKETS - 1 && u >= agx_dflip_pace_edge_us[b])
        b++;
    p->b[b]++;
    if (p->n == 0 || u < p->min_us)
        p->min_us = u;
    if (u > p->max_us)
        p->max_us = u;
    p->n++;
    p->sum_us += u;
}

struct pace_txt {
    char *p;
    uint32_t cap, len;
};

static void txt_ch(struct pace_txt *t, char c)
{
    if (t->len + 1u < t->cap)
        t->p[t->len++] = c;
}

static void txt_str(struct pace_txt *t, const char *s)
{
    while (*s)
        txt_ch(t, *s++);
}

static void txt_dec(struct pace_txt *t, uint64_t v)
{
    char d[20];
    unsigned n = 0;

    do {
        d[n++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v && n < sizeof d);
    while (n)
        txt_ch(t, d[--n]);
}

uint32_t agx_dflip_pace_line(char *out, uint32_t cap, const char *name, const struct agx_dflip_pace *p)
{
    struct pace_txt t = {out, cap, 0};
    uint32_t i;

    if (!out || cap == 0)
        return 0;
    txt_str(&t, name);
    txt_str(&t, " n ");
    txt_dec(&t, p->n);
    txt_str(&t, " mean ");
    txt_dec(&t, p->n ? p->sum_us / p->n : 0);
    txt_str(&t, " min ");
    txt_dec(&t, p->n ? p->min_us : 0);
    txt_str(&t, " max ");
    txt_dec(&t, p->max_us);
    txt_str(&t, " h ");
    for (i = 0; i < AGX_DFLIP_PACE_BUCKETS; i++) {
        if (i)
            txt_ch(&t, '/');
        txt_dec(&t, p->b[i]);
    }
    out[t.len] = 0;
    return t.len;
}

/* 076 (DISPLAY.md 10.15) */
uint64_t agx_dflip_vsync_count(uint64_t qpc, uint64_t qpf, uint32_t hz)
{
    uint64_t h = hz ? hz : 60u;

    return qpf ? (qpc / qpf) * h + ((qpc % qpf) * h) / qpf : 0;
}

uint64_t agx_dflip_tick_phase_anchor(uint64_t now_qpc, uint64_t t0_qpc, uint64_t qpf, uint32_t hz, uint32_t phase_pct)
{
    uint64_t h = hz ? hz : 60u, k, b, off, t;

    if (!qpf || now_qpc < t0_qpc)
        return 0;
    if (phase_pct > 99u)
        phase_pct = 99u;
    /* the grid boundary k sits at ceil(k * qpf / h) (the first QPC whose count is k); the tick goes phase_pct of a period after the boundary at or before now */
    k = agx_dflip_vsync_count(now_qpc, qpf, hz);
    for (;;) {
        b = (k / h) * qpf + ((k % h) * qpf + h - 1u) / h;
        off = (qpf * phase_pct) / (100u * h);
        t = b + off;
        if (t >= now_qpc)
            break;
        k++;
    }
    return agx_dflip_ticks_100ns(t - t0_qpc, qpf);
}

enum agx_dflip_cache agx_dflip_cache_mode(uint32_t reg)
{
    return reg == 1u ? AGX_DFLIP_CACHE_CLEAN : reg == 2u ? AGX_DFLIP_CACHE_OLD : AGX_DFLIP_CACHE_WC;
}

const char *agx_dflip_cache_name(enum agx_dflip_cache m)
{
    switch (m) {
        case AGX_DFLIP_CACHE_WC: return "write-combined, cleaned at allocation, DSB SY after every build";
        case AGX_DFLIP_CACHE_CLEAN: return "cached, DC CIVAC over the written rows and DSB SY after every build";
        case AGX_DFLIP_CACHE_OLD: return "write-combined, DSB SY in the hypercall only (078)";
        default: return "?";
    }
}

_Bool agx_dflip_rows_span(const struct agx_fb_rect *r, uint32_t stride, uint32_t h, uint64_t *off, uint64_t *len)
{
    int64_t t, b;

    *off = *len = 0;
    if (!r || r->right <= r->left || r->bottom <= r->top)
        return 0;
    t = r->top < 0 ? 0 : r->top;
    b = (int64_t)r->bottom > (int64_t)h ? (int64_t)h : r->bottom;
    if (b <= t)
        return 0;
    *off = (uint64_t)t * stride;
    *len = (uint64_t)(b - t) * stride;
    return 1;
}

/* ---- the grid cadence (079) ---- */
uint32_t agx_dflip_grid_gate_us(uint32_t hz, uint32_t margin_us)
{
    uint32_t period = agx_dflip_gate_us(hz, 100u);

    return margin_us >= period / 2u ? period - period / 2u : period - margin_us;
}

int64_t agx_dflip_grid_phase_ns(int64_t t_ns, uint32_t hz)
{
    int64_t h = hz ? (int64_t)hz : 60, x = t_ns * h, k = x / 1000000000ll;

    if (x % 1000000000ll < 0)
        k--;
    return (x - k * 1000000000ll) / h;
}

void agx_dflip_drift_add(struct agx_dflip_drift *d, int64_t t_ns, uint32_t hz)
{
    int64_t period = 1000000000ll / (hz ? (int64_t)hz : 60), p = agx_dflip_grid_phase_ns(t_ns, hz), step;

    if (!d->n) {
        d->ph_first = d->ph_last = d->ph_min = d->ph_max = p;
        d->t_first = t_ns;
    } else {
        step = p - d->ph_raw;
        if (step > period / 2) {
            step -= period;
            d->wraps++;
        } else if (step < -period / 2) {
            step += period;
            d->wraps++;
        }
        d->ph_last += step;
        if (p < d->ph_min)
            d->ph_min = p;
        if (p > d->ph_max)
            d->ph_max = p;
    }
    d->ph_raw = p;
    d->ph_sum += p;
    d->t_last = t_ns;
    d->n++;
    {
        int64_t tm = (t_ns - d->t_first) / 1000000, pu = (d->ph_last - d->ph_first) / 1000;

        d->st += tm;
        d->sp += pu;
        d->stt += tm * tm;
        d->stp += tm * pu;
    }
}

int64_t agx_dflip_drift_ns_per_s(const struct agx_dflip_drift *d)
{
    int64_t n = (int64_t)d->n, num, den;

    if (d->n < 2)
        return 0;
    /* the least-squares slope of the unwrapped phase (us) over time (ms) = us per ms; x 1e6 = ns per s (num stays below 9e18 for windows of seconds) */
    num = n * d->stp - d->st * d->sp;
    den = n * d->stt - d->st * d->st;
    if (den <= 0)
        return 0;
    return num * 1000 / den * 1000;
}

int64_t agx_dflip_ticks_ns(int64_t d, uint64_t f)
{
    uint64_t a = (uint64_t)(d < 0 ? -d : d), r;

    if (!f)
        return 0;
    r = a / f * 1000000000ull + a % f * 1000000000ull / f;
    return d < 0 ? -(int64_t)r : (int64_t)r;
}
