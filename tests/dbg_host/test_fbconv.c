// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dbg_fbconv.c: the x8r8g8b8 shadow converted into the x2r10g10b10 scanout, a slice of rows at a time.
 * The buffers are host arrays addressed by their own pointers, as the converter reads them directly. */
#include "dbg_test.h"
#include "fake_mem.h"
#include "dbg/dbg_fbconv.h"

#define PAD 0xdeadbeefu
#define W 5
#define H 40
#define SRC_STRIDE (W * 4)
#define DST_STRIDE 32 /* 8 words a row: 3 of padding */
#define PERIOD 33000

static u32 src[W * H], dst[DST_STRIDE / 4 * H];

static void frame_setup(struct fbconv *c)
{
    for (u32 i = 0; i < W * H; i++)
        src[i] = i * 0x01020304u + 1;
    for (u32 i = 0; i < DST_STRIDE / 4 * H; i++)
        dst[i] = PAD;
    fbconv_start(c, (u64)(uintptr_t)src, SRC_STRIDE, (u64)(uintptr_t)dst, DST_STRIDE, W, H);
}

TEST(fbconv_px_vectors)
{
    CHECK_EQ(fbconv_px(0x00000000), 0x00000000);
    CHECK_EQ(fbconv_px(0x00ffffff), 0x3fffffff);
    CHECK_EQ(fbconv_px(0x00ff0000), 0x3ff00000);
    CHECK_EQ(fbconv_px(0x0000ff00), 0x000ffc00);
    CHECK_EQ(fbconv_px(0x000000ff), 0x000003ff);
    CHECK_EQ(fbconv_px(0x00808080), 0x20280a02);
    CHECK_EQ(fbconv_px(0xff000000), 0x00000000); /* the X byte never reaches bits 31:30 */
}

TEST(fbconv_row_converts_n_and_stops)
{
    u32 s[3] = {0x00ff0000, 0x0000ff00, 0x000000ff};
    u32 d[4] = {PAD, PAD, PAD, PAD};

    fbconv_row(d, s, 3);
    CHECK_EQ(d[0], 0x3ff00000);
    CHECK_EQ(d[1], 0x000ffc00);
    CHECK_EQ(d[2], 0x000003ff);
    CHECK_EQ(d[3], PAD);
}

TEST(fbconv_step_slices_a_frame)
{
    struct fbconv c;
    u64 ticks = 0;

    frame_setup(&c);
    CHECK(!fbconv_step(&c, 0, 16, PERIOD, &ticks));
    CHECK_EQ(c.row, 16);
    CHECK(!fbconv_step(&c, 0, 16, PERIOD, &ticks));
    CHECK_EQ(c.row, 32);
    CHECK(fbconv_step(&c, 500, 16, PERIOD, &ticks));
    CHECK_EQ(ticks, 500);
    for (u32 y = 0; y < H; y++) {
        for (u32 x = 0; x < W; x++)
            CHECK_EQ(dst[y * DST_STRIDE / 4 + x], fbconv_px(src[y * W + x]));
        for (u32 x = W; x < DST_STRIDE / 4; x++)
            CHECK_EQ(dst[y * DST_STRIDE / 4 + x], PAD);
    }
}

TEST(fbconv_step_cleans_the_rows_it_reads)
{
    struct fbconv c;
    u64 ticks;

    frame_setup(&c);
    fake_mem_civac_clear();
    fbconv_step(&c, 0, 16, PERIOD, &ticks);
    CHECK(fake_mem_civac_covers(src, 16 * SRC_STRIDE));
    fake_mem_civac_clear();
    fbconv_step(&c, 0, 16, PERIOD, &ticks);
    CHECK(fake_mem_civac_covers(src + 16 * W, 16 * SRC_STRIDE));
    fake_mem_civac_clear();
    fbconv_step(&c, 0, 16, PERIOD, &ticks);
    CHECK(fake_mem_civac_covers(src + 32 * W, 8 * SRC_STRIDE)); /* the 8-row tail */
}

TEST(fbconv_step_waits_for_the_period)
{
    struct fbconv c;
    u64 ticks;
    u32 first;

    frame_setup(&c);
    fbconv_step(&c, 0, 16, PERIOD, &ticks);
    fbconv_step(&c, 0, 16, PERIOD, &ticks);
    CHECK(fbconv_step(&c, 500, 16, PERIOD, &ticks));
    first = dst[0];
    src[0] = 0x00ff0000; /* row 0, which the next frame converts first */
    CHECK(!fbconv_step(&c, PERIOD - 1, 16, PERIOD, &ticks));
    CHECK_EQ(c.row, 0);
    CHECK_EQ(dst[0], first);
    CHECK(!fbconv_step(&c, PERIOD, 16, PERIOD, &ticks));
    CHECK_EQ(c.row, 16);
    CHECK_EQ(dst[0], 0x3ff00000);
}
