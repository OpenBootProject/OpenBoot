// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DISPLAY.md 10.15 (076): the hardware pointer of the display-only path, the pure part (agx_dcur.h). */
#include "agx_dcur.h"
#include <string.h>

static uint32_t one_flag(uint32_t f)
{
    f &= AGX_DCUR_F_MONO | AGX_DCUR_F_COLOR | AGX_DCUR_F_MASKED;
    return (f == AGX_DCUR_F_MONO || f == AGX_DCUR_F_COLOR || f == AGX_DCUR_F_MASKED) ? f : 0u;
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

agx_status agx_dcur_convert(uint32_t flags, uint32_t w, uint32_t h, uint32_t pitch, const uint8_t *px, uint32_t xhot, uint32_t yhot, struct agx_dcur_shape *out)
{
    uint32_t kind = one_flag(flags), x, y, i;

    if (!kind || !px || !out || w == 0 || h == 0 || w > AGX_DCUR_MAX || h > AGX_DCUR_MAX)
        return AGX_EINVAL;
    if (pitch < (kind == AGX_DCUR_F_MONO ? (w + 7u) / 8u : w * 4u))
        return AGX_EINVAL;
    out->w = w;
    out->h = h;
    out->xhot = xhot;
    out->yhot = yhot;
    out->blend = kind == AGX_DCUR_F_COLOR;
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            i = y * w + x;
            if (kind == AGX_DCUR_F_MONO) {
                uint32_t bit = 0x80u >> (x & 7u);
                _Bool am = (px[y * pitch + x / 8u] & bit) != 0, xm = (px[(h + y) * pitch + x / 8u] & bit) != 0;

                out->p0[i] = am ? 0x00ffffffu : 0u;
                out->p1[i] = xm ? 0x00ffffffu : 0u;
            } else {
                uint32_t v = rd32(px + y * pitch + x * 4u);

                if (kind == AGX_DCUR_F_COLOR) {
                    out->p0[i] = v;
                    out->p1[i] = 0;
                } else {
                    out->p0[i] = (v >> 24) >= 0x80u ? 0x00ffffffu : 0u; /* MaskedColor: the alpha byte is the mask (0 replace, 0xFF XOR) */
                    out->p1[i] = v & 0x00ffffffu;
                }
            }
        }
    }
    return AGX_OK;
}

struct agx_fb_rect agx_dcur_rect(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t sw, uint32_t sh)
{
    struct agx_fb_rect r = {0, 0, 0, 0};
    int64_t l = x, t = y, rr = (int64_t)x + w, b = (int64_t)y + h;

    if (l < 0)
        l = 0;
    if (t < 0)
        t = 0;
    if (rr > (int64_t)sw)
        rr = sw;
    if (b > (int64_t)sh)
        b = sh;
    if (l >= rr || t >= b)
        return r;
    r.left = (int32_t)l;
    r.top = (int32_t)t;
    r.right = (int32_t)rr;
    r.bottom = (int32_t)b;
    return r;
}

_Bool agx_dcur_empty(const struct agx_fb_rect *r)
{
    return !r || r->right <= r->left || r->bottom <= r->top;
}

uint64_t agx_dcur_area(const struct agx_fb_rect *r)
{
    return agx_dcur_empty(r) ? 0u : (uint64_t)(r->right - r->left) * (uint64_t)(r->bottom - r->top);
}

struct agx_fb_rect agx_dcur_union(const struct agx_fb_rect *a, const struct agx_fb_rect *b)
{
    struct agx_fb_rect u = {0, 0, 0, 0};

    if (agx_dcur_empty(a))
        return agx_dcur_empty(b) ? u : *b;
    if (agx_dcur_empty(b))
        return *a;
    u.left = a->left < b->left ? a->left : b->left;
    u.top = a->top < b->top ? a->top : b->top;
    u.right = a->right > b->right ? a->right : b->right;
    u.bottom = a->bottom > b->bottom ? a->bottom : b->bottom;
    return u;
}

void agx_dcur_save(const uint8_t *fb, uint32_t pitch, const struct agx_fb_rect *r, uint32_t *save)
{
    uint32_t w, y, x;

    if (agx_dcur_empty(r) || !fb || !save || agx_dcur_area(r) > AGX_DCUR_PX)
        return;
    w = (uint32_t)(r->right - r->left);
    for (y = 0; y < (uint32_t)(r->bottom - r->top); y++) {
        const uint32_t *row = (const uint32_t *)(fb + (uint64_t)(r->top + y) * pitch) + r->left;

        for (x = 0; x < w; x++)
            save[y * w + x] = row[x];
    }
}

void agx_dcur_restore(uint8_t *fb, uint32_t pitch, const struct agx_fb_rect *r, const uint32_t *save)
{
    uint32_t w, y, x;

    if (agx_dcur_empty(r) || !fb || !save || agx_dcur_area(r) > AGX_DCUR_PX)
        return;
    w = (uint32_t)(r->right - r->left);
    for (y = 0; y < (uint32_t)(r->bottom - r->top); y++) {
        uint32_t *row = (uint32_t *)(fb + (uint64_t)(r->top + y) * pitch) + r->left;

        for (x = 0; x < w; x++)
            row[x] = save[y * w + x];
    }
}

static uint32_t blend(uint32_t s, uint32_t d)
{
    uint32_t a = s >> 24, ia = 255u - a, o = d & 0xff000000u, c;
    unsigned sh;

    for (sh = 0; sh < 24; sh += 8) {
        c = (((s >> sh) & 0xffu) * a + ((d >> sh) & 0xffu) * ia + 127u) / 255u;
        o |= c << sh;
    }
    return o;
}

void agx_dcur_draw(uint8_t *fb, uint32_t pitch, const struct agx_fb_rect *r, int32_t x, int32_t y, const struct agx_dcur_shape *s, const uint32_t *clean)
{
    uint32_t w, row_i, col;

    if (agx_dcur_empty(r) || !fb || !s || !clean || agx_dcur_area(r) > AGX_DCUR_PX)
        return;
    w = (uint32_t)(r->right - r->left);
    for (row_i = 0; row_i < (uint32_t)(r->bottom - r->top); row_i++) {
        uint32_t *out = (uint32_t *)(fb + (uint64_t)(r->top + row_i) * pitch) + r->left;
        uint32_t sy = (uint32_t)(r->top + (int32_t)row_i - y);

        for (col = 0; col < w; col++) {
            uint32_t sx = (uint32_t)(r->left + (int32_t)col - x), i = sy * s->w + sx, d = clean[row_i * w + col];

            out[col] = s->blend ? blend(s->p0[i], d) : (d & 0xff000000u) | (((d & s->p0[i]) ^ s->p1[i]) & 0x00ffffffu);
        }
    }
}

static struct agx_fb_rect new_rect(const struct agx_dcur_shape *s, int32_t x, int32_t y, uint32_t w, uint32_t h)
{
    struct agx_fb_rect e = {0, 0, 0, 0};

    return s ? agx_dcur_rect(x, y, s->w, s->h, w, h) : e;
}

struct agx_fb_rect agx_dcur_frame_rect(const struct agx_dcur_state *st, const struct agx_dcur_shape *s, int32_t x, int32_t y, uint32_t w, uint32_t h)
{
    struct agx_fb_rect nr = new_rect(s, x, y, w, h);

    return agx_dcur_union(&st->drawn, &nr);
}

void agx_dcur_put_over(uint8_t *dst, uint32_t dpitch, const uint8_t *clean_src, uint32_t cpitch, uint32_t w, uint32_t h, const struct agx_dcur_shape *s, int32_t x, int32_t y,
                       struct agx_dcur_state *st)
{
    struct agx_fb_rect nr = new_rect(s, x, y, w, h);

    if (!agx_dcur_empty(&nr)) {
        agx_dcur_save(clean_src, cpitch, &nr, st->clean);
        agx_dcur_draw(dst, dpitch, &nr, x, y, s, st->clean);
    }
    st->drawn = nr;
}

void agx_dcur_move_in_place(uint8_t *dst, uint32_t dpitch, uint32_t w, uint32_t h, const struct agx_dcur_shape *s, int32_t x, int32_t y, struct agx_dcur_state *st)
{
    agx_dcur_restore(dst, dpitch, &st->drawn, st->clean);
    agx_dcur_put_over(dst, dpitch, dst, dpitch, w, h, s, x, y, st);
}

agx_status agx_dcur_build(struct agx_dflip_ring *r, uint8_t *const *buf, uint32_t stride, uint8_t t, const uint8_t *shadow, uint32_t spitch, uint32_t w, uint32_t h,
                          const struct agx_dcur_shape *s, int32_t x, int32_t y, uint32_t *scratch, uint64_t *copied, _Bool *whole)
{
    return agx_dcur_build_bb(r, buf, stride, t, shadow, spitch, w, h, s, x, y, scratch, copied, whole, NULL);
}

agx_status agx_dcur_build_bb(struct agx_dflip_ring *r, uint8_t *const *buf, uint32_t stride, uint8_t t, const uint8_t *shadow, uint32_t spitch, uint32_t w, uint32_t h,
                             const struct agx_dcur_shape *s, int32_t x, int32_t y, uint32_t *scratch, uint64_t *copied, _Bool *whole, struct agx_fb_rect *bb)
{
    return agx_dcur_build_ex(r, buf, stride, t, shadow, spitch, w, h, s, x, y, scratch, copied, whole, bb, NULL);
}

agx_status agx_dcur_build_ex(struct agx_dflip_ring *r, uint8_t *const *buf, uint32_t stride, uint8_t t, const uint8_t *shadow, uint32_t spitch, uint32_t w, uint32_t h,
                             const struct agx_dcur_shape *s, int32_t x, int32_t y, uint32_t *scratch, uint64_t *copied, _Bool *whole, struct agx_fb_rect *bb,
                             const struct agx_fb_blitter *bl)
{
    struct agx_fb_rect plan[AGX_DFLIP_DMG + 1], full = {0, 0, 0, 0}, nr;
    uint32_t k, i, np;
    _Bool every = 0;
    agx_status ast;

    full.right = (int32_t)w;
    full.bottom = (int32_t)h;
    if (copied)
        *copied = 0;
    if (whole)
        *whole = 0;
    if (bb)
        bb->left = bb->top = bb->right = bb->bottom = 0;
    if (!r || !buf || t >= r->nbuf || !buf[t] || !shadow || !scratch)
        return AGX_EINVAL;
    np = agx_dcur_empty(&r->ptr[t]) ? 0u : 1u;
    k = agx_dflip_ring_plan(r, t, &r->ptr[t], np, 0, plan, AGX_DFLIP_DMG + 1u, &every);
    ast = agx_fb_blit_with(bl, buf[t], stride, shadow, spitch, w, h, every ? &full : plan, every ? 1u : k);
    if (ast != AGX_OK)
        return ast;
    if (copied)
        for (i = 0; i < (every ? 1u : k); i++)
            *copied += agx_dcur_area(every ? &full : &plan[i]);
    if (whole)
        *whole = every;
    if (bb)
        for (i = 0; i < (every ? 1u : k); i++)
            *bb = agx_dcur_union(bb, every ? &full : &plan[i]);
    nr = new_rect(s, x, y, w, h);
    if (!agx_dcur_empty(&nr)) {
        agx_dcur_save(shadow, spitch, &nr, scratch);
        agx_dcur_draw(buf[t], stride, &nr, x, y, s, scratch);
        if (bb)
            *bb = agx_dcur_union(bb, &nr);
    }
    r->ptr[t] = nr;
    agx_dflip_ring_written(r, t, NULL, 0, 0);
    return AGX_OK;
}

/* ---- 083 (DISPLAY.md 10.20) ---- */

void agx_dcur_lag_clear(struct agx_dcur_lag *lag)
{
    lag->slot = AGX_DFLIP_NONE;
    lag->all = 0;
    lag->n = 0;
    lag->ptr.left = lag->ptr.top = lag->ptr.right = lag->ptr.bottom = 0;
}

_Bool agx_dcur_lagging(const struct agx_dcur_lag *lag)
{
    return lag && lag->slot != AGX_DFLIP_NONE;
}

static _Bool inside(const struct agx_fb_rect *a, const struct agx_fb_rect *b)
{
    return a->left >= b->left && a->top >= b->top && a->right <= b->right && a->bottom <= b->bottom;
}

static _Bool inside_any(const struct agx_fb_rect *a, const struct agx_fb_rect *rc, uint32_t n)
{
    uint32_t i;

    for (i = 0; i < n; i++)
        if (inside(a, &rc[i]))
            return 1;
    return 0;
}

_Bool agx_dcur_direct_ok(const struct agx_dcur_lag *lag, const struct agx_fb_rect *rc, uint32_t n, _Bool all, uint32_t w, uint32_t h, uint32_t pct)
{
    uint64_t area = 0, total = (uint64_t)w * h;
    uint32_t i;

    if (!pct || !w || !h || n > AGX_DFLIP_RECTS || (!all && (!n || !rc)))
        return 0;
    if (!all) {
        for (i = 0; i < n; i++)
            area += agx_dcur_area(&rc[i]);
        if (area > total)
            area = total;
        if (area * 100u < total * pct)
            return 0;
    }
    if (!agx_dcur_lagging(lag) || all)
        return 1;
    if (lag->all)
        return 0;
    for (i = 0; i < lag->n; i++)
        if (!inside_any(&lag->r[i], rc, n))
            return 0;
    return 1;
}

agx_status agx_dcur_build_direct(struct agx_dflip_ring *r, uint8_t *const *buf, uint32_t stride, uint8_t t, const uint8_t *shadow, uint32_t spitch, const uint8_t *src,
                                 uint32_t pitch, uint32_t w, uint32_t h, const struct agx_fb_rect *rc, uint32_t n, _Bool all, const struct agx_dcur_shape *s, int32_t x,
                                 int32_t y, uint32_t *scratch, struct agx_dcur_lag *lag, uint64_t *from_shadow, uint64_t *from_src, struct agx_fb_rect *bb,
                                 const struct agx_fb_blitter *bl)
{
    struct agx_fb_rect plan[AGX_DFLIP_DMG + 1], keep[AGX_DFLIP_DMG + 1], full = {0, 0, 0, 0}, nr, box = {0, 0, 0, 0};
    const struct agx_fb_rect *cur;
    uint32_t k, i, nk = 0, np, ncur;
    _Bool every = 0;
    agx_status ast;

    full.right = (int32_t)w;
    full.bottom = (int32_t)h;
    if (from_shadow)
        *from_shadow = 0;
    if (from_src)
        *from_src = 0;
    if (bb)
        *bb = box;
    if (!r || !buf || t >= r->nbuf || !buf[t] || !shadow || !src || !scratch || !lag || n > AGX_DFLIP_RECTS)
        return AGX_EINVAL;
    cur = all ? &full : rc;
    ncur = all ? 1u : n;
    if (!agx_fb_rects_ok(cur, ncur, w, h) || ncur == 0 || (uint64_t)pitch < (uint64_t)w * 4u)
        return AGX_EINVAL;
    /* the slot's older damage and its old pointer from the shadow, unless the present repaints them anyway; the shadow is current outside rc (the lag is inside rc) */
    if (!all) {
        np = agx_dcur_empty(&r->ptr[t]) ? 0u : 1u;
        k = agx_dflip_ring_plan(r, t, &r->ptr[t], np, 0, plan, AGX_DFLIP_DMG + 1u, &every);
        if (every) {
            keep[0] = full;
            nk = 1;
        } else {
            for (i = 0; i < k; i++)
                if (!inside_any(&plan[i], rc, n))
                    keep[nk++] = plan[i];
        }
        if (nk) {
            ast = agx_fb_blit_with(bl, buf[t], stride, shadow, spitch, w, h, keep, nk);
            if (ast != AGX_OK)
                return ast;
        }
        for (i = 0; i < nk; i++) {
            if (from_shadow)
                *from_shadow += agx_dcur_area(&keep[i]);
            box = agx_dcur_union(&box, &keep[i]);
        }
    }
    ast = agx_fb_blit_with(bl, buf[t], stride, src, pitch, w, h, cur, ncur);
    if (ast != AGX_OK)
        return ast;
    for (i = 0; i < ncur; i++) {
        if (from_src)
            *from_src += agx_dcur_area(&cur[i]);
        box = agx_dcur_union(&box, &cur[i]);
    }
    /* the pointer over the desktop: the shadow's pixels, the present's own inside rc */
    nr = new_rect(s, x, y, w, h);
    if (!agx_dcur_empty(&nr)) {
        uint32_t nw = (uint32_t)(nr.right - nr.left), yy, xx;

        agx_dcur_save(shadow, spitch, &nr, scratch);
        for (i = 0; i < ncur; i++) {
            int32_t l = cur[i].left > nr.left ? cur[i].left : nr.left, tp = cur[i].top > nr.top ? cur[i].top : nr.top;
            int32_t rt = cur[i].right < nr.right ? cur[i].right : nr.right, bt = cur[i].bottom < nr.bottom ? cur[i].bottom : nr.bottom;

            for (yy = (uint32_t)tp; (int32_t)yy < bt; yy++)
                for (xx = (uint32_t)l; (int32_t)xx < rt; xx++)
                    memcpy(&scratch[(yy - (uint32_t)nr.top) * nw + (xx - (uint32_t)nr.left)], src + (uint64_t)yy * pitch + (uint64_t)xx * 4u, 4);
        }
        agx_dcur_draw(buf[t], stride, &nr, x, y, s, scratch);
        memcpy(lag->under, scratch, (size_t)agx_dcur_area(&nr) * 4u);
        box = agx_dcur_union(&box, &nr);
    }
    if (bb)
        *bb = box;
    agx_dflip_ring_damage(r, cur, ncur, all);
    r->ptr[t] = nr;
    agx_dflip_ring_written(r, t, NULL, 0, 0);
    lag->slot = t;
    lag->all = all;
    lag->n = all ? 0u : n;
    for (i = 0; !all && i < n; i++)
        lag->r[i] = rc[i];
    lag->ptr = nr;
    return AGX_OK;
}

agx_status agx_dcur_shadow_refresh(uint8_t *shadow, uint32_t spitch, uint8_t *const *buf, uint32_t stride, uint32_t w, uint32_t h, struct agx_dcur_lag *lag, uint64_t *copied,
                                   const struct agx_fb_blitter *bl)
{
    struct agx_fb_rect full = {0, 0, 0, 0};
    agx_status ast;
    uint32_t i;

    full.right = (int32_t)w;
    full.bottom = (int32_t)h;
    if (copied)
        *copied = 0;
    if (!agx_dcur_lagging(lag))
        return AGX_OK;
    if (!shadow || !buf || lag->slot >= AGX_DFLIP_NBUF_MAX || !buf[lag->slot])
        return AGX_EINVAL;
    ast = agx_fb_blit_with(bl, shadow, spitch, buf[lag->slot], stride, w, h, lag->all ? &full : lag->r, lag->all ? 1u : lag->n);
    if (ast != AGX_OK)
        return ast;
    if (copied)
        for (i = 0; i < (lag->all ? 1u : lag->n); i++)
            *copied += agx_dcur_area(lag->all ? &full : &lag->r[i]);
    agx_dcur_restore(shadow, spitch, &lag->ptr, lag->under);
    agx_dcur_lag_clear(lag);
    return AGX_OK;
}
