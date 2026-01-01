// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx_fbc: framebuffer-compression decoder / encoder (core/agx_fbc.c). The corpus agreement with agxfb.py (265 of 267 textures) is the separate harness fbc_corpus.c. */
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agx_fbc.h"

static uint32_t rd_u32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t rng_s = 12345;
static uint32_t rnd(void)
{
    rng_s = rng_s * 1664525u + 1013904223u;
    return rng_s >> 8;
}

/* an image with solid areas (so both record kinds appear) and noise */
static void make_img(uint8_t *img, uint32_t w, uint32_t h, unsigned bpp)
{
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++)
            for (unsigned b = 0; b < bpp; b++)
                img[((uint64_t)y * w + x) * bpp + b] = (x < w / 2 && y < h / 2) ? (uint8_t)(0x30 + b) : (uint8_t)rnd();
}

TEST(fbc_layout_known_sizes)
{
    struct agx_fbc_surf s;

    CHECK_EQ(agx_fbc_layout(&s, 64, 64, AGX_FBC_RGBA8, 1, 1), AGX_OK);
    CHECK_EQ(s.data_bytes, 16384);
    CHECK_EQ(s.tag_bytes, 128); /* r_clear: 128 tag bytes */
    CHECK_EQ(agx_fbc_layout(&s, 50, 37, AGX_FBC_RGBA8, 1, 1), AGX_OK);
    CHECK_EQ(s.data_bytes, 16384); /* 64x64 power-of-two tile */
    CHECK_EQ(s.ntx, 4);
    CHECK_EQ(s.nty, 3);
    CHECK_EQ(agx_fbc_layout(&s, 1, 1, AGX_FBC_RGBA8, 1, 0), AGX_OK);
    CHECK_EQ(s.tag_bytes, 0);
    CHECK_EQ(agx_fbc_layout(&s, 0, 8, AGX_FBC_RGBA8, 1, 1), AGX_EINVAL);
    CHECK_EQ(agx_fbc_layout(&s, 8, 8, AGX_FBC_NFMT, 1, 1), AGX_EINVAL);
    CHECK_EQ(agx_fbc_layout(&s, 16385, 8, AGX_FBC_RGBA8, 1, 1), AGX_EINVAL);
    CHECK_EQ(agx_fbc_fmt_from_mtl(70), AGX_FBC_RGBA8);
    CHECK_EQ(agx_fbc_fmt_from_mtl(92), -1);
    CHECK_EQ(agx_fbc_rec_size(4, 0x03), 4);
    CHECK_EQ(agx_fbc_rec_size(4, 0x7f), 128);
    CHECK_EQ(agx_fbc_rec_size(16, 0xff), 512);
    CHECK_EQ(agx_fbc_rec_size(1, 0x60), 1);
    CHECK_EQ(agx_fbc_rec_size(4, 0), 0);
}

static void roundtrip(unsigned fmt, uint32_t w, uint32_t h, int solid_ok)
{
    struct agx_fbc_surf s;
    const unsigned bpp = agx_fbc_bpp(fmt);
    uint8_t *img = malloc((size_t)w * h * bpp), *out = malloc((size_t)w * h * bpp);
    uint8_t *d, *t;
    struct agx_fbc_stats st;

    CHECK_EQ(agx_fbc_layout(&s, w, h, fmt, 1, 1), AGX_OK);
    d = malloc(s.data_bytes);
    t = malloc(s.tag_bytes);
    make_img(img, w, h, bpp);
    CHECK_EQ(agx_fbc_encode(&s, img, (size_t)w * h * bpp, solid_ok, d, s.data_bytes, t, s.tag_bytes), AGX_OK);
    CHECK_EQ(agx_fbc_decode(&s, d, s.data_bytes, t, s.tag_bytes, out, (size_t)w * h * bpp, &st), AGX_OK);
    CHECK_MEM(img, out, (size_t)w * h * bpp);
    CHECK_EQ(st.unknown, 0);
    CHECK_EQ(st.comp, 0);
    if (solid_ok && w >= 32 && h >= 32)
        CHECK(st.solid > 0 && st.raw > 0);
    if (!solid_ok)
        CHECK_EQ(st.solid, 0);
    free(img), free(out), free(d), free(t);
}

TEST(fbc_roundtrip_formats_and_sizes)
{
    static const unsigned fmts[] = {AGX_FBC_R8, AGX_FBC_RG8, AGX_FBC_RGBA8, AGX_FBC_BGRA8, AGX_FBC_DEPTH32F, AGX_FBC_R32F, AGX_FBC_RGBA16F, AGX_FBC_RGBA32F,
                                    AGX_FBC_SRGBA8, AGX_FBC_R16F, AGX_FBC_RG16F, AGX_FBC_RGB10A2, AGX_FBC_STENCIL8};
    static const uint32_t sz[][2] = {{16, 16}, {64, 64}, {50, 37}, {33, 17}, {100, 100}, {130, 70}};

    for (unsigned f = 0; f < sizeof fmts / sizeof fmts[0]; f++)
        for (unsigned i = 0; i < sizeof sz / sizeof sz[0]; i++) {
            roundtrip(fmts[f], sz[i][0], sz[i][1], 1);
            roundtrip(fmts[f], sz[i][0], sz[i][1], 0);
        }
}

TEST(fbc_fill_solid_is_the_macos_clear_state)
{
    struct agx_fbc_surf s;
    uint8_t d[16384], t[128], out[16384];
    const uint8_t px[4] = {0x11, 0x22, 0x33, 0x44};
    struct agx_fbc_stats st;

    CHECK_EQ(agx_fbc_layout(&s, 64, 64, AGX_FBC_RGBA8, 1, 1), AGX_OK);
    CHECK_EQ(agx_fbc_fill_solid(&s, px, d, sizeof d, t, sizeof t), AGX_OK);
    for (unsigned i = 0; i < 128; i++)
        CHECK_EQ(t[i], 0x03);
    CHECK_EQ(agx_fbc_decode(&s, d, sizeof d, t, sizeof t, out, sizeof out, &st), AGX_OK);
    CHECK_EQ(st.solid, 128);
    for (unsigned i = 0; i < 4096; i++)
        CHECK_EQ(rd_u32(out + 4 * i), 0x44332211u);
}

TEST(fbc_plain_morton)
{
    struct agx_fbc_surf s;
    uint8_t d[16384], out[16384];
    const uint8_t px[4] = {9, 8, 7, 6};

    CHECK_EQ(agx_fbc_layout(&s, 64, 64, AGX_FBC_RGBA8, 1, 0), AGX_OK);
    CHECK_EQ(agx_fbc_plain_off(&s, 1, 0), 4);
    CHECK_EQ(agx_fbc_plain_off(&s, 0, 1), 8);
    CHECK_EQ(agx_fbc_plain_off(&s, 2, 0), 16);
    CHECK_EQ(agx_fbc_fill_plain(&s, px, d, sizeof d), AGX_OK);
    CHECK_EQ(agx_fbc_decode(&s, d, sizeof d, NULL, 0, out, sizeof out, NULL), AGX_OK);
    for (unsigned i = 0; i < 4096; i++)
        CHECK_EQ(rd_u32(out + 4 * i), 0x06070809u);
    {
        uint8_t img[7 * 5 * 4], back[7 * 5 * 4], dd[128 * 4];
        struct agx_fbc_surf p;

        make_img(img, 7, 5, 4);
        CHECK_EQ(agx_fbc_layout(&p, 7, 5, AGX_FBC_RGBA8, 1, 0), AGX_OK);
        CHECK(p.data_bytes <= sizeof dd);
        CHECK_EQ(agx_fbc_encode_plain(&p, img, sizeof img, dd, sizeof dd), AGX_OK);
        CHECK_EQ(agx_fbc_decode(&p, dd, sizeof dd, NULL, 0, back, sizeof back, NULL), AGX_OK);
        CHECK_MEM(img, back, sizeof img);
    }
}

/* bit writer for hand-built compressed records */
struct bw {
    uint8_t b[64];
    unsigned p;
};
static void put(struct bw *w, uint32_t v, unsigned n)
{
    for (unsigned i = 0; i < n; i++, w->p++)
        w->b[w->p >> 3] = (uint8_t)(w->b[w->p >> 3] | ((v >> i) & 1u) << (w->p & 7));
}

/* a one-tile 16x16 rgba8 surface whose subtile 0 carries the record rec (size bytes) and the other seven are solid 0x7f.. */
static agx_status one_tile(const uint8_t *rec, unsigned size, uint8_t *out, struct agx_fbc_stats *st)
{
    struct agx_fbc_surf s;
    uint8_t d[1024] = {0}, t[128];
    const uint8_t sol[4] = {1, 2, 3, 4};
    unsigned o = 0;

    agx_fbc_layout(&s, 16, 16, AGX_FBC_RGBA8, 1, 1);
    for (unsigned i = 0; i < 128; i++)
        t[i] = 0x03;
    t[0] = (uint8_t)(size - 1);
    for (unsigned i = 0; i < size; i++)
        d[o++] = rec[i];
    for (unsigned k = 1; k < 8; k++)
        for (unsigned b = 0; b < 4; b++)
            d[o++] = sol[b];
    return agx_fbc_decode(&s, d, sizeof d, t, sizeof t, out, 16 * 16 * 4, st);
}

TEST(fbc_compressed_record_flat_with_residuals)
{
    /* R: flat (m 0), width field 1 (w 2), no codes / bias; G B A constant (m 3) with anchors 10 20 30; anchor R 100; residual of slot s = s % 3 - 1 */
    struct bw w = {{0}, 0};
    uint8_t out[1024];
    struct agx_fbc_stats st;
    unsigned size;

    put(&w, 0, 5), put(&w, 3, 5), put(&w, 3, 5), put(&w, 3, 5); /* modes */
    put(&w, 1, 3), put(&w, 0, 3), put(&w, 0, 3), put(&w, 0, 3);  /* widths - 1 */
    put(&w, 100, 8), put(&w, 10, 8), put(&w, 20, 8), put(&w, 30, 8);
    for (unsigned s = 1; s < 32; s++)
        put(&w, (uint32_t)((int)(s % 3) - 1) & 3, 2);
    size = (w.p + 7) / 8;
    CHECK_EQ(size, 16);
    CHECK_EQ(one_tile(w.b, size, out, &st), AGX_OK);
    CHECK_EQ(st.comp, 1);
    CHECK_EQ(st.solid, 7);
    CHECK_EQ(st.unknown, 0);
    for (unsigned i = 0; i < 32; i++) { /* subtile 0 = Morton pixels 0..31 of the tile = x 0..7, y 0..3 */
        uint32_t x = 0, y = 0;

        for (unsigned b = 0; b < 4; b++)
            x |= ((i >> (2 * b)) & 1u) << b, y |= ((i >> (2 * b + 1)) & 1u) << b;
        CHECK_EQ(out[(y * 16 + x) * 4 + 0], (uint8_t)(i == 0 ? 100 : 100 + (int)(i % 3) - 1));
        CHECK_EQ(out[(y * 16 + x) * 4 + 1], 10);
        CHECK_EQ(out[(y * 16 + x) * 4 + 2], 20);
        CHECK_EQ(out[(y * 16 + x) * 4 + 3], 30);
    }
}

TEST(fbc_compressed_record_dpcm_and_bit4)
{
    /* every channel DPCM (m 1) with width 1; anchors (pixel 7): 50 60 70 80; residual +1 in slot 1 (= pixel 1) for R only; pixel 1 = pixel 4 + 1, pixel 0 = pixel 1 + 0 */
    struct bw w = {{0}, 0};
    uint8_t out[1024];
    struct agx_fbc_stats st;
    unsigned size;

    for (unsigned c = 0; c < 4; c++)
        put(&w, 1, 5);
    for (unsigned c = 0; c < 4; c++)
        put(&w, 0, 3); /* w 1: one residual bit, signed: 0 or -1 */
    put(&w, 50, 8), put(&w, 60, 8), put(&w, 70, 8), put(&w, 80, 8);
    for (unsigned s = 1; s < 32; s++)
        for (unsigned c = 0; c < 4; c++)
            put(&w, (s == 1 && c == 0) ? 1 : 0, 1); /* the bit pattern 1 of a 1-bit signed residual is -1 */
    size = (w.p + 7) / 8;
    CHECK_EQ(one_tile(w.b, size, out, &st), AGX_OK);
    CHECK_EQ(st.comp, 1);
    /* pixel 1 = (1,0) of the tile, pixel 0 = (0,0): R = 50 - 1 = 49, everything else 50 */
    CHECK_EQ(out[0], 49);
    CHECK_EQ(out[4], 49);
    CHECK_EQ(out[8], 50);
    CHECK_EQ(out[1], 60);
    CHECK_EQ(out[2], 70);
    CHECK_EQ(out[3], 80);
    /* the same with bit 4 on channel 0 (R holds R - G): R becomes 49 + 60 and 50 + 60 */
    memset(&w, 0, sizeof w);
    put(&w, 1 | 16, 5), put(&w, 1, 5), put(&w, 1, 5), put(&w, 1, 5);
    for (unsigned c = 0; c < 4; c++)
        put(&w, 0, 3);
    put(&w, 50, 8), put(&w, 60, 8), put(&w, 70, 8), put(&w, 80, 8);
    for (unsigned s = 1; s < 32; s++)
        for (unsigned c = 0; c < 4; c++)
            put(&w, (s == 1 && c == 0) ? 1 : 0, 1);
    CHECK_EQ(one_tile(w.b, (w.p + 7) / 8, out, &st), AGX_OK);
    CHECK_EQ(out[0], 109);
    CHECK_EQ(out[8], 110);
}

TEST(fbc_refuses_malformed_input)
{
    struct agx_fbc_surf s;
    uint8_t d[1024] = {0}, t[128], out[1024], big[2048];
    struct agx_fbc_stats st;

    CHECK_EQ(agx_fbc_layout(&s, 16, 16, AGX_FBC_RGBA8, 1, 1), AGX_OK);
    memset(t, 0x03, sizeof t);
    CHECK_EQ(agx_fbc_decode(&s, d, sizeof d, t, sizeof t, out, sizeof out, &st), AGX_OK);
    CHECK_EQ(agx_fbc_decode(&s, d, sizeof d - 1, t, sizeof t, out, sizeof out, NULL), AGX_EINVAL);   /* data plane short */
    CHECK_EQ(agx_fbc_decode(&s, d, sizeof d, t, 127, out, sizeof out, NULL), AGX_EINVAL);            /* tag plane short */
    CHECK_EQ(agx_fbc_decode(&s, d, sizeof d, NULL, 0, out, sizeof out, NULL), AGX_EINVAL);           /* compressed, no tags */
    CHECK_EQ(agx_fbc_decode(&s, d, sizeof d, t, sizeof t, out, sizeof out - 1, NULL), AGX_EINVAL);   /* output short */
    CHECK_EQ(agx_fbc_decode(NULL, d, sizeof d, t, sizeof t, out, sizeof out, NULL), AGX_EINVAL);
    memset(t, 0xff, sizeof t); /* eight 256-byte records in a 1 KiB tile: the fifth runs past the data plane */
    CHECK_EQ(agx_fbc_decode(&s, d, sizeof d, t, sizeof t, out, sizeof out, NULL), AGX_EINVAL);
    /* a compressed record whose stream is longer than its size: counted, marked, not an error */
    memset(t, 0x03, sizeof t);
    t[0] = 5;
    memset(d, 0xff, 6);
    CHECK_EQ(agx_fbc_decode(&s, d, sizeof d, t, sizeof t, out, sizeof out, &st), AGX_OK);
    CHECK_EQ(st.unknown, 1);
    CHECK_EQ(out[0], 0xff), CHECK_EQ(out[1], 0x00), CHECK_EQ(out[2], 0xff);
    /* encoder with short buffers */
    memset(big, 1, sizeof big);
    CHECK_EQ(agx_fbc_encode(&s, big, 1023, 1, d, sizeof d, t, sizeof t), AGX_EINVAL);
    CHECK_EQ(agx_fbc_encode(&s, big, 1024, 1, d, 1000, t, sizeof t), AGX_EINVAL);
    CHECK_EQ(agx_fbc_encode(&s, big, 1024, 1, d, sizeof d, t, 100), AGX_EINVAL);
}

TEST(fbc_rgba8_view)
{
    uint8_t h[8] = {0x00, 0x3c, 0x00, 0x38, 0x00, 0x00, 0x00, 0xbc}, rgba[4], f[4] = {0, 0, 0x80, 0x3f}, nan[4] = {0, 0, 0xc0, 0x7f}, bgra[4] = {1, 2, 3, 4}, ten[4] = {0, 0, 0x00, 0x3f};

    CHECK_EQ(agx_fbc_to_rgba8(AGX_FBC_RGBA16F, h, 8, 1, 1, rgba, 4), AGX_OK);
    CHECK_EQ(rgba[0], 255); /* 1.0 */
    CHECK_EQ(rgba[1], 128); /* 0.5 (a tie: 127.5 rounds to the even 128) */
    CHECK_EQ(rgba[2], 0);
    CHECK_EQ(rgba[3], 0);   /* -1.0 clamps */
    CHECK_EQ(agx_fbc_to_rgba8(AGX_FBC_DEPTH32F, f, 4, 1, 1, rgba, 4), AGX_OK);
    CHECK_EQ(rgba[0], 255), CHECK_EQ(rgba[3], 255);
    CHECK_EQ(agx_fbc_to_rgba8(AGX_FBC_R32F, nan, 4, 1, 1, rgba, 4), AGX_OK);
    CHECK_EQ(rgba[0], 0);
    CHECK_EQ(agx_fbc_to_rgba8(AGX_FBC_R32F, ten, 4, 1, 1, rgba, 4), AGX_OK);
    CHECK_EQ(rgba[1], 128);
    CHECK_EQ(agx_fbc_to_rgba8(AGX_FBC_BGRA8, bgra, 4, 1, 1, rgba, 4), AGX_OK);
    CHECK_EQ(rgba[0], 3), CHECK_EQ(rgba[2], 1);
    CHECK_EQ(agx_fbc_to_rgba8(AGX_FBC_R8, bgra, 1, 1, 1, rgba, 4), AGX_OK);
    CHECK_EQ(rgba[1], 1), CHECK_EQ(rgba[3], 255);
    CHECK_EQ(agx_fbc_to_rgba8(AGX_FBC_RGBA8, bgra, 3, 1, 1, rgba, 4), AGX_EINVAL);
}
