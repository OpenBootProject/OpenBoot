// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GPU framebuffer compression decoder / encoder: see agx_fbc.h. Pure code. Labels: P = verified by openboot-windows-drivers/tools/agxcap/agxfb.py verify against the CPU-read reference
 * of the capture textures (fb-compress-report.md), and this port agrees with agxfb.py on every texture of both corpora (openboot-windows-drivers/tests/agxkmd_host/fbc_corpus.c). */
#include "agx_fbc.h"

/* ---- format table: bytes per pixel, channels in memory order from bit 0 with bits, mode-field bits, width-field bits, group-code bits (P per format) ---- */
struct fdesc {
    const char *name;
    uint16_t mtl;
    uint8_t bpp, nch;
    uint8_t bits[4], mb[4], rb[4], cb[4];
};
#define C8x4 {8, 8, 8, 8}, {5, 5, 5, 5}, {3, 3, 3, 3}, {2, 2, 2, 2}
#define C16x4 {16, 16, 16, 16}, {5, 5, 5, 5}, {4, 4, 4, 4}, {2, 2, 2, 2}
#define C32x4 {32, 32, 32, 32}, {5, 5, 5, 5}, {5, 5, 5, 5}, {4, 4, 4, 4}
static const struct fdesc fd[AGX_FBC_NFMT] = {
    [AGX_FBC_R8] = {"r8", 10, 1, 1, {8}, {4}, {3}, {2}},
    [AGX_FBC_RG8] = {"rg8", 30, 2, 2, {8, 8}, {5, 5}, {3, 3}, {2, 2}},
    [AGX_FBC_RGBA8] = {"rgba8", 70, 4, 4, C8x4},
    [AGX_FBC_BGRA8] = {"bgra8", 80, 4, 4, C8x4},
    [AGX_FBC_SRGBA8] = {"srgba8", 71, 4, 4, C8x4},
    [AGX_FBC_STENCIL8] = {"stencil8", 253, 1, 1, {8}, {4}, {3}, {2}},
    [AGX_FBC_R16F] = {"r16f", 25, 2, 1, {16}, {4}, {4}, {2}},
    [AGX_FBC_R16U] = {"r16u", 23, 2, 1, {16}, {4}, {4}, {2}},
    [AGX_FBC_RG16F] = {"rg16f", 65, 4, 2, {16, 16}, {5, 5}, {4, 4}, {2, 2}},
    [AGX_FBC_RGBA16F] = {"rgba16f", 115, 8, 4, C16x4},
    [AGX_FBC_RGBA16U] = {"rgba16u", 110, 8, 4, C16x4},
    [AGX_FBC_R32F] = {"r32f", 55, 4, 1, {32}, {5}, {5}, {4}},
    [AGX_FBC_DEPTH32F] = {"depth32f", 252, 4, 1, {32}, {5}, {5}, {4}},
    [AGX_FBC_RGBA32F] = {"rgba32f", 125, 16, 4, C32x4},
    [AGX_FBC_RGB10A2] = {"rgb10a2", 90, 4, 4, {10, 10, 10, 2}, {5, 5, 5, 4}, {4, 4, 4, 1}, {2, 2, 2, 2}},
};

int agx_fbc_fmt_from_mtl(unsigned code)
{
    for (unsigned i = 0; i < AGX_FBC_NFMT; i++)
        if (fd[i].mtl == code)
            return (int)i;
    return -1;
}
unsigned agx_fbc_bpp(unsigned fmt) { return fmt < AGX_FBC_NFMT ? fd[fmt].bpp : 0; }
const char *agx_fbc_fmt_name(unsigned fmt) { return fmt < AGX_FBC_NFMT ? fd[fmt].name : "?"; }

/* ---- geometry ---- */
static uint32_t npot(uint32_t v)
{
    uint32_t p = 1;

    while (p < v)
        p <<= 1;
    return p;
}
static uint32_t ilog2(uint32_t v) /* v a power of two */
{
    uint32_t n = 0;

    while (v > 1) {
        v >>= 1;
        n++;
    }
    return n;
}
static uint32_t inter(uint32_t x, uint32_t y) /* x in the even bits (16-bit inputs) */
{
    uint32_t r = 0;

    for (unsigned i = 0; i < 16; i++)
        r |= ((x >> i) & 1u) << (2 * i) | ((y >> i) & 1u) << (2 * i + 1);
    return r;
}
static void deinter(uint32_t i, uint32_t *x, uint32_t *y)
{
    uint32_t a = 0, b = 0;

    for (unsigned k = 0; k < 16; k++) {
        a |= ((i >> (2 * k)) & 1u) << k;
        b |= ((i >> (2 * k + 1)) & 1u) << k;
    }
    *x = a;
    *y = b;
}
static uint32_t up128(uint64_t v) { return (uint32_t)((v + 127) & ~127ull); }

/* data bytes of one level as agxfb.py Layout counts it */
static uint64_t level_data(uint32_t w, uint32_t h, unsigned bpp, uint32_t *tw, uint32_t *th, uint32_t *aw)
{
    static const uint16_t TW[17] = {0, 128, 128, 0, 64, 0, 0, 0, 64, 0, 0, 0, 0, 0, 0, 0, 32}, TH[17] = {0, 128, 64, 0, 64, 0, 0, 0, 32, 0, 0, 0, 0, 0, 0, 0, 32};
    const uint32_t ttw = TW[bpp], tth = TH[bpp];
    uint64_t d;

    if (w >= ttw && h >= tth) {
        *tw = ttw;
        *th = tth;
        *aw = (w + ttw - 1) / ttw * ttw;
        d = (uint64_t)*aw * ((h + tth - 1) / tth) * tth * bpp;
    } else {
        uint32_t pw = npot(w), ph = npot(h);

        *tw = *th = pw < ph ? pw : ph;
        *aw = pw;
        d = (uint64_t)pw * ph * bpp;
    }
    return d;
}

agx_status agx_fbc_layout(struct agx_fbc_surf *s, uint32_t w, uint32_t h, unsigned fmt, unsigned levels, unsigned compressed)
{
    uint64_t d;
    uint32_t tw, th, aw, mw, mh;

    if (!s || fmt >= AGX_FBC_NFMT || w < 1 || h < 1 || w > 16384 || h > 16384 || levels < 1 || levels > 15)
        return AGX_EINVAL;
    *s = (struct agx_fbc_surf){0};
    s->w = w;
    s->h = h;
    s->fmt = (uint8_t)fmt;
    s->bpp = fd[fmt].bpp;
    s->nch = fd[fmt].nch;
    s->compressed = compressed ? 1 : 0;
    d = up128(level_data(w, h, s->bpp, &s->tw, &s->th, &s->awidth));
    if (levels > 1) { /* H (2 textures): the full chain to 1x1 comes before the tag plane, every level rounded to 128 */
        uint32_t lw = w, lh = h;

        while (lw > 1 || lh > 1) {
            lw = lw > 1 ? lw / 2 : 1;
            lh = lh > 1 ? lh / 2 : 1;
            if (lw >= 16 || lh >= 16)
                d += up128(level_data(lw, lh, s->bpp, &tw, &th, &aw));
            else
                d += up128((uint64_t)npot(lw) * npot(lh) * s->bpp);
        }
    }
    if (d > 0x7fffffffu)
        return AGX_EINVAL;
    s->data_bytes = (uint32_t)d;
    mw = npot(w > 16 ? w : 16) / 16;
    mh = npot(h > 16 ? h : 16) / 16;
    if (s->bpp == 16)
        mh *= 2;
    s->mw = mw;
    s->mh = mh;
    s->ntx = (w + 15) / 16;
    s->nty = (h + 15) / 16;
    if (s->compressed) {
        uint64_t t = (uint64_t)mw * mh * 8;

        if (t + d > 0x7fffffffu)
            return AGX_EINVAL;
        s->tag_bytes = up128(t);
    }
    return AGX_OK;
}

uint64_t agx_fbc_plain_off(const struct agx_fbc_surf *s, uint32_t x, uint32_t y)
{
    const uint32_t mx = s->tw - 1, my = s->th - 1;

    return (((uint64_t)(y & ~my) * s->awidth) + (uint64_t)(x & ~mx) * s->th + inter(x & mx, y & my)) * s->bpp;
}

static uint32_t meta_index(const struct agx_fbc_surf *s, uint32_t tx, uint32_t ty)
{
    const uint32_t W = s->mw, H = s->mh, major = W > H ? tx : ty, ib = ilog2(W < H ? W : H), m = (1u << ib) - 1;

    return inter(tx & m, ty & m) + ((major & ~m) << ib);
}

/* the 8 tag-byte positions of tile (tx, ty) in the tag plane (16 B/px: two 16x8 metadata tiles, bytes 0..3 of each) */
static void tag_pos(const struct agx_fbc_surf *s, uint32_t tx, uint32_t ty, uint64_t pos[8])
{
    if (s->bpp == 16) {
        const uint64_t a = (uint64_t)meta_index(s, tx, 2 * ty) * 8, b = (uint64_t)meta_index(s, tx, 2 * ty + 1) * 8;

        for (unsigned k = 0; k < 4; k++) {
            pos[k] = a + k;
            pos[4 + k] = b + k;
        }
    } else {
        const uint64_t o = (uint64_t)meta_index(s, tx, ty) * 8;

        for (unsigned k = 0; k < 8; k++)
            pos[k] = o + k;
    }
}

unsigned agx_fbc_rec_size(unsigned bpp, unsigned tag)
{
    tag &= 0xff;
    if (tag == 0)
        return 0;
    if (bpp == 1)
        return (tag & 0x1fu) + 1;
    if (bpp == 2)
        return (tag & 0x3fu) + 1;
    if (bpp == 16)
        return (tag + 1) * 2;
    return tag + 1;
}

static int is_solid(unsigned bpp, unsigned tag) { return (bpp == 1 && tag == 0x60) || agx_fbc_rec_size(bpp, tag) == bpp; }

static const uint8_t RAWTAG[17] = {0, 0x1f, 0x3f, 0, 0x7f, 0, 0, 0, 0xff, 0, 0, 0, 0, 0, 0, 0, 0xff};
static const uint8_t SOLIDTAG[17] = {0, 0x60, 0x01, 0, 0x03, 0, 0, 0, 0x07, 0, 0, 0, 0, 0, 0, 0, 0x07};

/* ---- compressed record (4 channels at most) ---- */
/* DPCM predictor pixel of each of the 32 subtile pixels (the neighbour one step toward the anchor (3,1)), and an order in which every pixel comes after its
 * predictor (anchor 7 first). Generated from agxfb.py _pred(). */
static const uint8_t PRED[32] = {1, 4, 3, 6, 7, 7, 7, 0, 9, 12, 11, 12, 7, 7, 12, 13, 7, 16, 7, 18, 17, 20, 19, 22, 7, 24, 24, 24, 25, 28, 27, 30};
static const uint8_t ORDER[32] = {7, 4, 5, 6, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 1, 3, 9, 11, 0, 2, 8, 10};
static const uint8_t SLOT[32] = {7, 1, 2, 3, 4, 5, 6, 0, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31};

struct bitr {
    const uint8_t *b;
    uint32_t len, p;  /* record bytes, bits consumed from the record */
    uint32_t pre, q, spare; /* the tag's leading header bits (1 / 2 B per pixel) */
};
static uint32_t getb(struct bitr *r, unsigned n)
{
    uint32_t v = 0;

    for (unsigned i = 0; i < n; i++) {
        if (r->q < r->spare) {
            v |= ((r->pre >> r->q) & 1u) << i;
            r->q++;
        } else {
            const uint32_t q = r->p++;

            if ((q >> 3) < r->len)
                v |= (uint32_t)((r->b[q >> 3] >> (q & 7)) & 1u) << i;
        }
    }
    return v;
}
static uint32_t sx(uint32_t v, unsigned n) { return n && n < 32 && ((v >> (n - 1)) & 1u) ? v | ~((1u << n) - 1) : v; }

/* 32 pixels of a compressed record into px (bpp bytes each); 0 = ok, -1 = the stream overruns the record */
static int decode_rec(const uint8_t *rec, unsigned size, unsigned tag, const struct fdesc *f, uint8_t *px)
{
    struct bitr r = {rec, size, 0, 0, 0, 0};
    const unsigned nch = f->nch;
    uint32_t m[4], w[4], anchor[4], code[4][4], bias[4], res[32][4], val[32][4];
    unsigned spare = f->bpp == 1 ? 3 : f->bpp == 2 ? 2 : 0;

    r.spare = spare;
    r.pre = spare ? (tag & 0xffu) >> (8 - spare) : 0;
    for (unsigned c = 0; c < nch; c++)
        m[c] = getb(&r, f->mb[c]);
    for (unsigned c = 0; c < nch; c++)
        w[c] = getb(&r, f->rb[c]) + 1;
    for (unsigned c = 0; c < nch; c++)
        anchor[c] = getb(&r, f->bits[c]);
    for (unsigned c = 0; c < nch; c++) {
        for (unsigned g = 0; g < 4; g++)
            code[c][g] = 0;
        if (m[c] & 4) {
            const unsigned cb = f->cb[c];

            for (unsigned g = 0; g < 4; g++)
                code[c][g] = getb(&r, cb);
        }
    }
    for (unsigned c = 0; c < nch; c++)
        bias[c] = (m[c] & 8) ? sx(getb(&r, w[c]), w[c]) : 0;
    for (unsigned i = 0; i < 32; i++)
        for (unsigned c = 0; c < 4; c++)
            res[i][c] = 0;
    for (unsigned s = 1; s < 32; s++)
        for (unsigned c = 0; c < nch; c++) {
            unsigned wg;
            uint32_t v;
            const uint32_t cd = code[c][s >> 3];

            if ((m[c] & 3) == 3)
                continue;
            wg = w[c] > cd ? w[c] - cd : 0;
            v = sx(getb(&r, wg), wg);
            if (cd == 0)
                v -= bias[c];
            res[(m[c] & 1) ? SLOT[s] : s][c] = v;
        }
    if ((r.p + 7) / 8 > size)
        return -1;
    for (unsigned c = 0; c < nch; c++) {
        const uint32_t M = f->bits[c] >= 32 ? 0xffffffffu : (1u << f->bits[c]) - 1;

        if ((m[c] & 3) == 3) {
            for (unsigned i = 0; i < 32; i++)
                val[i][c] = anchor[c];
        } else if (m[c] & 1) {
            val[7][c] = anchor[c];
            for (unsigned k = 1; k < 32; k++) {
                const unsigned i = ORDER[k];

                val[i][c] = (val[PRED[i]][c] + res[i][c]) & M;
            }
        } else {
            for (unsigned i = 0; i < 32; i++)
                val[i][c] = (i == 0 ? anchor[c] : anchor[c] + res[i][c]) & M;
        }
    }
    if (nch > 1)
        for (unsigned c = 0; c < nch; c++)
            if (c != 1 && f->mb[c] > 4 && (m[c] & 16)) {
                const uint32_t M = f->bits[c] >= 32 ? 0xffffffffu : (1u << f->bits[c]) - 1;

                for (unsigned i = 0; i < 32; i++)
                    val[i][c] = (val[i][c] + val[i][1]) & M;
            }
    for (unsigned i = 0; i < 32; i++) {
        uint8_t *o = px + i * f->bpp;
        unsigned sh = 0;

        for (unsigned b = 0; b < f->bpp; b++)
            o[b] = 0;
        for (unsigned c = 0; c < nch; c++) {
            const unsigned nb = f->bits[c];

            for (unsigned b = 0; b < nb; b++, sh++)
                o[sh >> 3] = (uint8_t)(o[sh >> 3] | ((val[i][c] >> b) & 1u) << (sh & 7));
        }
    }
    return 0;
}

/* marker pixel of a subtile that could not be decoded (agxfb.py MARK) */
static void mark_px(unsigned bpp, uint8_t *p)
{
    static const uint8_t M1[1] = {0xff}, M2[2] = {0x00, 0xf8}, M4[4] = {0xff, 0x00, 0xff, 0xff}, M8[8] = {0x00, 0x3c, 0x00, 0x00, 0x00, 0x3c, 0x00, 0x3c},
                         M16[16] = {0, 0, 0x80, 0x3f, 0, 0, 0x80, 0x3f, 0, 0, 0x80, 0x3f, 0, 0, 0x80, 0x3f};
    const uint8_t *m = bpp == 1 ? M1 : bpp == 2 ? M2 : bpp == 4 ? M4 : bpp == 8 ? M8 : M16;

    for (unsigned i = 0; i < bpp; i++)
        p[i] = m[i];
}

/* ybase: the first image row of out (a band decode writes 16 rows into a small buffer, the whole-image decode has ybase 0) */
static void put_px(const struct agx_fbc_surf *s, uint8_t *out, uint32_t X, uint32_t Y, uint32_t ybase, const uint8_t *px)
{
    if (X < s->w && Y < s->h) {
        uint8_t *d = out + ((uint64_t)(Y - ybase) * s->w + X) * s->bpp;

        for (unsigned b = 0; b < s->bpp; b++)
            d[b] = px[b];
    }
}

/* one row of 16x16 compression tiles (ty) of a compressed surface; z accumulates the record counts */
static agx_status decode_tilerow(const struct agx_fbc_surf *s, const uint8_t *data, size_t data_len, const uint8_t *tags, size_t tag_len, uint32_t ty, uint8_t *out, uint32_t ybase,
                                 struct agx_fbc_stats *z)
{
    const unsigned bpp = s->bpp;
    uint8_t px[32 * 16];

    for (uint32_t tx = 0; tx < s->ntx; tx++) {
        uint64_t tp[8], base = agx_fbc_plain_off(s, tx * 16, ty * 16), o = 0;

        tag_pos(s, tx, ty, tp);
        for (unsigned k = 0; k < 8; k++) {
            unsigned tg, size;
            const uint8_t *rec;
            int kind; /* 0 empty 1 raw 2 solid 3 comp 4 unknown */

            if (tp[k] >= tag_len)
                return AGX_EINVAL;
            tg = tags[tp[k]];
            size = agx_fbc_rec_size(bpp, tg);
            if (bpp == 16 && k == 4) {
                base += 2048;
                o = 0;
            }
            if (base + o + size > data_len)
                return AGX_EINVAL;
            rec = data + base + o;
            o += size;
            if (size == 0) {
                kind = 0;
                for (unsigned i = 0; i < 32 * bpp; i++)
                    px[i] = 0;
            } else if (size == 32 * bpp) {
                kind = 1;
                for (unsigned i = 0; i < 32 * bpp; i++)
                    px[i] = rec[i];
            } else if (is_solid(bpp, tg)) {
                kind = 2;
                for (unsigned i = 0; i < 32; i++)
                    for (unsigned b = 0; b < bpp; b++)
                        px[i * bpp + b] = rec[b];
            } else if (decode_rec(rec, size, tg, &fd[s->fmt], px) == 0) {
                kind = 3;
            } else {
                kind = 4;
                for (unsigned i = 0; i < 32; i++)
                    mark_px(bpp, px + i * bpp);
            }
            z->empty += kind == 0;
            z->raw += kind == 1;
            z->solid += kind == 2;
            z->comp += kind == 3;
            z->unknown += kind == 4;
            for (unsigned i = 0; i < 32; i++) {
                uint32_t sx_, sy_;

                deinter(k * 32 + i, &sx_, &sy_);
                put_px(s, out, tx * 16 + sx_, ty * 16 + sy_, ybase, px + i * bpp);
            }
        }
    }
    return AGX_OK;
}

agx_status agx_fbc_decode(const struct agx_fbc_surf *s, const uint8_t *data, size_t data_len, const uint8_t *tags, size_t tag_len, uint8_t *out, size_t out_len,
                          struct agx_fbc_stats *stats)
{
    struct agx_fbc_stats z = {0};
    const unsigned bpp = s ? s->bpp : 0;

    if (stats)
        *stats = z;
    if (!s || !data || !out || bpp == 0 || data_len < s->data_bytes || out_len < (uint64_t)s->w * s->h * bpp || (s->compressed && (!tags || tag_len < s->tag_bytes)))
        return AGX_EINVAL;
    if (!s->compressed) {
        for (uint32_t y = 0; y < s->h; y++)
            for (uint32_t x = 0; x < s->w; x++) {
                const uint64_t o = agx_fbc_plain_off(s, x, y);

                if (o + bpp > data_len)
                    return AGX_EINVAL;
                put_px(s, out, x, y, 0, data + o);
            }
        return AGX_OK;
    }
    for (uint32_t ty = 0; ty < s->nty; ty++)
        if (decode_tilerow(s, data, data_len, tags, tag_len, ty, out, 0, &z) != AGX_OK)
            return AGX_EINVAL;
    if (stats)
        *stats = z;
    return AGX_OK;
}

agx_status agx_fbc_decode_band(const struct agx_fbc_surf *s, const uint8_t *data, size_t data_len, const uint8_t *tags, size_t tag_len, uint32_t ty, uint8_t *out, size_t out_len,
                               struct agx_fbc_stats *stats)
{
    const unsigned bpp = s ? s->bpp : 0;
    const uint32_t y0 = ty * 16u;
    uint32_t rows;

    if (!s || !data || !out || bpp == 0 || data_len < s->data_bytes || y0 >= s->h || (s->compressed && (!tags || tag_len < s->tag_bytes)))
        return AGX_EINVAL;
    rows = s->h - y0 < 16u ? s->h - y0 : 16u;
    if (out_len < (uint64_t)s->w * rows * bpp)
        return AGX_EINVAL;
    if (!s->compressed) {
        for (uint32_t y = y0; y < y0 + rows; y++)
            for (uint32_t x = 0; x < s->w; x++) {
                const uint64_t o = agx_fbc_plain_off(s, x, y);

                if (o + bpp > data_len)
                    return AGX_EINVAL;
                put_px(s, out, x, y, y0, data + o);
            }
        return AGX_OK;
    }
    return decode_tilerow(s, data, data_len, tags, tag_len, ty, out, y0, stats ? stats : &(struct agx_fbc_stats){0});
}

/* ---- encoder ---- */
static agx_status enc_check(const struct agx_fbc_surf *s, size_t data_len)
{
    if (!s || s->bpp == 0 || data_len < s->data_bytes)
        return AGX_EINVAL;
    return AGX_OK;
}
static void zero(uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        p[i] = 0;
}

/* pixel (x, y) of the linear image, or the single colour px when img is NULL; coordinates clamp to the image */
static const uint8_t *src_px(const struct agx_fbc_surf *s, const uint8_t *img, const uint8_t *px, uint32_t X, uint32_t Y)
{
    if (!img)
        return px;
    if (X >= s->w)
        X = s->w - 1;
    if (Y >= s->h)
        Y = s->h - 1;
    return img + ((uint64_t)Y * s->w + X) * s->bpp;
}

static agx_status enc_comp(const struct agx_fbc_surf *s, const uint8_t *img, const uint8_t *cpx, int solid_ok, uint8_t *data, size_t data_len, uint8_t *tags, size_t tag_len)
{
    const unsigned bpp = s->bpp;
    agx_status st = enc_check(s, data_len);

    if (st != AGX_OK || !s->compressed || !data || !tags || tag_len < s->tag_bytes)
        return AGX_EINVAL;
    zero(data, s->data_bytes);
    for (uint32_t i = 0; i < s->tag_bytes; i++)
        tags[i] = RAWTAG[bpp];
    for (uint32_t ty = 0; ty < s->nty; ty++)
        for (uint32_t tx = 0; tx < s->ntx; tx++) {
            uint64_t tp[8], base = agx_fbc_plain_off(s, tx * 16, ty * 16), o = 0;

            tag_pos(s, tx, ty, tp);
            for (unsigned k = 0; k < 8; k++) {
                const uint8_t *p0 = 0;
                int same = 1;

                if (bpp == 16 && k == 4) {
                    base += 2048;
                    o = 0;
                }
                for (unsigned i = 0; i < 32; i++) {
                    uint32_t x, y;
                    const uint8_t *p;

                    deinter(k * 32 + i, &x, &y);
                    p = src_px(s, img, cpx, tx * 16 + x, ty * 16 + y);
                    if (i == 0)
                        p0 = p;
                    for (unsigned b = 0; b < bpp; b++)
                        same &= p[b] == p0[b];
                }
                if (same && solid_ok) {
                    if (base + o + bpp > data_len)
                        return AGX_EINVAL;
                    for (unsigned b = 0; b < bpp; b++)
                        data[base + o + b] = p0[b];
                    tags[tp[k]] = SOLIDTAG[bpp];
                    o += bpp;
                } else {
                    if (base + o + 32 * bpp > data_len)
                        return AGX_EINVAL;
                    for (unsigned i = 0; i < 32; i++) {
                        uint32_t x, y;
                        const uint8_t *p;

                        deinter(k * 32 + i, &x, &y);
                        p = src_px(s, img, cpx, tx * 16 + x, ty * 16 + y);
                        for (unsigned b = 0; b < bpp; b++)
                            data[base + o + i * bpp + b] = p[b];
                    }
                    tags[tp[k]] = RAWTAG[bpp];
                    o += 32 * bpp;
                }
            }
        }
    return AGX_OK;
}

agx_status agx_fbc_encode(const struct agx_fbc_surf *s, const uint8_t *img, size_t img_len, int solid_ok, uint8_t *data, size_t data_len, uint8_t *tags, size_t tag_len)
{
    if (!s || !img || img_len < (uint64_t)s->w * s->h * s->bpp)
        return AGX_EINVAL;
    return enc_comp(s, img, 0, solid_ok, data, data_len, tags, tag_len);
}
agx_status agx_fbc_fill_solid(const struct agx_fbc_surf *s, const uint8_t *px, uint8_t *data, size_t data_len, uint8_t *tags, size_t tag_len)
{
    if (!px)
        return AGX_EINVAL;
    return enc_comp(s, 0, px, 1, data, data_len, tags, tag_len);
}

agx_status agx_fbc_fill_raw(const struct agx_fbc_surf *s, const uint8_t *px, uint8_t *data, size_t data_len, uint8_t *tags, size_t tag_len)
{
    if (!px)
        return AGX_EINVAL;
    return enc_comp(s, 0, px, 0, data, data_len, tags, tag_len);
}

static agx_status enc_plain(const struct agx_fbc_surf *s, const uint8_t *img, const uint8_t *px, uint8_t *data, size_t data_len)
{
    if (enc_check(s, data_len) != AGX_OK || !data)
        return AGX_EINVAL;
    zero(data, s->data_bytes);
    for (uint32_t y = 0; y < s->h; y++)
        for (uint32_t x = 0; x < s->w; x++) {
            const uint64_t o = agx_fbc_plain_off(s, x, y);
            const uint8_t *p = img ? img + ((uint64_t)y * s->w + x) * s->bpp : px;

            if (o + s->bpp > data_len)
                return AGX_EINVAL;
            for (unsigned b = 0; b < s->bpp; b++)
                data[o + b] = p[b];
        }
    return AGX_OK;
}
agx_status agx_fbc_encode_plain(const struct agx_fbc_surf *s, const uint8_t *img, size_t img_len, uint8_t *data, size_t data_len)
{
    if (!s || !img || img_len < (uint64_t)s->w * s->h * s->bpp)
        return AGX_EINVAL;
    return enc_plain(s, img, 0, data, data_len);
}
agx_status agx_fbc_fill_plain(const struct agx_fbc_surf *s, const uint8_t *px, uint8_t *data, size_t data_len)
{
    if (!px)
        return AGX_EINVAL;
    return enc_plain(s, 0, px, data, data_len);
}

/* ---- RGBA8 view ---- */
static uint32_t f16_to_f32(uint32_t h)
{
    const uint32_t sg = (h & 0x8000u) << 16;
    uint32_t e = (h >> 10) & 0x1f, m = h & 0x3ff;

    if (e == 0x1f)
        return sg | 0x7f800000u | m << 13;
    if (e == 0) {
        if (m == 0)
            return sg;
        e = 1;
        while (!(m & 0x400)) {
            m <<= 1;
            e--;
        }
        m &= 0x3ff;
        return sg | (e + 112) << 23 | m << 13;
    }
    return sg | (e + 112) << 23 | m << 13;
}
/* round(clamp(v, 0, 1) * 255) of an IEEE single (NaN -> 0) */
static uint8_t f32_to_u8(uint32_t b)
{
    const uint32_t e = (b >> 23) & 0xff, m = b & 0x7fffffu;
    uint64_t t;
    unsigned s;

    if (b & 0x80000000u)
        return 0;
    if (e == 0xff)
        return m ? 0 : 255;
    if (e >= 127)
        return 255;
    t = (uint64_t)(e ? (m | 0x800000u) : m) * 255;
    s = e ? 150 - e : 149;
    if (s >= 40)
        return 0;
    return (uint8_t)((t + (1ull << (s - 1))) >> s);
}

agx_status agx_fbc_to_rgba8(unsigned fmt, const uint8_t *img, size_t img_len, uint32_t w, uint32_t h, uint8_t *rgba, size_t rgba_len)
{
    const unsigned bpp = agx_fbc_bpp(fmt);

    if (!bpp || !img || !rgba || img_len < (uint64_t)w * h * bpp || rgba_len < (uint64_t)w * h * 4)
        return AGX_EINVAL;
    for (uint64_t i = 0; i < (uint64_t)w * h; i++) {
        const uint8_t *p = img + i * bpp;
        uint8_t *q = rgba + i * 4;
        uint32_t v[4];

        switch (fmt) {
        case AGX_FBC_RGBA8:
        case AGX_FBC_SRGBA8:
            q[0] = p[0], q[1] = p[1], q[2] = p[2], q[3] = p[3];
            break;
        case AGX_FBC_BGRA8:
            q[0] = p[2], q[1] = p[1], q[2] = p[0], q[3] = p[3];
            break;
        case AGX_FBC_R32F:
        case AGX_FBC_DEPTH32F:
            q[0] = q[1] = q[2] = f32_to_u8(p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24);
            q[3] = 255;
            break;
        case AGX_FBC_R16F:
            q[0] = q[1] = q[2] = f32_to_u8(f16_to_f32(p[0] | (uint32_t)p[1] << 8));
            q[3] = 255;
            break;
        case AGX_FBC_RG16F:
            q[0] = f32_to_u8(f16_to_f32(p[0] | (uint32_t)p[1] << 8));
            q[1] = f32_to_u8(f16_to_f32(p[2] | (uint32_t)p[3] << 8));
            q[2] = 0, q[3] = 255;
            break;
        case AGX_FBC_RGBA16F:
            for (unsigned c = 0; c < 4; c++)
                q[c] = f32_to_u8(f16_to_f32(p[2 * c] | (uint32_t)p[2 * c + 1] << 8));
            break;
        case AGX_FBC_RGBA32F:
            for (unsigned c = 0; c < 4; c++)
                q[c] = f32_to_u8(p[4 * c] | (uint32_t)p[4 * c + 1] << 8 | (uint32_t)p[4 * c + 2] << 16 | (uint32_t)p[4 * c + 3] << 24);
            break;
        case AGX_FBC_RGBA16U:
            for (unsigned c = 0; c < 4; c++) {
                v[c] = p[2 * c] | (uint32_t)p[2 * c + 1] << 8;
                q[c] = (uint8_t)(v[c] > 255 ? 255 : v[c]);
            }
            break;
        default:
            if (bpp == 1)
                q[0] = q[1] = q[2] = p[0], q[3] = 255;
            else
                q[0] = p[0], q[1] = bpp > 1 ? p[1] : 0, q[2] = bpp > 2 ? p[2] : 0, q[3] = 255;
            break;
        }
    }
    return AGX_OK;
}
