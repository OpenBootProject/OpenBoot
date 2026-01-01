// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <stdio.h>
/* DISPLAY.md 10.15 (076): the hardware pointer of the display-only path (core/agx_dcur.c) and the vsync tick phase against dxgkrnl's count (core/agx_dflip.c). */
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agx_dcur.h"

static struct agx_dcur_shape g_s, g_s2;

static struct agx_fb_rect R(int l, int t, int r, int b)
{
    struct agx_fb_rect x = {l, t, r, b};
    return x;
}

TEST(dcur_convert_three_kinds_and_refusals)
{
    /* monochrome 9 x 2: AND rows then XOR rows, MSB first, pitch 2 */
    static const uint8_t mono[] = {0x80, 0x80, 0x00, 0x00, /* AND: x0 and x8 of row 0 */ 0xC0, 0x00, 0x40, 0x80 /* XOR */};
    uint8_t col[2 * 4 * 2];
    uint32_t v;

    CHECK_EQ(agx_dcur_convert(AGX_DCUR_F_MONO, 9, 2, 2, mono, 1, 0, &g_s), AGX_OK);
    CHECK_EQ(g_s.blend, 0);
    CHECK_EQ(g_s.p0[0], 0x00ffffffu); /* AND 1, XOR 1: invert */
    CHECK_EQ(g_s.p1[0], 0x00ffffffu);
    CHECK_EQ(g_s.p0[1], 0); /* AND 0, XOR 1: white */
    CHECK_EQ(g_s.p1[1], 0x00ffffffu);
    CHECK_EQ(g_s.p0[8], 0x00ffffffu); /* AND 1, XOR 0: transparent */
    CHECK_EQ(g_s.p1[8], 0);
    CHECK_EQ(g_s.p0[9 + 1], 0); /* row 1: x1 XOR 1 -> white, x0 AND 0 XOR 0 -> black */
    CHECK_EQ(g_s.p1[9 + 1], 0x00ffffffu);
    CHECK_EQ(g_s.p1[9 + 0], 0);
    CHECK_EQ(g_s.p1[9 + 8], 0x00ffffffu);
    CHECK_EQ(g_s.xhot, 1);
    /* colour: straight ARGB, kept */
    for (v = 0; v < 4; v++) {
        col[v * 4 + 0] = (uint8_t)(0x10 + v);
        col[v * 4 + 1] = 0x20;
        col[v * 4 + 2] = 0x30;
        col[v * 4 + 3] = (uint8_t)(v * 0x55);
    }
    CHECK_EQ(agx_dcur_convert(AGX_DCUR_F_COLOR, 2, 2, 8, col, 0, 0, &g_s), AGX_OK);
    CHECK_EQ(g_s.blend, 1);
    CHECK_EQ(g_s.p0[3], 0xff302013u);
    /* masked colour: alpha 0 replaces, alpha 0xff XORs */
    CHECK_EQ(agx_dcur_convert(AGX_DCUR_F_MASKED, 2, 2, 8, col, 0, 0, &g_s), AGX_OK);
    CHECK_EQ(g_s.blend, 0);
    CHECK_EQ(g_s.p0[0], 0);
    CHECK_EQ(g_s.p1[0], 0x00302010u);
    CHECK_EQ(g_s.p0[3], 0x00ffffffu);
    /* refusals */
    CHECK_EQ(agx_dcur_convert(AGX_DCUR_F_COLOR | AGX_DCUR_F_MONO, 2, 2, 8, col, 0, 0, &g_s2), AGX_EINVAL);
    CHECK_EQ(agx_dcur_convert(0, 2, 2, 8, col, 0, 0, &g_s2), AGX_EINVAL);
    CHECK_EQ(agx_dcur_convert(AGX_DCUR_F_COLOR, 0, 2, 8, col, 0, 0, &g_s2), AGX_EINVAL);
    CHECK_EQ(agx_dcur_convert(AGX_DCUR_F_COLOR, AGX_DCUR_MAX + 1, 2, 4096, col, 0, 0, &g_s2), AGX_EINVAL);
    CHECK_EQ(agx_dcur_convert(AGX_DCUR_F_COLOR, 2, 2, 7, col, 0, 0, &g_s2), AGX_EINVAL);
    CHECK_EQ(agx_dcur_convert(AGX_DCUR_F_MONO, 9, 2, 1, mono, 0, 0, &g_s2), AGX_EINVAL);
    CHECK_EQ(agx_dcur_convert(AGX_DCUR_F_COLOR, 2, 2, 8, NULL, 0, 0, &g_s2), AGX_EINVAL);
}

TEST(dcur_rect_clips_to_the_screen)
{
    struct agx_fb_rect r = agx_dcur_rect(-5, -3, 32, 32, 100, 50), u;

    CHECK(r.left == 0 && r.top == 0 && r.right == 27 && r.bottom == 29);
    r = agx_dcur_rect(90, 40, 32, 32, 100, 50);
    CHECK(r.left == 90 && r.top == 40 && r.right == 100 && r.bottom == 50);
    r = agx_dcur_rect(100, 0, 32, 32, 100, 50);
    CHECK(agx_dcur_empty(&r));
    r = agx_dcur_rect(-40, 0, 32, 32, 100, 50);
    CHECK(agx_dcur_empty(&r));
    r = agx_dcur_rect(0x7ffffff0, 0x7ffffff0, 128, 128, 100, 50);
    CHECK(agx_dcur_empty(&r));
    r = R(10, 10, 20, 20);
    u = R(0, 0, 0, 0);
    u = agx_dcur_union(&r, &u);
    CHECK(u.left == 10 && u.right == 20);
    u = R(30, 5, 40, 12);
    u = agx_dcur_union(&r, &u);
    CHECK(u.left == 10 && u.top == 5 && u.right == 40 && u.bottom == 20);
    CHECK_EQ(agx_dcur_area(&u), 30 * 15);
}

TEST(dcur_draw_blend_and_xor)
{
    uint32_t fb[4 * 2], clean[4], px[4];
    struct agx_fb_rect r = agx_dcur_rect(1, 0, 2, 2, 4, 2);

    px[0] = 0x00ffffffu; /* alpha 0: the screen */
    px[1] = 0xff0000ffu; /* alpha 255: the pointer */
    px[2] = 0x80ff0000u; /* half */
    px[3] = 0xff000000u;
    CHECK_EQ(agx_dcur_convert(AGX_DCUR_F_COLOR, 2, 2, 8, (const uint8_t *)px, 0, 0, &g_s), AGX_OK);
    for (uint32_t i = 0; i < 8; i++)
        fb[i] = 0x7f102030u;
    agx_dcur_save((const uint8_t *)fb, 16, &r, clean);
    agx_dcur_draw((uint8_t *)fb, 16, &r, 1, 0, &g_s, clean);
    CHECK_EQ(fb[0], 0x7f102030u); /* outside */
    CHECK_EQ(fb[1], 0x7f102030u);
    CHECK_EQ(fb[2], 0x7f0000ffu); /* the screen's alpha byte is kept */
    CHECK_EQ(fb[5], (0x7f000000u | ((0xffu * 128u + 0x10u * 127u + 127u) / 255u) << 16 | ((0x20u * 127u + 127u) / 255u) << 8 | ((0x30u * 127u + 127u) / 255u)));
    CHECK_EQ(fb[6], 0x7f000000u);
    /* restore gives the screen back */
    agx_dcur_restore((uint8_t *)fb, 16, &r, clean);
    for (uint32_t i = 0; i < 8; i++)
        CHECK_EQ(fb[i], 0x7f102030u);
    /* monochrome invert / white / transparent / black */
    {
        static const uint8_t m[] = {0x80, 0x80, 0xC0, 0x00}; /* 2 x 2, pitch 1: AND row0 x0, row1 x0; XOR row0 x0 x1 */
        CHECK_EQ(agx_dcur_convert(AGX_DCUR_F_MONO, 2, 2, 1, m, 0, 0, &g_s), AGX_OK);
        agx_dcur_save((const uint8_t *)fb, 16, &r, clean);
        agx_dcur_draw((uint8_t *)fb, 16, &r, 1, 0, &g_s, clean);
        CHECK_EQ(fb[1], 0x7fefdfcfu); /* invert */
        CHECK_EQ(fb[2], 0x7fffffffu); /* white */
        CHECK_EQ(fb[5], 0x7f102030u); /* transparent */
        CHECK_EQ(fb[6], 0x7f000000u); /* black */
    }
}

/* 078 (DISPLAY.md 10.17): the desktop at 120 Hz with a blinking caret, a window that redraws every refresh (a Task Manager graph) and random small updates, presented by
 * DWM while the pointer moves, stops and moves again; pointer frames at the ticks, frames that come while a flip is not displayed land in the pending buffer, one flip at the
 * display at a time (done one tick after its post, the EL2 latch). DWM's source is valid only inside each present's rectangles; three models of what it holds outside them:
 * the newest desktop (077's assumption), DWM's own two back buffers alternating (each holds only its own presents), and noise. Every flipped buffer must equal the shadow plus
 * the pointer, pixel for pixel; the front is never written while it is shown; the panel never shows an older graph value after a newer one; the panel shows exactly the caret
 * toggles the desktop made (no fast blink). */
enum { PW = 96, PH = 40, NTICK = 2400 };
enum { SRC_CURRENT, SRC_DWM2, SRC_NOISE };
static uint8_t g_truth[PW * PH * 4], g_shadow[PW * PH * 4], g_dwm[2][PW * PH * 4], g_buf[3][PW * PH * 4], g_snap[3][PW * PH * 4], g_ref[PW * PH * 4];
static uint32_t g_scratch[AGX_DCUR_PX];
static const struct agx_fb_rect k_caret = {30, 10, 32, 22}, k_graph = {60, 2, 90, 20}; /* the graph: 30 one-pixel columns */

static void px_set(uint8_t *fb, const struct agx_fb_rect *r, uint32_t v)
{
    int xx, yy;

    for (yy = r->top; yy < r->bottom; yy++)
        for (xx = r->left; xx < r->right; xx++)
            memcpy(fb + ((size_t)yy * PW + (size_t)xx) * 4, &v, 4);
}

static uint32_t px_get(const uint8_t *fb, int x, int y)
{
    uint32_t v;

    memcpy(&v, fb + ((size_t)y * PW + (size_t)x) * 4, 4);
    return v;
}

static void ref_of(const uint8_t *desk, const struct agx_dcur_shape *s, int x, int y)
{
    static uint32_t clean[AGX_DCUR_PX];
    struct agx_fb_rect r;

    memcpy(g_ref, desk, sizeof g_ref);
    if (!s)
        return;
    r = agx_dcur_rect(x, y, s->w, s->h, PW, PH);
    agx_dcur_save(desk, PW * 4, &r, clean);
    agx_dcur_draw(g_ref, PW * 4, &r, x, y, s, clean);
}

struct desk_run {
    uint32_t presents, ptr_frames, merged, flips, wrong_flip, front_written, graph_back, caret_toggles, caret_shown_toggles, wrong_shadow, whole, bb_miss;
    uint32_t direct, fs_presents, refresh, fs_double; /* 083: direct presents, fullscreen presents, shadow refreshes, fullscreen presents that copied more than one frame */
};

/* 083 (DISPLAY.md 10.20): the direct path in the desktop model. g_fs: fullscreen phases (every present repaints the whole screen, a video); the present goes through
 * agx_dcur_direct_ok / agx_dcur_build_direct, and the shadow lags until a smaller present or a pointer frame refreshes it */
static int g_fs;
static struct agx_dcur_lag g_lag, g_lag2;
static uint8_t g_eff[PW * PH * 4];

/* 080 (DISPLAY.md 10.19): agx_dcur_build_bb into slot t, and every byte of g_buf[t] it changed lies inside the box it reported and inside agx_dflip_rows_span of it (the range a
 * cached buffer is cleaned over) */
static uint8_t g_before[PW * PH * 4];
static agx_status build_checked(struct agx_dflip_ring *r, uint8_t *const *bufs, uint8_t t, const struct agx_dcur_shape *cur, int x, int y, _Bool *wh, uint32_t *miss)
{
    struct agx_fb_rect bb;
    uint64_t off, len;
    agx_status ast;
    uint32_t i;

    memcpy(g_before, g_buf[t], sizeof g_before);
    ast = agx_dcur_build_bb(r, bufs, PW * 4, t, g_shadow, PW * 4, PW, PH, cur, x, y, g_scratch, NULL, wh, &bb);
    (void)agx_dflip_rows_span(&bb, PW * 4, PH, &off, &len);
    for (i = 0; i < PW * PH * 4; i++) {
        int px = (int)(i / 4u % PW), py = (int)(i / 4u / PW);

        if (g_before[i] != g_buf[t][i] && (px < bb.left || px >= bb.right || py < bb.top || py >= bb.bottom || i < off || i >= off + len))
            (*miss)++;
    }
    return ast;
}

/* rule078: the shadow and agx_dcur_build; else 077's rule (each frame's slot damage plus its own rectangles copied from DWM's source, no pointer) */
static void desk_run(int model, _Bool rule078, struct desk_run *o)
{
    struct agx_dflip_ring r;
    uint8_t *bufs[3] = {g_buf[0], g_buf[1], g_buf[2]};
    uint32_t seed = 4242u + (uint32_t)model, k, caret = 0, i, caret_last = 0, col_last[30];
    int x = 20, y = 28, shown = -1;
    const struct agx_dcur_shape *cur = rule078 ? &g_s2 : NULL;
    _Bool inflight = 0;
    uint8_t fslot = 0;

    memset(o, 0, sizeof *o);
    memset(col_last, 0, sizeof col_last);
    memset(g_truth, 0x20, sizeof g_truth);
    px_set(g_truth, &k_graph, 0xff000000u); /* graph value 0: nothing drawn yet */
    memcpy(g_dwm[0], g_truth, sizeof g_truth);
    memcpy(g_dwm[1], g_truth, sizeof g_truth);
    memset(g_shadow, 0, sizeof g_shadow);
    memset(g_buf, 0x55, sizeof g_buf);
    agx_dflip_ring_init(&r, 3);
    agx_dcur_lag_clear(&g_lag);
    for (k = 0; k < NTICK; k++) {
        uint64_t now = (uint64_t)k * 8333u;
        struct agx_fb_rect rc[4];
        uint32_t n = 0;
        _Bool moved = 0, fs = 0;
        uint8_t t;

        seed = seed * 1103515245u + 12345u;
        /* the flip in flight is displayed one tick after its post, sometimes two (then this tick's frames land in the pending buffer) */
        if (inflight && (seed >> 4) % 4u != 0) {
            agx_dflip_ring_done(&r, now, 500u);
            inflight = 0;
            shown = r.front;
            fslot = r.front;
            {
                uint32_t c = px_get(g_buf[fslot], k_caret.left, k_caret.top), col;

                for (col = 0; col < 30u; col++) { /* each graph column holds the tick that drew it last: never older than on the flip before */
                    uint32_t g = px_get(g_buf[fslot], k_graph.left + (int)col, k_graph.top) & 0x00ffffffu;

                    if (g < col_last[col])
                        o->graph_back++;
                    col_last[col] = g;
                }
                if (c != caret_last)
                    o->caret_shown_toggles++;
                caret_last = c;
            }
        }
        /* the desktop: two graph columns every tick (a Task Manager graph), the caret every 64 ticks (533 ms), sometimes a small update elsewhere */
        rc[n] = R(k_graph.left + (int)(k % 30u), k_graph.top, k_graph.left + (int)(k % 30u) + 1, k_graph.bottom);
        px_set(g_truth, &rc[n++], 0xff000000u | (k + 1u));
        if ((k * 7u) % 30u != k % 30u) {
            rc[n] = R(k_graph.left + (int)((k * 7u) % 30u), k_graph.top, k_graph.left + (int)((k * 7u) % 30u) + 1, k_graph.bottom);
            px_set(g_truth, &rc[n++], 0xff000000u | (k + 1u));
        }
        if (k % 64u == 63u) {
            caret ^= 1u;
            o->caret_toggles++;
            rc[n] = k_caret;
            px_set(g_truth, &rc[n++], caret ? 0xff000000u : 0xffe0e0e0u);
        }
        if ((seed >> 7) % 5u == 0) {
            int rx = (int)((seed >> 9) % 50u), ry = 24 + (int)((seed >> 15) % 12u); /* under the pointer's path, never on the caret */

            rc[n] = R(rx, ry, rx + 6, ry + 4);
            px_set(g_truth, &rc[n++], 0xff000000u | (seed >> 8));
        }
        /* the pointer: moves for 2 s, stands for 1 s; it stays below the caret and the graph */
        if ((k / 120u) % 3u != 2u) {
            x += (int)((seed >> 20) % 13u) - 6;
            y += (int)((seed >> 24) % 5u) - 2;
            if (x < -8 || x > PW)
                x = PW / 2;
            if (y < 24 || y > PH + 2)
                y = 30;
            moved = 1;
        }
        /* 083: a fullscreen phase (ticks 600-1199 and 1800-2099 of the g_fs runs): every present repaints the whole screen, the caret drawn in its state */
        fs = g_fs && ((k >= 600u && k < 1200u) || (k >= 1800u && k < 2100u));
        if (fs) {
            struct agx_fb_rect all = {0, 0, PW, PH};

            px_set(g_truth, &all, 0xff000000u | (k + 1u));
            px_set(g_truth, &k_caret, caret ? 0xff000000u : 0xffe0e0e0u);
            rc[0] = all;
            n = 1;
            o->fs_presents++;
        }
        /* DWM's source for this present */
        {
            uint8_t *src = model == SRC_CURRENT ? g_dwm[0] : g_dwm[k & 1u];

            if (model == SRC_CURRENT)
                memcpy(src, g_truth, sizeof g_truth);
            else if (model == SRC_NOISE && k > 0)
                for (i = 0; i < PW * PH * 4; i++)
                    src[i] = (uint8_t)((seed + i * 2654435761u) >> 13);
            if (model != SRC_CURRENT)
                CHECK_EQ(agx_fb_blit(src, PW * 4, g_truth, PW * 4, PW, PH, rc, n), AGX_OK);
            t = agx_dflip_ring_pick(&r);
            CHECK(t < 3);
            if (t >= 3)
                return;
            if (t == r.pending)
                o->merged++;
            if (rule078 && g_fs && agx_dcur_direct_ok(&g_lag, rc, n, k == 0 || fs, PW, PH, 50)) {
                struct agx_fb_rect bb;
                uint64_t fsh = 0, fsrc = 0;

                memcpy(g_before, g_buf[t], sizeof g_before);
                CHECK_EQ(agx_dcur_build_direct(&r, bufs, PW * 4, t, g_shadow, PW * 4, src, PW * 4, PW, PH, rc, n, k == 0 || fs, cur, x, y, g_scratch, &g_lag, &fsh, &fsrc, &bb, NULL),
                         AGX_OK);
                for (i = 0; i < PW * PH * 4; i++) {
                    int px = (int)(i / 4u % PW), py = (int)(i / 4u / PW);

                    if (g_before[i] != g_buf[t][i] && (px < bb.left || px >= bb.right || py < bb.top || py >= bb.bottom))
                        o->bb_miss++;
                }
                o->direct++;
                if (fs && fsh + fsrc > (uint64_t)PW * PH)
                    o->fs_double++;
            } else if (rule078) {
                _Bool wh = 0;

                if (g_fs && agx_dcur_lagging(&g_lag)) {
                    CHECK_EQ(agx_dcur_shadow_refresh(g_shadow, PW * 4, bufs, PW * 4, PW, PH, &g_lag, NULL, NULL), AGX_OK);
                    o->refresh++;
                }
                if (k == 0)
                    memcpy(g_shadow, src, sizeof g_shadow); /* the first present: whole */
                else
                    CHECK_EQ(agx_fb_blit(g_shadow, PW * 4, src, PW * 4, PW, PH, rc, n), AGX_OK); /* only the present's rectangles */
                agx_dflip_ring_damage(&r, rc, n, k == 0);
                CHECK_EQ(build_checked(&r, bufs, t, cur, x, y, &wh, &o->bb_miss), AGX_OK);
                o->whole += wh;
            } else {
                struct agx_fb_rect plan[AGX_DFLIP_DMG + AGX_DFLIP_RECTS], whole = {0, 0, PW, PH};
                _Bool all = 0;
                uint32_t np = agx_dflip_ring_plan(&r, t, rc, n, k == 0, plan, AGX_DFLIP_DMG + AGX_DFLIP_RECTS, &all);

                CHECK_EQ(agx_fb_blit(g_buf[t], PW * 4, src, PW * 4, PW, PH, all ? &whole : plan, all ? 1u : np), AGX_OK);
                agx_dflip_ring_written(&r, t, rc, n, k == 0);
            }
            o->presents++;
        }
        /* sometimes the pointer moves again before the post: a pointer frame merged into the pending buffer */
        if (rule078 && moved && (seed >> 28) % 3u == 0) {
            x += 3;
            if (agx_dcur_lagging(&g_lag)) {
                CHECK_EQ(agx_dcur_shadow_refresh(g_shadow, PW * 4, bufs, PW * 4, PW, PH, &g_lag, NULL, NULL), AGX_OK);
                o->refresh++;
            }
            t = agx_dflip_ring_pick(&r);
            if (t == r.pending)
                o->merged++;
            CHECK_EQ(build_checked(&r, bufs, t, cur, x, y, NULL, &o->bb_miss), AGX_OK);
            o->ptr_frames++;
        }
        if (rule078) {
            /* the shadow plus its lag (a refresh of a copy) is the desktop */
            memcpy(g_eff, g_shadow, sizeof g_eff);
            memcpy(&g_lag2, &g_lag, sizeof g_lag2);
            CHECK_EQ(agx_dcur_shadow_refresh(g_eff, PW * 4, bufs, PW * 4, PW, PH, &g_lag2, NULL, NULL), AGX_OK);
            if (memcmp(g_eff, g_truth, sizeof g_truth) != 0)
                o->wrong_shadow++;
        }
        /* the front is never written while it is shown */
        if (shown >= 0 && memcmp(g_buf[shown], g_snap[shown], sizeof g_snap[0]) != 0)
            o->front_written++;
        /* the post: one flip at the display at a time */
        if (!inflight && r.pending < 3) {
            t = r.pending;
            ref_of(g_truth, cur, x, y);
            if (memcmp(g_buf[t], g_ref, sizeof g_ref) != 0)
                o->wrong_flip++;
            memcpy(g_snap[t], g_buf[t], sizeof g_snap[0]);
            agx_dflip_ring_posted(&r, t);
            inflight = 1;
            o->flips++;
        }
    }
}

TEST(dcur_every_flip_is_shadow_plus_pointer_caret_and_graph_at_120hz)
{
    struct desk_run o;
    int m;

    {
        static uint8_t mk[2 * 2 * 10];
        for (uint32_t i = 0; i < sizeof mk; i++)
            mk[i] = (uint8_t)(i * 37u);
        CHECK_EQ(agx_dcur_convert(AGX_DCUR_F_MONO, 10, 10, 2, mk, 0, 0, &g_s2), AGX_OK); /* an I-beam-like XOR shape */
    }
    for (m = SRC_CURRENT; m <= SRC_NOISE; m++) {
        desk_run(m, 1, &o);
        CHECK_EQ(o.presents, NTICK);
        CHECK(o.flips > NTICK / 3 && o.merged > 100 && o.ptr_frames > 100);
        CHECK_EQ(o.wrong_shadow, 0);
        CHECK_EQ(o.wrong_flip, 0);
        CHECK_EQ(o.front_written, 0);
        CHECK_EQ(o.graph_back, 0);
        CHECK(o.caret_shown_toggles <= o.caret_toggles + 1u && o.caret_shown_toggles + 1u >= o.caret_toggles); /* +1: the first caret sample */
        CHECK(o.whole <= 3u); /* only the first write of each buffer */
        CHECK_EQ(o.bb_miss, 0); /* 080: the reported box covers every byte a build changed */
    }
}

/* The 077 rule (a slot's damage copied from the CURRENT source) is exact only while DWM's source is the newest desktop everywhere. With DWM's two back buffers it puts older
 * pixels on the panel: the graph runs backwards and the caret blinks at the flip rate. This is the hardware symptom (DISPLAY.md 10.17). */
/* 083 (DISPLAY.md 10.20): the same desktop with two fullscreen phases (a video). A present that covers the screen goes straight into a flip buffer: one copy of DWM's
 * source per fullscreen frame and none into the shadow; the shadow (plus its lag) is the desktop on every tick, and every flip is the desktop with the pointer, the front
 * never written, the graph never older, the caret as on the desktop. The shadow catches up only when a smaller present or a pointer frame needs it. */
TEST(dcur_083_fullscreen_presents_go_straight_into_a_flip_buffer)
{
    struct desk_run o;
    int m;

    g_fs = 1;
    for (m = SRC_CURRENT; m <= SRC_NOISE; m++) {
        desk_run(m, 1, &o);
        printf("  083 model %d: presents %u (fullscreen %u, direct %u), refreshes %u, flips %u, pointer frames %u\n", m, o.presents, o.fs_presents, o.direct, o.refresh, o.flips,
               o.ptr_frames);
        CHECK_EQ(o.presents, NTICK);
        CHECK_EQ(o.fs_presents, 900u);
        CHECK(o.direct >= o.fs_presents); /* every fullscreen present (and the first) */
        CHECK_EQ(o.fs_double, 0);
        CHECK(o.refresh >= 2u && o.refresh <= o.ptr_frames + 4u); /* at the end of each phase, and for pointer frames inside one */
        CHECK_EQ(o.wrong_shadow, 0);
        CHECK_EQ(o.wrong_flip, 0);
        CHECK_EQ(o.front_written, 0);
        CHECK_EQ(o.graph_back, 0);
        CHECK(o.caret_shown_toggles <= o.caret_toggles + 1u && o.caret_shown_toggles + 1u >= o.caret_toggles);
        CHECK_EQ(o.bb_miss, 0);
    }
    g_fs = 0;
}

TEST(dcur_077_rule_shows_stale_frames_when_the_source_is_valid_only_in_its_rects)
{
    struct desk_run o;

    desk_run(SRC_CURRENT, 0, &o);
    CHECK_EQ(o.wrong_flip, 0);
    CHECK_EQ(o.graph_back, 0);
    desk_run(SRC_DWM2, 0, &o);
    CHECK(o.wrong_flip > 100);
    CHECK(o.graph_back > 100);
    CHECK(o.caret_shown_toggles > o.caret_toggles * 2u);
}

TEST(dcur_tick_phase_keeps_dxgkrnls_vsync_count_one_per_tick)
{
    const uint64_t qpf = 24000000u;
    uint64_t t0 = 123456789ull, now = t0 + 5555555ull, a, ticks, prev, c, k;
    uint32_t hz, ph;

    for (hz = 60; hz <= 120; hz += 60) {
        for (ph = 0; ph < 100; ph += 25) {
            a = agx_dflip_tick_phase_anchor(now, t0, qpf, hz, ph);
            ticks = t0 + a * qpf / 10000000u; /* the anchor in QPC */
            CHECK(ticks + 3 >= now);
            CHECK(ticks < now + qpf / hz + 3);
            /* its phase within the grid period */
            c = agx_dflip_vsync_count(ticks, qpf, hz);
            CHECK_EQ(((((ticks + 3) - (agx_dflip_vsync_count(ticks + 3, qpf, hz) * qpf + hz - 1) / hz) * 100u * hz + qpf / 2) / qpf) % 100u, ph); /* +3: the 100 ns rounding of the anchor */
        }
        /* at phase 25 the count moves by exactly one per tick even with 0..1.5 ms of lateness on every tick */
        a = agx_dflip_tick_phase_anchor(now, t0, qpf, hz, 25);
        prev = 0;
        for (k = 0; k < 2000; k++) {
            uint64_t due = t0 + (agx_dflip_tick_target(a, hz, k) * qpf) / 10000000u, late = ((k * 7919u) % 1500u) * qpf / 1000000u;

            c = agx_dflip_vsync_count(due + late, qpf, hz);
            if (k)
                CHECK_EQ(c, prev + 1);
            prev = c;
        }
    }
    /* the 075 anchor (the 2B start) can sit just before a boundary: the same lateness then counts 0 and 2 */
    {
        uint64_t b = (agx_dflip_vsync_count(now, qpf, 120) + 1) * qpf / 120 - qpf / 5000u, d0 = 0, d2 = 0;

        prev = agx_dflip_vsync_count(b, qpf, 120);
        for (k = 1; k < 2000; k++) {
            uint64_t late = ((k * 7919u) % 1500u) * qpf / 1000000u;
            c = agx_dflip_vsync_count(b + k * qpf / 120 + late, qpf, 120);
            d0 += c == prev;
            d2 += c == prev + 2;
            prev = c;
        }
        CHECK(d0 > 0 && d2 > 0);
    }
    CHECK_EQ(agx_dflip_tick_phase_anchor(5, 10, qpf, 120, 25), 0);
    CHECK_EQ(agx_dflip_tick_phase_anchor(10, 0, 0, 120, 25), 0);
}
