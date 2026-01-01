// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dbg_fbshot.c: the downscale and the RLE of the framebuffer picture. A fake framebuffer is fed
 * through the row callback; a C decoder of the documented format checks what comes out. */
#include <string.h>
#include "dbg_test.h"
#include "dbg/dbg_fbshot.h"

struct fake {
    u32 w, h;
    const u32 *px;
    int fault_y; /* a row read at this y fails, -1 for none */
};

static int fake_row(void *ctx, u32 y, u32 x0, u32 step, u32 n, u32 *dst)
{
    const struct fake *f = ctx;

    if ((int)y == f->fault_y)
        return -1;
    for (u32 i = 0; i < n; i++)
        dst[i] = f->px[y * f->w + x0 + i * step];
    return 0;
}

/* The documented format, decoded. The pixel count, or -1 for a record that runs past the end. */
static int decode(const u8 *p, u32 n, u16 *px, u32 max)
{
    u32 o = 0;

    while (n) {
        u32 c = *p++, count;

        n--;
        if (c < 0x80) {
            count = c + 1;
            if (n < 2 * count || o + count > max)
                return -1;
            for (u32 i = 0; i < count; i++)
                px[o++] = p[2 * i] | p[2 * i + 1] << 8;
            p += 2 * count;
            n -= 2 * count;
        } else {
            count = c - 0x80 + 2;
            if (n < 2 || o + count > max)
                return -1;
            for (u32 i = 0; i < count; i++)
                px[o++] = p[0] | p[1] << 8;
            p += 2;
            n -= 2;
        }
    }
    return o;
}

static u8 buf[0x20000];
static u16 pix[0x8000];
static u32 src[0x20000];

static int encode(struct fake *f, bool d30, u32 scale, u8 *out, u32 cap, struct fbshot_out *res)
{
    struct fbshot_src s = {fake_row, f, f->w, f->h, d30};

    return fbshot_encode(&s, scale, out, cap, res);
}

static void fill(u32 w, u32 h, u32 v)
{
    for (u32 i = 0; i < w * h; i++)
        src[i] = v;
}

TEST(fbshot_x8r8g8b8_to_rgb565) {
    struct fake f = {8, 8, src, -1};
    struct fbshot_out res;

    fill(8, 8, 0x00ff8040);
    CHECK_EQ(encode(&f, false, 2, buf, sizeof buf, &res), FBSHOT_OK);
    CHECK_EQ(decode(buf, res.bytes, pix, 16), 16);
    CHECK_EQ(pix[0], 0xfc08); /* r 0xff>>3 = 31, g 0x80>>2 = 32, b 0x40>>3 = 8 */
    CHECK_EQ(pix[15], 0xfc08);
}

TEST(fbshot_x2r10g10b10_to_rgb565) {
    struct fake f = {8, 8, src, -1};
    struct fbshot_out res;

    fill(8, 8, 0x3ff80100); /* r 0x3ff, g 0x200, b 0x100: the same colour as above */
    CHECK_EQ(encode(&f, true, 2, buf, sizeof buf, &res), FBSHOT_OK);
    CHECK_EQ(decode(buf, res.bytes, pix, 16), 16);
    CHECK_EQ(pix[0], 0xfc08);
}

TEST(fbshot_flat_image_is_a_few_runs) {
    struct fake f = {600, 120, src, -1};
    struct fbshot_out res;

    fill(600, 120, 0x00123456);
    CHECK_EQ(encode(&f, false, 6, buf, sizeof buf, &res), FBSHOT_OK);
    CHECK_EQ(res.w, 100);
    CHECK_EQ(res.h, 20);
    CHECK_EQ(res.bytes, 3 * 16); /* 2000 equal pixels: 15 runs of 129 and one of 65 */
    CHECK_EQ(buf[0], 0xff);
}

TEST(fbshot_gradient_roundtrips_exactly) {
    struct fake f = {64, 48, src, -1};
    struct fbshot_out res;
    u16 want[32 * 24];

    for (u32 y = 0; y < 48; y++)
        for (u32 x = 0; x < 64; x++)
            src[y * 64 + x] = (x * 4 & 0xff) << 16 | (y * 5 & 0xff) << 8 | ((x ^ y) * 3 & 0xff);
    for (u32 y = 0; y < 24; y++) /* flat ends of the rows: a run that spans the row end, between literals */
        for (u32 x = 0; x < 32; x++)
            if (x < 4 || x >= 28)
                src[(y * 2 + 1) * 64 + x * 2 + 1] = 0x00808080;
    CHECK_EQ(encode(&f, false, 2, buf, sizeof buf, &res), FBSHOT_OK);
    for (u32 y = 0; y < 24; y++) {
        for (u32 x = 0; x < 32; x++) {
            u32 p = src[(y * 2 + 1) * 64 + x * 2 + 1];

            want[y * 32 + x] = (p >> 19 & 0x1f) << 11 | (p >> 10 & 0x3f) << 5 | (p >> 3 & 0x1f);
        }
    }
    CHECK_EQ(decode(buf, res.bytes, pix, 32 * 24), 32 * 24);
    CHECK_MEM(pix, want, sizeof want);
}

TEST(fbshot_samples_the_middle_of_each_block) {
    struct fake f = {7, 9, src, -1};
    struct fbshot_out res;

    fill(7, 9, 0);
    src[3 * 7 + 3] = 0x00ffffff; /* x 3, y 3 is the middle of block (1, 1) at scale 2 */
    CHECK_EQ(encode(&f, false, 2, buf, sizeof buf, &res), FBSHOT_OK);
    CHECK_EQ(res.w, 3); /* 7 / 2 */
    CHECK_EQ(res.h, 4); /* 9 / 2 */
    CHECK_EQ(decode(buf, res.bytes, pix, 12), 12);
    CHECK_EQ(pix[1 * 3 + 1], 0xffff);
    CHECK_EQ(pix[0], 0);
    CHECK_EQ(pix[1 * 3 + 2], 0);
}

TEST(fbshot_output_too_big_refused) {
    struct fake f = {64, 48, src, -1};
    struct fbshot_out res;
    u8 guarded[64 + 8];

    for (u32 i = 0; i < 64 * 48; i++)
        src[i] = i * 2654435761u; /* no two neighbours equal */
    memset(guarded, 0x5a, sizeof guarded);
    CHECK_EQ(encode(&f, false, 2, guarded, 64, &res), FBSHOT_ERR_SIZE);
    CHECK_EQ(res.w, 32);
    CHECK_EQ(res.h, 24);
    for (u32 i = 64; i < sizeof guarded; i++)
        CHECK_EQ(guarded[i], 0x5a);
}

TEST(fbshot_scale_out_of_range_refused) {
    struct fake f = {64, 48, src, -1};
    struct fbshot_out res;

    CHECK_EQ(encode(&f, false, 1, buf, sizeof buf, &res), FBSHOT_ERR_GEOM);
    CHECK_EQ(encode(&f, false, 17, buf, sizeof buf, &res), FBSHOT_ERR_GEOM);
}

TEST(fbshot_read_fault_stops_the_encoder) {
    struct fake f = {64, 48, src, 11}; /* the block row 5 samples y = 11 at scale 2 */
    struct fbshot_out res;

    fill(64, 48, 0);
    CHECK_EQ(encode(&f, false, 2, buf, sizeof buf, &res), FBSHOT_ERR_READ);
}
