/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/* OpenBoot UI graphics core: tile compositor + primitives.
 *
 * The framebuffer is mapped Device-nGnRnE (stores are slow, reads slower), so nothing here ever reads it.
 * Painters (ui_paint_current) draw into a 256x32 RAM tile with alpha blending; only finished tiles are
 * stored to the FB, and only inside dirty rectangles, within a per-call time budget.
 * All code lives in .boot_exec (UI_BX): no libc, no jump tables, direct calls only.
 */

#include "ui.h"
#include "ui_assets.h"

#ifdef UI_HOST
extern void ui_host_count_store(u32 words);
#else
UI_BX u64 ui_ticks(void)
{
    u64 v;
    asm volatile("mrs %0, cntpct_el0" : "=r"(v));
    return v;
}
#endif

#include "ui_theme.h"

#define UI_STATIC static UI_BX


static volatile u32 *g_fb;
static u32 g_w, g_h, g_stride, g_depth32;
static u32 g_tile[UI_TILE_W * UI_TILE_H] __attribute__((aligned(16)));
static int g_cx0, g_cy0, g_cx1, g_cy1; /* tile being painted, screen coords, half-open */

#define MAX_DIRTY 32
static struct ui_rect g_dq[MAX_DIRTY];
static int g_dn;
static bool g_active; /* g_dq[0] is being flushed; g_cur_* is its cursor */
static int g_cur_x, g_cur_y;

/* ------------------------------------------------------------------ helpers */

UI_STATIC inline int imin(int a, int b) { return a < b ? a : b; }
UI_STATIC inline int imax(int a, int b) { return a > b ? a : b; }

UI_STATIC inline u32 div255(u32 v) { return ((v + 128) * 257) >> 16; }

/* Exact div255 in 16-bit lanes: ((x + 128) * 257) >> 16 == (x + (x >> 8)) >> 8 for x = v + 128 <= 65153.
 * Three channels (b, g, r in lanes 0, 1, 2) are blended with one multiply-add each, bit-identical to the scalar form. */
#define LANE_M 0x000000ff00ff00ffULL
#define LANE_RND 0x0000008000800080ULL

UI_STATIC inline u64 lanes(u32 c) { return (u64)(c & 255) | ((u64)(c & 0xff00) << 8) | ((u64)(c & 0xff0000) << 16); }

/* src1 = lanes(src); result = round(src * a / 255 + dst * (255 - a) / 255) per channel, 0 < a < 255 */
UI_STATIC inline u32 blend_l(u64 src1, u32 dst, u32 a)
{
    u64 v = src1 * a + lanes(dst) * (255 - a) + LANE_RND;
    v = (v + ((v >> 8) & LANE_M)) >> 8;
    return (u32)(v & 0xff) | (u32)((v >> 8) & 0xff00) | (u32)((v >> 16) & 0xff0000);
}

UI_STATIC inline u32 blend(u32 dst, u32 src, u32 a)
{
    if (a >= 255)
        return src;
    if (a == 0)
        return dst;
    return blend_l(lanes(src), dst, a);
}

/* t in 0..256 as PIL's 2-pixel bilinear gradient: clamp((2*i+1)*256/n - 128). */
UI_STATIC inline int grad_t(int i, int n)
{
    int t = ((2 * i + 1) * 256) / n - 128;
    return t < 0 ? 0 : (t > 256 ? 256 : t);
}

UI_STATIC inline u32 lerp_rgb(u32 a, u32 b, int t)
{
    u32 out = 0;
    for (int s = 16; s >= 0; s -= 8) {
        int ca = (a >> s) & 255, cb = (b >> s) & 255;
        out |= (u32)(ca + (cb - ca) * t / 256) << s;
    }
    return out;
}

UI_STATIC u32 isqrt64(u64 v)
{
    u64 r = 0, b = 1ULL << 62;
    while (b > v)
        b >>= 2;
    while (b) {
        if (v >= r + b) {
            v -= r + b;
            r = (r >> 1) + b;
        } else {
            r >>= 1;
        }
        b >>= 2;
    }
    return (u32)r;
}

/* Coverage 0..255 of a pixel whose centre is (pxc, pyc) (1/16 px) against the corner centre (cx, cy), radius R.
 * d = isqrt(d2) is only needed in the +-8/16 px anti-aliasing band: the two exact integer tests settle the rest. */
UI_STATIC inline u32 cov_cc(int pxc, int pyc, int cx, int cy, int R)
{
    int dx = pxc - cx, dy = pyc - cy;
    u32 d2 = (u32)(dx * dx + dy * dy);
    int inn = R * 16 - 7, out = R * 16 + 8;
    if (d2 < (u32)(inn * inn))
        return 255;
    if (d2 >= (u32)(out * out))
        return 0;
    int c = R * 16 - (int)isqrt64(d2) + 8; /* 1..15 here */
    return (u32)(c * 255 / 16);
}

/* Coverage 0..255 of pixel (x,y), assumed inside rect r, for corner radius R (analytic, 1/16 px). */
UI_STATIC u32 cov(int x, int y, const struct ui_rect *r, int R)
{
    int pxc = x * 16 + 8, pyc = y * 16 + 8;
    int cx, cy;
    if (pxc < (r->x0 + R) * 16)
        cx = (r->x0 + R) * 16;
    else if (pxc > (r->x1 - R) * 16)
        cx = (r->x1 - R) * 16;
    else
        return 255;
    if (pyc < (r->y0 + R) * 16)
        cy = (r->y0 + R) * 16;
    else if (pyc > (r->y1 - R) * 16)
        cy = (r->y1 - R) * 16;
    else
        return 255;
    return cov_cc(pxc, pyc, cx, cy, R);
}

UI_STATIC inline void put(int x, int y, u32 rgb, u32 a)
{
    if (x < g_cx0 || x >= g_cx1 || y < g_cy0 || y >= g_cy1 || a == 0)
        return;
    u32 *p = &g_tile[(y - g_cy0) * UI_TILE_W + (x - g_cx0)];
    *p = blend(*p, rgb, a);
}

/* n pixels = c, 64-bit stores (tile rows are 8-byte aligned; the head handles an odd start). */
UI_STATIC inline void fill32(u32 *p, int n, u32 c)
{
    if (n > 0 && ((u64)p & 4)) {
        *p++ = c;
        n--;
    }
    u64 v = ((u64)c << 32) | c;
    for (; n >= 4; n -= 4, p += 4) {
        ((u64 *)p)[0] = v;
        ((u64 *)p)[1] = v;
    }
    if (n >= 2) {
        *(u64 *)p = v;
        p += 2;
        n -= 2;
    }
    if (n)
        *p = c;
}

/* n translucent pixels over whatever is there; equal consecutive destinations (flat areas) reuse the result. */
UI_STATIC void blend_run(u32 *p, int n, u32 rgb, u32 a)
{
    u64 s1 = lanes(rgb);
    u32 ld = 0xffffffffu, lo = 0;
    for (; n > 0; n--, p++) {
        u32 d = *p;
        if (d != ld) {
            ld = d;
            lo = blend_l(s1, d, a);
        }
        *p = lo;
    }
}

UI_STATIC void span(int y, int x0, int x1, u32 rgb, u32 a)
{
    if (y < g_cy0 || y >= g_cy1 || a == 0)
        return;
    x0 = imax(x0, g_cx0);
    x1 = imin(x1, g_cx1);
    if (x1 <= x0)
        return;
    u32 *p = &g_tile[(y - g_cy0) * UI_TILE_W + (x0 - g_cx0)];
    if (a >= 255)
        fill32(p, x1 - x0, rgb);
    else
        blend_run(p, x1 - x0, rgb, a);
}

UI_STATIC inline int clampR(const struct ui_rect *r, int R)
{
    int w = r->x1 - r->x0, h = r->y1 - r->y0;
    if (R * 2 > w)
        R = w / 2;
    if (R * 2 > h)
        R = h / 2;
    return R < 0 ? 0 : R;
}

/* One row of a rounded rect with uniform colour and row alpha A: straight middle + anti-aliased corners, clipped to the
 * tile. Corner pixels are visited from the outside in; the first fully covered one turns the rest into a span. */
UI_STATIC void rr_row(int y, const struct ui_rect *r, int R, u32 rgb, u32 A)
{
    if (y < g_cy0 || y >= g_cy1 || A == 0)
        return;
    if (y >= r->y0 + R && y < r->y1 - R) {
        span(y, r->x0, r->x1, rgb, A);
        return;
    }
    span(y, r->x0 + R, r->x1 - R, rgb, A);
    int pyc = y * 16 + 8;
    int cy = y < r->y0 + R ? (r->y0 + R) * 16 : (r->y1 - R) * 16;
    int cxl = (r->x0 + R) * 16, cxr = (r->x1 - R) * 16;
    u32 *row = &g_tile[(y - g_cy0) * UI_TILE_W - g_cx0];
    for (int x = imax(r->x0, g_cx0), xe = imin(r->x0 + R, g_cx1); x < xe; x++) {
        u32 c = cov_cc(x * 16 + 8, pyc, cxl, cy, R);
        if (c == 255) {
            span(y, x, r->x0 + R, rgb, A);
            break;
        }
        u32 a = c * A / 255;
        if (a)
            row[x] = blend(row[x], rgb, a);
    }
    for (int x = imin(r->x1, g_cx1) - 1, xs = imax(r->x1 - R, g_cx0); x >= xs; x--) {
        u32 c = cov_cc(x * 16 + 8, pyc, cxr, cy, R);
        if (c == 255) {
            span(y, r->x1 - R, x + 1, rgb, A);
            break;
        }
        u32 a = c * A / 255;
        if (a)
            row[x] = blend(row[x], rgb, a);
    }
}

/* ------------------------------------------------------------------ primitives */

UI_BX void ui_fill_a(struct ui_rect r, u32 rgb, u8 alpha)
{
    if (r.x1 <= g_cx0 || r.x0 >= g_cx1)
        return;
    for (int y = imax(r.y0, g_cy0); y < imin(r.y1, g_cy1); y++)
        span(y, r.x0, r.x1, rgb, alpha);
}

UI_BX void ui_fill(struct ui_rect r, u32 rgb) { ui_fill_a(r, rgb, 255); }

UI_BX void ui_rrect(struct ui_rect r, u8 radius, u32 rgb, u8 alpha)
{
    if (r.x1 <= r.x0 || r.y1 <= r.y0 || alpha == 0 || r.x1 <= g_cx0 || r.x0 >= g_cx1)
        return;
    int R = clampR(&r, radius);
    for (int y = imax(r.y0, g_cy0); y < imin(r.y1, g_cy1); y++)
        rr_row(y, &r, R, rgb, alpha);
}

UI_BX void ui_vgrad_rrect(struct ui_rect r, u8 radius, u32 top, u32 bottom)
{
    if (r.x1 <= r.x0 || r.y1 <= r.y0 || r.x1 <= g_cx0 || r.x0 >= g_cx1)
        return;
    int R = clampR(&r, radius), h = r.y1 - r.y0;
    for (int y = imax(r.y0, g_cy0); y < imin(r.y1, g_cy1); y++)
        rr_row(y, &r, R, lerp_rgb(top, bottom, grad_t(y - r.y0, h)), 255);
}

/* ring coverage of a corner pixel: outer shape minus inner shape; *interior is set once both are fully covered */
UI_STATIC u32 ring_cov(int x, int y, const struct ui_rect *o, int R, const struct ui_rect *in, int Ri, bool *interior)
{
    u32 co = cov(x, y, o, R), ci = 0;
    if (!co)
        return 0;
    if (x >= in->x0 && x < in->x1 && y >= in->y0 && y < in->y1)
        ci = cov(x, y, in, Ri);
    *interior = co == 255 && ci == 255;
    return co > ci ? co - ci : 0;
}

UI_BX void ui_rrect_ring(struct ui_rect r, u8 radius, u8 width, u32 rgb, u8 alpha)
{
    if (r.x1 <= r.x0 || r.y1 <= r.y0 || alpha == 0 || width == 0 || r.x1 <= g_cx0 || r.x0 >= g_cx1)
        return;
    int R = clampR(&r, radius), w = width;
    struct ui_rect in = {r.x0 + w, r.y0 + w, r.x1 - w, r.y1 - w};
    int Ri = R > w ? R - w : 0;
    int xa = r.x0 + R, xb = r.x1 - R;
    for (int y = imax(r.y0, g_cy0); y < imin(r.y1, g_cy1); y++) {
        bool band = y < r.y0 + w || y >= r.y1 - w;
        bool straight = y >= r.y0 + R && y < r.y1 - R;
        if (straight) {
            span(y, r.x0, r.x0 + w, rgb, alpha);
            span(y, r.x1 - w, r.x1, rgb, alpha);
            continue;
        }
        if (band)
            span(y, xa, xb, rgb, alpha);
        u32 *row = &g_tile[(y - g_cy0) * UI_TILE_W - g_cx0];
        /* corners from the outside in; once a pixel is fully inside the inner shape the rest of the row is too */
        for (int x = imax(r.x0, g_cx0), xe = imin(xa, g_cx1); x < xe; x++) {
            bool interior = false;
            u32 c = ring_cov(x, y, &r, R, &in, Ri, &interior);
            if (interior)
                break;
            u32 a = c * alpha / 255;
            if (a)
                row[x] = blend(row[x], rgb, a);
        }
        for (int x = imin(r.x1, g_cx1) - 1, xs = imax(xb, g_cx0); x >= xs; x--) {
            bool interior = false;
            u32 c = ring_cov(x, y, &r, R, &in, Ri, &interior);
            if (interior)
                break;
            u32 a = c * alpha / 255;
            if (a)
                row[x] = blend(row[x], rgb, a);
        }
    }
}

/* Soft shadow approximation: four stacked low-alpha rounded rects (no blur on device). */
UI_BX void ui_shadow(struct ui_rect r, u8 radius, u8 spread, u8 alpha)
{
    if (!ui_clip_hits(r.x0 - spread, r.y0 - spread + spread / 2, r.x1 + spread, r.y1 + spread + spread / 2))
        return;
    for (int i = 0; i < 4; i++) {
        int e = spread * (4 - i) / 4;
        struct ui_rect q = {r.x0 - e, r.y0 - e + spread / 2, r.x1 + e, r.y1 + e + spread / 2};
        ui_rrect(q, (u8)(radius + e), 0, (u8)(alpha / 6));
    }
}

UI_BX void ui_sheen(struct ui_rect r, u8 radius, u8 alpha)
{
    if (r.x1 <= r.x0 || r.y1 <= r.y0 || r.x1 <= g_cx0 || r.x0 >= g_cx1)
        return;
    int R = clampR(&r, radius), h = r.y1 - r.y0;
    for (int y = imax(r.y0, g_cy0); y < imin(r.y1, g_cy1); y++) {
        u32 a = h > 1 ? (u32)alpha * (h - 1 - (y - r.y0)) / (h - 1) : alpha;
        rr_row(y, &r, R, 0xffffff, a);
    }
}

UI_BX void ui_blit_a8(int x, int y, const u8 *a8, u16 w, u16 h, u32 rgb, u8 alpha)
{
    int y0 = imax(y, g_cy0), y1 = imin(y + h, g_cy1);
    int x0 = imax(x, g_cx0), x1 = imin(x + w, g_cx1);
    u64 s1 = lanes(rgb);
    for (int yy = y0; yy < y1; yy++) {
        const u8 *row = a8 + (yy - y) * w;
        u32 *p = &g_tile[(yy - g_cy0) * UI_TILE_W + (x0 - g_cx0)];
        for (int xx = x0; xx < x1; xx++, p++) {
            u32 a = row[xx - x];
            if (!a)
                continue;
            if (alpha != 255)
                a = div255(a * (u32)alpha);
            if (a >= 255)
                *p = rgb;
            else if (a)
                *p = blend_l(s1, *p, a);
        }
    }
}

/* ------------------------------------------------------------------ text */

UI_STATIC u32 next_cp(const char **ps)
{
    const u8 *s = (const u8 *)*ps;
    u32 c = s[0];
    if (c == 0)
        return 0;
    if (c < 0x80) {
        *ps += 1;
        return (c < 0x20 || c == 0x7f) ? '?' : c;
    }
    if ((c & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
        *ps += 2;
        return ((c & 0x1F) << 6) | (s[1] & 0x3F);
    }
    if ((c & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        *ps += 3;
        return ((c & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F);
    }
    *ps += 1;
    return '?';
}

UI_STATIC const struct ui_glyph *glyph_of(int font, u32 cp)
{
    return &ui_glyphs[font * UI_CHARSET_LEN + ui_charset_index(cp)];
}

UI_BX int ui_text_width(int font, const char *s)
{
    if (font < 0 || font >= UIF_COUNT)
        return 0;
    u32 w64 = 0;
    for (u32 cp; (cp = next_cp(&s));)
        w64 += glyph_of(font, cp)->adv64;
    return (int)((w64 + 32) / 64);
}

UI_STATIC void draw_glyph(const struct ui_glyph *g, int x, int yb, u32 rgb)
{
    if (g->w && g->h)
        ui_blit_a8(x + g->bx, yb - g->by, ui_a8 + g->off, g->w, g->h, rgb, 255);
}

/* Advances accumulate in 1/64 px (monospace text drifts visibly with rounded advances). */
UI_BX int ui_text(int x, int y_baseline, int font, u32 rgb, const char *s, u16 max_w)
{
    if (font < 0 || font >= UIF_COUNT)
        return 0;
    const struct ui_glyph *ell = glyph_of(font, 0x2026);
    u32 pen64 = 0, max64 = (u32)max_w * 64;
    bool trunc = max_w && ui_text_width(font, s) > max_w;
    for (u32 cp; (cp = next_cp(&s));) {
        const struct ui_glyph *g = glyph_of(font, cp);
        if (trunc && pen64 + g->adv64 + ell->adv64 > max64) {
            if (pen64 + ell->adv64 <= max64) {
                draw_glyph(ell, x + (int)((pen64 + 32) / 64), y_baseline, rgb);
                pen64 += ell->adv64;
            }
            break;
        }
        draw_glyph(g, x + (int)((pen64 + 32) / 64), y_baseline, rgb);
        pen64 += g->adv64;
    }
    return (int)((pen64 + 32) / 64);
}

/* ------------------------------------------------------------------ dirty list + flush */

UI_BX void ui_gfx_init(volatile u32 *fb, u32 w, u32 h, u32 stride_px, u32 depth)
{
    g_fb = fb;
    g_w = w;
    g_h = h;
    g_stride = stride_px;
    g_depth32 = (depth & 0xff) == 32;
    g_dn = 0;
    g_active = false;
}

UI_STATIC inline int area(const struct ui_rect *r) { return (r->x1 - r->x0) * (r->y1 - r->y0); }

UI_BX void ui_dirty(struct ui_rect r)
{
    r.x0 = imax(r.x0, 0);
    r.y0 = imax(r.y0, 0);
    r.x1 = imin(r.x1, (int)g_w);
    r.y1 = imin(r.y1, (int)g_h);
    if (r.x1 <= r.x0 || r.y1 <= r.y0)
        return;
    int first = g_active ? 1 : 0; /* never reshape the rect being flushed */
    for (int i = first; i < g_dn; i++) {
        struct ui_rect *q = &g_dq[i];
        if (r.x0 > q->x1 || r.x1 < q->x0 || r.y0 > q->y1 || r.y1 < q->y0)
            continue;
        struct ui_rect u = {imin(r.x0, q->x0), imin(r.y0, q->y0), imax(r.x1, q->x1), imax(r.y1, q->y1)};
        if (area(&u) * 2 <= (area(&r) + area(q)) * 3) {
            *q = u;
            return;
        }
    }
    if (g_dn == MAX_DIRTY) { /* full: collapse everything not being flushed into one rect */
        struct ui_rect u = r;
        for (int i = first; i < g_dn; i++) {
            u.x0 = imin(u.x0, g_dq[i].x0);
            u.y0 = imin(u.y0, g_dq[i].y0);
            u.x1 = imax(u.x1, g_dq[i].x1);
            u.y1 = imax(u.y1, g_dq[i].y1);
        }
        g_dq[first] = u;
        g_dn = first + 1;
        return;
    }
    g_dq[g_dn++] = r;
}

UI_BX void ui_dirty_all(void)
{
    g_active = false;
    g_dq[0] = (struct ui_rect){0, 0, (s16)g_w, (s16)g_h};
    g_dn = 1;
}

UI_STATIC void paint_tile(int x0, int y0, int x1, int y1)
{
    g_cx0 = x0;
    g_cy0 = y0;
    g_cx1 = x1;
    g_cy1 = y1;
    u32 top = C_BG_TOP;
    u32 bot = C_BG_BOT;
    for (int y = y0; y < y1; y++)
        fill32(&g_tile[(y - y0) * UI_TILE_W], x1 - x0, lerp_rgb(top, bot, grad_t(y, (int)g_h)));
    ui_paint_current();
    for (int y = y0; y < y1; y++) {
        const u32 *p = &g_tile[(y - y0) * UI_TILE_W];
        volatile u32 *o = g_fb + (u64)y * g_stride + x0;
        if (g_depth32) {
            /* pairs of pixels as one 64-bit store (an odd leading pixel aligns the destination) */
            int n = x1 - x0;
            if (n > 0 && ((u64)o & 4)) {
                *o++ = *p++;
                n--;
            }
            for (; n >= 2; n -= 2, o += 2, p += 2)
                *(volatile u64 *)o = (u64)p[0] | ((u64)p[1] << 32);
            if (n)
                *o = *p;
        } else {
            for (int x = x0; x < x1; x++, p++) {
                u32 c = *p;
                *o++ = ((c & 255) << 2) | (((c >> 8) & 255) << 12) | (((c >> 16) & 255) << 22);
            }
        }
#ifdef UI_HOST
        ui_host_count_store((u32)(x1 - x0));
#endif
    }
}

UI_BX u32 ui_flush(u64 budget_ticks)
{
    u64 t0 = ui_ticks();
    bool stored = false;
    u32 tiles = 0;
    while (g_dn) {
        u64 now = ui_ticks();
        if (now - t0 >= budget_ticks ||
            (budget_ticks != ~0ULL && tiles >= 8 && now == t0))
            break;
        struct ui_rect *r = &g_dq[0];
        if (!g_active) {
            g_active = true;
            g_cur_x = r->x0;
            g_cur_y = r->y0;
        }
        int tx1 = imin(g_cur_x + UI_TILE_W, r->x1), ty1 = imin(g_cur_y + UI_TILE_H, r->y1);
        paint_tile(g_cur_x, g_cur_y, tx1, ty1);
        stored = true;
        tiles++;
        g_cur_x = tx1;
        if (g_cur_x >= r->x1) {
            g_cur_x = r->x0;
            g_cur_y = ty1;
            if (g_cur_y >= r->y1) {
                for (int i = 1; i < g_dn; i++)
                    g_dq[i - 1] = g_dq[i];
                g_dn--;
                g_active = false;
            }
        }
    }
#ifndef UI_HOST
    if (stored)
        asm volatile("dsb sy" ::: "memory");
#else
    (void)stored;
#endif
    return (u32)g_dn;
}

UI_BX void ui_gfx_raw_fill(struct ui_rect r, u32 rgb)
{
    if (!g_fb)
        return;
    r.x0 = imax(r.x0, 0);
    r.y0 = imax(r.y0, 0);
    r.x1 = imin(r.x1, (int)g_w);
    r.y1 = imin(r.y1, (int)g_h);
    u32 px = g_depth32 ? rgb : (((rgb & 255) << 2) | (((rgb >> 8) & 255) << 12) | (((rgb >> 16) & 255) << 22));
    for (int y = r.y0; y < r.y1; y++) {
        volatile u32 *o = g_fb + (u64)y * g_stride + r.x0;
        for (int x = r.x0; x < r.x1; x++)
            *o++ = px;
    }
}

UI_BX int ui_gfx_selftest(void)
{
    g_cx0 = 0;
    g_cy0 = 0;
    g_cx1 = UI_TILE_W;
    g_cy1 = UI_TILE_H;
    for (int i = 0; i < UI_TILE_W * UI_TILE_H; i++)
        g_tile[i] = 0;
    ui_text(4, 26, UIF_SANS14_M, 0xffffff, "M", 0);
    int lit = 0;
    for (int i = 0; i < UI_TILE_W * UI_TILE_H; i++)
        if (g_tile[i] > 0x808080)
            lit++;
    return lit > 20 ? 0 : -1;
}

UI_BX u32 ui_dirty_pending(void) { return (u32)g_dn; }

UI_BX bool ui_clip_hits(int x0, int y0, int x1, int y1)
{
    return x0 < g_cx1 && x1 > g_cx0 && y0 < g_cy1 && y1 > g_cy0;
}

UI_BX bool ui_clip_inside(int x0, int y0, int x1, int y1)
{
    return g_cx0 >= x0 && g_cx1 <= x1 && g_cy0 >= y0 && g_cy1 <= y1;
}
