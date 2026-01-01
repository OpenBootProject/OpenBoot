// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agx_fb.h"

#define W AGX_FB_POST_WIDTH
#define H AGX_FB_POST_HEIGHT
#define P AGX_FB_POST_PITCH

static uint8_t *srcb, *dstb;

static uint64_t fnv(const uint8_t *p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    while (n--) {
        h ^= *p++;
        h *= 0x100000001b3ull;
    }
    return h;
}

static void pattern(uint8_t *b, uint32_t seed)
{
    uint32_t x = seed;
    size_t i;
    for (i = 0; i < (size_t)P * H; i++) {
        x = x * 1664525u + 1013904223u;
        b[i] = (uint8_t)(x >> 24);
    }
}

static void bufs(void)
{
    if (!srcb) {
        srcb = malloc((size_t)P * H);
        dstb = malloc((size_t)P * H);
    }
    pattern(srcb, 1);
    pattern(dstb, 2);
}

static struct agx_fb_mode good(void)
{
    return (struct agx_fb_mode){W, H, P, AGX_FB_FMT_X8R8G8B8, 0x9f0000000ull};
}

TEST(fb_accepts_only_post_mode)
{
    struct agx_fb_mode m = good();
    CHECK(agx_fb_mode_ok(&m));
    m.fmt = AGX_FB_FMT_A8R8G8B8;
    CHECK(agx_fb_mode_ok(&m));
    CHECK(!agx_fb_mode_ok(NULL));
    m = good(); m.width = W + 1; CHECK(!agx_fb_mode_ok(&m));
    m = good(); m.width = W - 1; CHECK(!agx_fb_mode_ok(&m));
    m = good(); m.height = H + 1; CHECK(!agx_fb_mode_ok(&m));
    m = good(); m.height = H - 1; CHECK(!agx_fb_mode_ok(&m));
    m = good(); m.pitch = P + 1; CHECK(!agx_fb_mode_ok(&m));
    m = good(); m.pitch = P - 1; CHECK(!agx_fb_mode_ok(&m));
    m = good(); m.fmt = 20; CHECK(!agx_fb_mode_ok(&m));
    m = good(); m.fmt = 23; CHECK(!agx_fb_mode_ok(&m));
    m = good(); m.pa = 0; CHECK(!agx_fb_mode_ok(&m));
    m = good(); m.pa += 0x800; CHECK(!agx_fb_mode_ok(&m));
}

TEST(fb_refuses_dcp_and_disp0_ranges)
{
    struct agx_fb_mode m = good();
    uint64_t size = (uint64_t)P * H;
    CHECK(agx_fb_pa_allowed(&m, m.pa, size));
    CHECK(agx_fb_pa_allowed(&m, m.pa + 4096, 4096));
    CHECK(!agx_fb_pa_allowed(&m, m.pa, size + 1));       /* past the end */
    CHECK(!agx_fb_pa_allowed(&m, m.pa - 1, 16));         /* before the start */
    CHECK(!agx_fb_pa_allowed(&m, m.pa, 0));              /* empty */
    CHECK(!agx_fb_pa_allowed(&m, UINT64_MAX - 3, 16));   /* wraps */
    m.pa = 0x9f0000001ull;
    CHECK(!agx_fb_pa_allowed(&m, m.pa, 16));             /* post mode itself is bad */
    /* a framebuffer that sits on the display hardware allows nothing there */
    m = good(); m.pa = AGX_FB_DISP0_BASE;
    CHECK(!agx_fb_pa_allowed(&m, AGX_FB_DISP0_BASE, 4096));
    CHECK(!agx_fb_pa_allowed(&m, AGX_FB_DISP0_BASE + 0x1000, 16));
    m.pa = AGX_FB_DISP0_BASE - 0x1000;
    CHECK(!agx_fb_pa_allowed(&m, m.pa, 0x2000));         /* straddles the disp0 base */
    CHECK(agx_fb_pa_allowed(&m, m.pa, 0x1000));          /* ends exactly at the base */
    m.pa = AGX_FB_DCP_BASE;
    CHECK(!agx_fb_pa_allowed(&m, AGX_FB_DCP_BASE, 4096));
    m.pa = AGX_FB_DCP_BASE - 0x1000;
    CHECK(!agx_fb_pa_allowed(&m, m.pa, 0x2000));
    m.pa = AGX_FB_DISP0_BASE + AGX_FB_DISP0_LEN;         /* the DCP window lies inside the disp0 range; first byte after both */
    CHECK(agx_fb_pa_allowed(&m, m.pa, 4096));
}

TEST(fb_blit_rects_exact)
{
    struct agx_fb_rect r[2] = {{10, 20, 300, 400}, {3000, 2000, 3456, 2234}};
    uint8_t *ref;
    int32_t y;
    unsigned k;
    bufs();
    ref = malloc((size_t)P * H);
    memcpy(ref, dstb, (size_t)P * H);
    for (k = 0; k < 2; k++)
        for (y = r[k].top; y < r[k].bottom; y++)
            memcpy(ref + (size_t)y * P + r[k].left * 4, srcb + (size_t)y * P + r[k].left * 4, (size_t)(r[k].right - r[k].left) * 4);
    CHECK_EQ(agx_fb_blit(dstb, P, srcb, P, W, H, r, 2), AGX_OK);
    CHECK_MEM(dstb, ref, (size_t)P * H);
    CHECK_EQ(fnv(dstb, (size_t)P * H), fnv(ref, (size_t)P * H));
    CHECK(fnv(dstb, (size_t)P * H) != fnv(srcb, (size_t)P * H));
    free(ref);
}

TEST(fb_blit_rejects_a_rect_outside_or_empty_and_writes_nothing)
{
    struct agx_fb_rect bad[] = {
        {-1, 0, 10, 10}, {0, -1, 10, 10}, {0, 0, (int32_t)W + 1, 10}, {0, 0, 10, (int32_t)H + 1},
        {5, 5, 5, 10}, {5, 5, 10, 5}, {10, 0, 5, 10}, {0, 10, 10, 5}, {0, 0, 0, 0},
    };
    unsigned i;
    uint64_t before;
    bufs();
    before = fnv(dstb, (size_t)P * H);
    for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        /* a good rect first: the bad one must stop the whole call before any write */
        struct agx_fb_rect two[2] = {{0, 0, 100, 100}, bad[i]};
        CHECK_EQ(agx_fb_blit(dstb, P, srcb, P, W, H, two, 2), AGX_EINVAL);
        CHECK_EQ(fnv(dstb, (size_t)P * H), before);
    }
    CHECK_EQ(agx_fb_blit(dstb, P, srcb, P, W, H, NULL, 1), AGX_EINVAL);
    CHECK_EQ(agx_fb_blit(dstb, W * 4 - 1, srcb, P, W, H, bad, 0), AGX_OK); /* n == 0 touches nothing */
    {
        struct agx_fb_rect g = {0, 0, 4, 4};
        CHECK_EQ(agx_fb_blit(dstb, W * 4 - 1, srcb, P, W, H, &g, 1), AGX_EINVAL);
        CHECK_EQ(agx_fb_blit(NULL, P, srcb, P, W, H, &g, 1), AGX_EINVAL);
    }
    {
        struct agx_fb_rect g = {0, 0, 4, 4};
        CHECK_EQ(agx_fb_blit(dstb, P, NULL, P, W, H, &g, 1), AGX_EINVAL);
        CHECK_EQ(agx_fb_blit(dstb, P, srcb, W * 4 - 1, W, H, &g, 1), AGX_EINVAL);
    }
    CHECK_EQ(fnv(dstb, (size_t)P * H), before);
}

TEST(fb_move_handles_overlap_like_memmove)
{
    /* small surface: reference = snapshot the source block, then write it */
    enum { w = 64, h = 48, p = 64 * 4 + 16 };
    static uint8_t a[p * h], ref[p * h], snap[p * h];
    struct agx_fb_rect d[1];
    int32_t s[1][2];
    unsigned c;
    struct { int32_t dl, dt, sl, st, ww, hh; } cases[] = {
        {10, 10, 5, 5, 30, 20},   /* down-right overlap */
        {5, 5, 10, 10, 30, 20},   /* up-left overlap */
        {10, 5, 5, 5, 30, 20},    /* horizontal only, right */
        {5, 5, 10, 5, 30, 20},    /* horizontal only, left */
        {5, 12, 5, 5, 30, 20},    /* vertical only, down */
        {5, 5, 5, 12, 30, 20},    /* vertical only, up */
        {0, 0, 34, 28, 30, 20},   /* disjoint, corner to corner */
    };
    for (c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        size_t i;
        int32_t y;
        for (i = 0; i < sizeof a; i++)
            a[i] = (uint8_t)(i * 7 + c);
        memcpy(ref, a, sizeof a);
        memcpy(snap, a, sizeof a);
        for (y = 0; y < cases[c].hh; y++)
            memcpy(ref + (size_t)(cases[c].dt + y) * p + cases[c].dl * 4, snap + (size_t)(cases[c].st + y) * p + cases[c].sl * 4,
                   (size_t)cases[c].ww * 4);
        d[0] = (struct agx_fb_rect){cases[c].dl, cases[c].dt, cases[c].dl + cases[c].ww, cases[c].dt + cases[c].hh};
        s[0][0] = cases[c].sl;
        s[0][1] = cases[c].st;
        CHECK_EQ(agx_fb_move(a, p, w, h, d, s, 1), AGX_OK);
        CHECK_MEM(a, ref, sizeof a);
    }
    /* source or destination outside: nothing written */
    memcpy(snap, a, sizeof a);
    d[0] = (struct agx_fb_rect){0, 0, 30, 20};
    s[0][0] = 40; s[0][1] = 0;
    CHECK_EQ(agx_fb_move(a, p, w, h, d, s, 1), AGX_EINVAL);
    s[0][0] = -1;
    CHECK_EQ(agx_fb_move(a, p, w, h, d, s, 1), AGX_EINVAL);
    s[0][0] = 0; s[0][1] = 29;
    CHECK_EQ(agx_fb_move(a, p, w, h, d, s, 1), AGX_EINVAL);
    d[0] = (struct agx_fb_rect){0, 0, 0, 20};
    s[0][1] = 0;
    CHECK_EQ(agx_fb_move(a, p, w, h, d, s, 1), AGX_EINVAL);
    CHECK_MEM(a, snap, sizeof a);
    /* n == 2, entry 0 valid and entry 1 invalid: all entries are checked before any is written */
    {
        struct agx_fb_rect d2[2] = {{0, 0, 10, 10}, {0, 0, 10, 10}};
        int32_t s2[2][2] = {{20, 20}, {20, 20}};
        d2[1] = (struct agx_fb_rect){60, 40, 70, 50};              /* destination outside the surface */
        CHECK_EQ(agx_fb_move(a, p, w, h, d2, s2, 2), AGX_EINVAL);
        CHECK_MEM(a, snap, sizeof a);
        d2[1] = (struct agx_fb_rect){0, 0, 10, 10};
        s2[1][0] = 60; s2[1][1] = 0;                               /* source x outside */
        CHECK_EQ(agx_fb_move(a, p, w, h, d2, s2, 2), AGX_EINVAL);
        CHECK_MEM(a, snap, sizeof a);
        s2[1][0] = 0; s2[1][1] = -1;                               /* source y < 0 */
        CHECK_EQ(agx_fb_move(a, p, w, h, d2, s2, 2), AGX_EINVAL);
        CHECK_MEM(a, snap, sizeof a);
    }
}

TEST(fb_fill_black)
{
    enum { w = 16, h = 8, p = 16 * 4 + 8 };
    static uint8_t a[p * h];
    unsigned x, y;
    memset(a, 0xaa, sizeof a);
    agx_fb_fill(a, p, w, h, 0);
    for (y = 0; y < h; y++) {
        for (x = 0; x < w * 4; x++)
            CHECK_EQ(a[y * p + x], 0);
        for (x = w * 4; x < p; x++)
            CHECK_EQ(a[y * p + x], 0xaa); /* the pitch padding is not touched */
    }
    agx_fb_fill(a, p, w, h, 0x00112233u);
    CHECK_EQ(*(uint32_t *)(a + 3 * p + 5 * 4), 0x00112233u);
}

/* 083 (DISPLAY.md 10.20): the copy helpers' split. The bands of agx_fb_bands cover the rects' rows exactly once, in order; agx_fb_blit_band over them copies exactly what
 * agx_fb_blit copies (overlapping rects too); a bad rect writes nothing in any band; agx_fb_row_copy at every misalignment and length; agx_fb_rects_bytes. */
TEST(fb_083_bands_copy_exactly_what_blit_copies)
{
    enum { BW = 200, BH = 90 };
    static uint8_t src[BW * BH * 4], a[BW * BH * 4], b[BW * BH * 4], ra[300], rb[300];
    struct agx_fb_rect rc[3] = {{0, 0, BW, BH}, {5, 3, 40, 70}, {30, 60, 199, 89}}, bad[2] = {{0, 0, 10, 10}, {0, 0, BW + 1, 2}};
    int32_t e[8];
    unsigned parts, i, n, off, len;

    for (i = 0; i < sizeof src; i++)
        src[i] = (uint8_t)(i * 131u + 7u);
    for (n = 1; n <= 3; n++) {
        unsigned want;

        for (want = 1; want <= 4; want++) {
            memset(a, 0x11, sizeof a);
            memset(b, 0x11, sizeof b);
            CHECK_EQ(agx_fb_blit(a, BW * 4, src, BW * 4, BW, BH, n == 1 ? rc : rc + 1, n == 1 ? 1 : n - 1), AGX_OK);
            parts = agx_fb_bands(n == 1 ? rc : rc + 1, n == 1 ? 1 : n - 1, want, e);
            CHECK(parts >= 1 && parts <= want);
            for (i = 0; i < parts; i++) {
                CHECK(e[i] <= e[i + 1]);
                CHECK_EQ(agx_fb_blit_band(b, BW * 4, src, BW * 4, BW, BH, n == 1 ? rc : rc + 1, n == 1 ? 1 : n - 1, e[i], e[i + 1]), AGX_OK);
            }
            CHECK_EQ(memcmp(a, b, sizeof a), 0);
        }
    }
    /* the whole screen in 4 bands: about a quarter of the rows each */
    parts = agx_fb_bands(rc, 1, 4, e);
    CHECK_EQ(parts, 4u);
    CHECK_EQ(e[0], 0);
    CHECK_EQ(e[4], BH);
    for (i = 0; i < 4; i++)
        CHECK(e[i + 1] - e[i] >= BH / 4 - 1 && e[i + 1] - e[i] <= BH / 4 + 2);
    memset(b, 0x22, sizeof b);
    CHECK_EQ(agx_fb_blit_band(b, BW * 4, src, BW * 4, BW, BH, bad, 2, 0, BH), AGX_EINVAL);
    for (i = 0; i < sizeof b; i++)
        if (b[i] != 0x22)
            break;
    CHECK_EQ(i, (unsigned)sizeof b);
    CHECK_EQ(agx_fb_rects_bytes(rc, 2), (uint64_t)BW * BH * 4 + 35u * 67u * 4u);
    CHECK(!agx_fb_rects_ok(bad, 2, BW, BH) && agx_fb_rects_ok(rc, 3, BW, BH));
    for (off = 0; off < 70; off++)
        for (len = 0; len < 200; len += 7) {
            memset(ra, 0x33, sizeof ra);
            memset(rb, 0x33, sizeof rb);
            memcpy(ra + off, src + 3, len);
            agx_fb_row_copy(rb + off, src + 3, len);
            CHECK_EQ(memcmp(ra, rb, sizeof ra), 0);
        }
}
