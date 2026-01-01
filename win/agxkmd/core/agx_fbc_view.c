// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* See agx_fbc_view.h. Pure code. */
#include "agx_fbc_view.h"

static uint32_t ld32(const uint8_t *b) { return b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24; }
static void st32(uint8_t *b, uint32_t v)
{
    b[0] = (uint8_t)v, b[1] = (uint8_t)(v >> 8), b[2] = (uint8_t)(v >> 16), b[3] = (uint8_t)(v >> 24);
}
static const char MAGIC[8] = {'A', 'G', 'X', 'R', 'G', 'B', '0', '1'};

uint32_t agx_fbv_crc32(uint32_t crc, const void *p, size_t n)
{
    const uint8_t *b = p;

    crc = ~crc;
    while (n--) {
        crc ^= *b++;
        for (int k = 0; k < 8; k++)
            crc = crc >> 1 ^ (0xedb88320u & (0u - (crc & 1)));
    }
    return ~crc;
}

agx_status agx_rgba_open(struct agx_rgba *r, const void *buf, size_t len)
{
    const uint8_t *b = buf;
    uint32_t w, h;
    uint64_t n;

    if (!r || !b || len < AGX_RGBA_HDR)
        return AGX_EINVAL;
    for (unsigned i = 0; i < 8; i++)
        if (b[i] != (uint8_t)MAGIC[i])
            return AGX_EINVAL;
    w = ld32(b + 0xc);
    h = ld32(b + 0x10);
    if (ld32(b + 8) != 1 || ld32(b + 0x14) != 0 || ld32(b + 0x18) != AGX_RGBA_HDR || w < 1 || h < 1 || w > 16384 || h > 16384)
        return AGX_EINVAL;
    n = (uint64_t)w * h * 4;
    if ((uint64_t)AGX_RGBA_HDR + n != len || agx_fbv_crc32(0, b + AGX_RGBA_HDR, (size_t)n) != ld32(b + 0x1c))
        return AGX_EINVAL;
    r->w = w;
    r->h = h;
    r->px = b + AGX_RGBA_HDR;
    return AGX_OK;
}

agx_status agx_rgba_make(uint32_t w, uint32_t h, const uint8_t *px, uint8_t *out, size_t out_len, size_t *n)
{
    const uint64_t pn = (uint64_t)w * h * 4;

    if (!px || !out || w < 1 || h < 1 || w > 16384 || h > 16384 || out_len < AGX_RGBA_HDR + pn)
        return AGX_EINVAL;
    for (unsigned i = 0; i < AGX_RGBA_HDR; i++)
        out[i] = 0;
    for (unsigned i = 0; i < 8; i++)
        out[i] = (uint8_t)MAGIC[i];
    st32(out + 8, 1);
    st32(out + 0xc, w);
    st32(out + 0x10, h);
    st32(out + 0x18, AGX_RGBA_HDR);
    for (uint64_t i = 0; i < pn; i++)
        out[AGX_RGBA_HDR + i] = px[i];
    st32(out + 0x1c, agx_fbv_crc32(0, px, (size_t)pn));
    if (n)
        *n = (size_t)(AGX_RGBA_HDR + pn);
    return AGX_OK;
}

uint32_t agx_fbv_px(const uint8_t *img, uint32_t w, uint32_t x, uint32_t y) { return ld32(img + ((uint64_t)y * w + x) * 4); }

void agx_fbv_compare(const uint8_t *got, uint32_t got_w, uint32_t got_h, const struct agx_rgba *exp, struct agx_fbv_res *res)
{
    struct agx_fbv_res z = {0};

    z.w = exp->w;
    z.h = exp->h;
    z.minx = z.miny = 0xffffffffu;
    if (got_w != exp->w || got_h != exp->h) {
        z.size_mismatch = 1;
        z.differ = exp->w * exp->h;
        *res = z;
        return;
    }
    for (uint32_t y = 0; y < exp->h; y++)
        for (uint32_t x = 0; x < exp->w; x++) {
            const uint32_t g = agx_fbv_px(got, got_w, x, y), e = agx_fbv_px(exp->px, exp->w, x, y);

            if (g == e) {
                z.equal++;
                continue;
            }
            if (!z.differ) {
                z.first_x = x;
                z.first_y = y;
                z.first_got = g;
                z.first_exp = e;
            }
            z.differ++;
            z.minx = x < z.minx ? x : z.minx;
            z.miny = y < z.miny ? y : z.miny;
            z.maxx = x > z.maxx ? x : z.maxx;
            z.maxy = y > z.maxy ? y : z.maxy;
        }
    *res = z;
}

agx_status agx_msk_open(const void *buf, size_t len, uint32_t w, uint32_t h)
{
    static const char M[8] = {'A', 'G', 'X', 'M', 'S', 'K', '0', '1'};
    const uint8_t *b = buf;

    if (!b || len < AGX_MSK_HDR)
        return AGX_EINVAL;
    for (unsigned i = 0; i < 8; i++)
        if (b[i] != (uint8_t)M[i])
            return AGX_EINVAL;
    if (ld32(b + 8) != w || ld32(b + 12) != h || (uint64_t)len != AGX_MSK_HDR + (uint64_t)w * h)
        return AGX_EINVAL;
    return AGX_OK;
}

void agx_fbv_compare_mask(const uint8_t *got, uint32_t got_w, uint32_t got_h, const struct agx_rgba *exp, const uint8_t *mask, struct agx_fbv_mres *res)
{
    struct agx_fbv_mres z = {0};

    if (got_w != exp->w || got_h != exp->h) {
        z.size_mismatch = 1;
        *res = z;
        return;
    }
    z.pass = 1;
    for (uint32_t y = 0; y < exp->h; y++)
        for (uint32_t x = 0; x < exp->w; x++) {
            const uint8_t c = mask ? (uint8_t)(mask[y * exp->w + x] & 3) : 0;
            const uint32_t g = agx_fbv_px(got, got_w, x, y), e = agx_fbv_px(exp->px, exp->w, x, y);
            int diff = g != e;

            z.n[c]++;
            if (c == 3)
                continue;
            if (diff && c == 2) { /* approx: every byte within AGX_FBV_APPROX codes */
                diff = 0;
                for (unsigned k = 0; k < 32; k += 8) {
                    int d = (int)((g >> k) & 0xff) - (int)((e >> k) & 0xff);

                    diff |= (d < 0 ? -d : d) > AGX_FBV_APPROX;
                }
            }
            if (!diff)
                continue;
            z.bad[c]++;
            if ((c == 0 || c == 2) && z.pass) {
                z.pass = 0;
                z.first_x = x;
                z.first_y = y;
                z.first_got = g;
                z.first_exp = e;
            }
        }
    *res = z;
}

static uint32_t f32_order(uint32_t v) { return (v & 0x80000000u) ? ~v : (v | 0x80000000u); } /* monotonic in the float value (sign-magnitude to unsigned) */

void agx_fbv_compare_mask_w32(const uint8_t *got, const uint8_t *exp, uint32_t w, uint32_t h, const uint8_t *mask, struct agx_fbv_mres *res)
{
    struct agx_fbv_mres z = {0};

    z.pass = 1;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            const uint8_t c = mask ? (uint8_t)(mask[y * w + x] & 3) : 0;
            const uint32_t g = ld32(got + 4 * ((uint64_t)y * w + x)), e = ld32(exp + 4 * ((uint64_t)y * w + x));
            int diff = g != e;

            z.n[c]++;
            if (c == 3)
                continue;
            if (diff && c == 2) {
                const uint32_t a = f32_order(g), b = f32_order(e);

                diff = (a > b ? a - b : b - a) > AGX_FBV_DEPTH_ULPS;
            }
            if (!diff)
                continue;
            z.bad[c]++;
            if ((c == 0 || c == 2) && z.pass) {
                z.pass = 0;
                z.first_x = x;
                z.first_y = y;
                z.first_got = g;
                z.first_exp = e;
            }
        }
    *res = z;
}

static const char CLSCH[AGX_FBV_MAXCLS + 1] = ".abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";

unsigned agx_fbv_classes(const uint8_t *img, uint32_t w, uint32_t h, uint32_t x0, uint32_t y0, uint32_t cw, uint32_t ch, struct agx_fbv_cls *cls, uint32_t *other)
{
    unsigned n = 0;
    uint32_t oth = 0;

    for (uint32_t y = y0; y < y0 + ch && y < h; y++)
        for (uint32_t x = x0; x < x0 + cw && x < w; x++) {
            const uint32_t v = agx_fbv_px(img, w, x, y);
            unsigned i;

            for (i = 0; i < n && cls[i].rgba != v; i++)
                ;
            if (i < n)
                cls[i].count++;
            else if (n < AGX_FBV_MAXCLS)
                cls[n].rgba = v, cls[n].count = 1, n++;
            else
                oth++;
        }
    for (unsigned i = 1; i < n; i++) { /* stable insertion sort, most frequent first */
        struct agx_fbv_cls t = cls[i];
        unsigned j = i;

        while (j > 0 && cls[j - 1].count < t.count) {
            cls[j] = cls[j - 1];
            j--;
        }
        cls[j] = t;
    }
    for (unsigned i = 0; i < n; i++)
        cls[i].ch = CLSCH[i];
    if (other)
        *other = oth;
    return n;
}

void agx_fbv_row(const uint8_t *img, uint32_t w, uint32_t y, uint32_t x0, uint32_t cw, const struct agx_fbv_cls *cls, unsigned ncls, char *out)
{
    for (uint32_t i = 0; i < cw; i++) {
        const uint32_t v = x0 + i < w ? agx_fbv_px(img, w, x0 + i, y) : 0;
        char c = '#';

        for (unsigned k = 0; k < ncls; k++)
            if (cls[k].rgba == v) {
                c = cls[k].ch;
                break;
            }
        out[i] = c;
    }
}

void agx_fbv_hex(const uint8_t *p, size_t n, char *out)
{
    static const char H[] = "0123456789abcdef";

    for (size_t i = 0; i < n; i++) {
        out[2 * i] = H[p[i] >> 4];
        out[2 * i + 1] = H[p[i] & 15];
    }
}
