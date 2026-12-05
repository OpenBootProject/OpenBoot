// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "agx_fb.h"

#include <string.h>
#if defined(_M_ARM64) && !defined(__clang__)
#include <arm64_neon.h> /* MSVC */
#elif defined(_M_ARM64) || defined(__aarch64__)
#include <arm_neon.h>
#endif

_Bool agx_fb_mode_ok(const struct agx_fb_mode *m)
{
    if (!m)
        return 0;
    return m->width == AGX_FB_POST_WIDTH && m->height == AGX_FB_POST_HEIGHT && m->pitch == AGX_FB_POST_PITCH &&
           (m->fmt == AGX_FB_FMT_A8R8G8B8 || m->fmt == AGX_FB_FMT_X8R8G8B8) && m->pa != 0 && (m->pa & 0xfffu) == 0;
}

static _Bool overlaps(uint64_t a, uint64_t alen, uint64_t b, uint64_t blen)
{
    return a < b + blen && b < a + alen; /* callers pass non-wrapping ranges */
}

_Bool agx_fb_pa_allowed(const struct agx_fb_mode *post, uint64_t pa, uint64_t len)
{
    uint64_t size;

    if (!agx_fb_mode_ok(post) || len == 0)
        return 0;
    size = (uint64_t)post->pitch * post->height;
    if (post->pa > UINT64_MAX - size || pa > UINT64_MAX - len)
        return 0;
    if (pa < post->pa || pa + len > post->pa + size)
        return 0;
    if (overlaps(pa, len, AGX_FB_DISP0_BASE, AGX_FB_DISP0_LEN) || overlaps(pa, len, AGX_FB_DCP_BASE, AGX_FB_DCP_LEN))
        return 0;
    return 1;
}

static _Bool rect_ok(const struct agx_fb_rect *r, uint32_t w, uint32_t h)
{
    return r->left >= 0 && r->top >= 0 && r->left < r->right && r->top < r->bottom && (uint32_t)r->right <= w && (uint32_t)r->bottom <= h;
}

static _Bool pitch_ok(const uint8_t *p, uint32_t pitch, uint32_t w, uint32_t h)
{
    return p && w && h && (uint64_t)pitch >= (uint64_t)w * 4;
}

/* 083 (DISPLAY.md 10.20): one row. On ARM64 the destination is reached 64-byte aligned and written in whole 64-byte groups of four 16-byte NEON stores (a write-combined flip
 * buffer then gets full lines, nothing is read from it); the head and the tail go through memcpy. Elsewhere (the host tests) memcpy. */
void agx_fb_row_copy(uint8_t *d, const uint8_t *s, size_t n)
{
#if defined(_M_ARM64) || defined(__aarch64__)
    size_t head = (size_t)((64u - ((uintptr_t)d & 63u)) & 63u);

    if (head > n)
        head = n;
    if (head) {
        memcpy(d, s, head);
        d += head;
        s += head;
        n -= head;
    }
    while (n >= 64u) {
        uint8x16_t a = vld1q_u8(s), b = vld1q_u8(s + 16), c = vld1q_u8(s + 32), e = vld1q_u8(s + 48);

        vst1q_u8(d, a);
        vst1q_u8(d + 16, b);
        vst1q_u8(d + 32, c);
        vst1q_u8(d + 48, e);
        d += 64;
        s += 64;
        n -= 64u;
    }
    if (n)
        memcpy(d, s, n);
#else
    memcpy(d, s, n);
#endif
}

agx_status agx_fb_blit(uint8_t *dst, uint32_t dst_pitch, const uint8_t *src, uint32_t src_pitch, uint32_t w, uint32_t h,
                       const struct agx_fb_rect *rects, unsigned n)
{
    unsigned i;

    if (n == 0)
        return AGX_OK;
    if (!rects || !pitch_ok(dst, dst_pitch, w, h) || !pitch_ok(src, src_pitch, w, h))
        return AGX_EINVAL;
    for (i = 0; i < n; i++)
        if (!rect_ok(&rects[i], w, h))
            return AGX_EINVAL;
    for (i = 0; i < n; i++) {
        const struct agx_fb_rect *r = &rects[i];
        size_t bytes = (size_t)(r->right - r->left) * 4;
        int32_t y;
        for (y = r->top; y < r->bottom; y++)
            agx_fb_row_copy(dst + (size_t)y * dst_pitch + (size_t)r->left * 4, src + (size_t)y * src_pitch + (size_t)r->left * 4, bytes);
    }
    return AGX_OK;
}

/* ---- 083 (DISPLAY.md 10.20) ---- */

_Bool agx_fb_rects_ok(const struct agx_fb_rect *rects, unsigned n, uint32_t w, uint32_t h)
{
    unsigned i;

    if (n && !rects)
        return 0;
    for (i = 0; i < n; i++)
        if (!rect_ok(&rects[i], w, h))
            return 0;
    return 1;
}

agx_status agx_fb_blit_band(uint8_t *dst, uint32_t dst_pitch, const uint8_t *src, uint32_t src_pitch, uint32_t w, uint32_t h,
                            const struct agx_fb_rect *rects, unsigned n, int32_t y0, int32_t y1)
{
    unsigned i;

    if (n == 0)
        return AGX_OK;
    if (!rects || !pitch_ok(dst, dst_pitch, w, h) || !pitch_ok(src, src_pitch, w, h) || !agx_fb_rects_ok(rects, n, w, h))
        return AGX_EINVAL;
    for (i = 0; i < n; i++) {
        const struct agx_fb_rect *r = &rects[i];
        size_t bytes = (size_t)(r->right - r->left) * 4;
        int32_t y = r->top > y0 ? r->top : y0, ye = r->bottom < y1 ? r->bottom : y1;

        for (; y < ye; y++)
            agx_fb_row_copy(dst + (size_t)y * dst_pitch + (size_t)r->left * 4, src + (size_t)y * src_pitch + (size_t)r->left * 4, bytes);
    }
    return AGX_OK;
}

agx_status agx_fb_blit_with(const struct agx_fb_blitter *bl, uint8_t *dst, uint32_t dst_pitch, const uint8_t *src, uint32_t src_pitch, uint32_t w, uint32_t h,
                            const struct agx_fb_rect *rects, unsigned n)
{
    if (bl && bl->blit)
        return bl->blit(bl->ctx, dst, dst_pitch, src, src_pitch, w, h, rects, n);
    return agx_fb_blit(dst, dst_pitch, src, src_pitch, w, h, rects, n);
}

uint64_t agx_fb_rects_bytes(const struct agx_fb_rect *rects, unsigned n)
{
    uint64_t b = 0;
    unsigned i;

    for (i = 0; rects && i < n; i++)
        if (rects[i].right > rects[i].left && rects[i].bottom > rects[i].top)
            b += (uint64_t)(rects[i].right - rects[i].left) * (uint64_t)(rects[i].bottom - rects[i].top) * 4u;
    return b;
}

unsigned agx_fb_bands(const struct agx_fb_rect *rects, unsigned n, unsigned parts, int32_t *edges)
{
    int64_t rows = 0, acc = 0;
    int32_t top = 0, bot = 0, y;
    unsigned i, k = 1;

    if (!rects || !n || !parts || !edges)
        return 0;
    for (i = 0; i < n; i++) {
        if (i == 0 || rects[i].top < top)
            top = rects[i].top;
        if (i == 0 || rects[i].bottom > bot)
            bot = rects[i].bottom;
    }
    if (bot <= top)
        return 0;
    if (parts > (unsigned)(bot - top))
        parts = (unsigned)(bot - top);
    /* the rows each rectangle covers, weighted by its width: band edges at equal shares of the bytes */
    for (i = 0; i < n; i++)
        rows += (int64_t)(rects[i].bottom - rects[i].top) * (rects[i].right - rects[i].left);
    edges[0] = top;
    for (y = top; y < bot && k < parts; y++) {
        for (i = 0; i < n; i++)
            if (y >= rects[i].top && y < rects[i].bottom)
                acc += rects[i].right - rects[i].left;
        if (acc * (int64_t)parts >= rows * (int64_t)k)
            edges[k++] = y + 1;
    }
    while (k < parts)
        edges[k++] = bot;
    edges[parts] = bot;
    return parts;
}

agx_status agx_fb_move(uint8_t *fb, uint32_t pitch, uint32_t w, uint32_t h, const struct agx_fb_rect *dst, const int32_t (*src_xy)[2],
                       unsigned n)
{
    unsigned i;

    if (n == 0)
        return AGX_OK;
    if (!dst || !src_xy || !pitch_ok(fb, pitch, w, h))
        return AGX_EINVAL;
    for (i = 0; i < n; i++) {
        struct agx_fb_rect s;
        int64_t sr, sb;
        if (!rect_ok(&dst[i], w, h))
            return AGX_EINVAL;
        s.left = src_xy[i][0];
        s.top = src_xy[i][1];
        sr = (int64_t)s.left + (dst[i].right - dst[i].left);
        sb = (int64_t)s.top + (dst[i].bottom - dst[i].top);
        if (s.left < 0 || s.top < 0 || sr > (int64_t)w || sb > (int64_t)h)
            return AGX_EINVAL;
    }
    for (i = 0; i < n; i++) {
        const struct agx_fb_rect *d = &dst[i];
        int32_t sx = src_xy[i][0], sy = src_xy[i][1];
        int32_t rows = d->bottom - d->top, k;
        size_t bytes = (size_t)(d->right - d->left) * 4;
        /* copy against the direction of the vertical shift so rows are not overwritten before they are read; memmove covers one row */
        for (k = 0; k < rows; k++) {
            int32_t row = (sy < d->top) ? rows - 1 - k : k;
            memmove(fb + (size_t)(d->top + row) * pitch + (size_t)d->left * 4, fb + (size_t)(sy + row) * pitch + (size_t)sx * 4, bytes);
        }
    }
    return AGX_OK;
}

void agx_fb_fill(uint8_t *fb, uint32_t pitch, uint32_t w, uint32_t h, uint32_t pixel)
{
    uint32_t y, x;

    if (!fb || (uint64_t)pitch < (uint64_t)w * 4)
        return;
    for (y = 0; y < h; y++) {
        uint8_t *row = fb + (size_t)y * pitch;
        for (x = 0; x < w; x++)
            memcpy(row + (size_t)x * 4, &pixel, 4);
    }
}
