// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* early_logo_core.c: pixel packing, geometry validation, centring and the render loops (clear + logo), against the fb.c rules. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dbg_test.h"
#include "early_logo.h"

#define PHYS 0x800000000ull
#define MEM  0x400000000ull

static struct boot_video good(void)
{
    struct boot_video v = {.base = PHYS + 0x100000000ull, .stride = 13824, .width = 3456, .height = 2234, .depth = 30 | EARLY_LOGO_RETINA};
    return v;
}

TEST(pack_30_and_32_bit_match_fb_c)
{
    CHECK_EQ(early_logo_pack(30, 255, 255, 255), (255u << 2) | (255u << 12) | (255u << 22));
    CHECK_EQ(early_logo_pack(30 | EARLY_LOGO_RETINA, 1, 2, 3), (3u << 2) | (2u << 12) | (1u << 22));
    CHECK_EQ(early_logo_pack(32, 1, 2, 3), 0x010203u);
    CHECK_EQ(early_logo_pack(32, 0, 0, 0), 0u);
    CHECK_EQ(early_logo_pack(30, 0, 0, 0), 0u);
}

TEST(centring_wide_logo)
{
    u32 x, y;
    CHECK(early_logo_place(3456, 2234, 640, 212, &x, &y));
    CHECK_EQ(x, 1408);
    CHECK_EQ(y, 1011);
    CHECK(early_logo_place(1000, 600, 320, 106, &x, &y));
    CHECK_EQ(x, 340);
    CHECK_EQ(y, 247);
    CHECK(early_logo_place(640, 212, 640, 212, &x, &y) && x == 0 && y == 0);
    CHECK(!early_logo_place(639, 600, 640, 212, &x, &y));
    CHECK(!early_logo_place(1000, 211, 640, 212, &x, &y));
}

TEST(variant_pick)
{
    u32 w, h;
    CHECK_EQ(early_logo_pick(3456, 2234, 30 | EARLY_LOGO_RETINA, &w, &h), 0);
    CHECK(w == 640 && h == 212);
    CHECK_EQ(early_logo_pick(3456, 2234, 30, &w, &h), 1); /* no retina flag starts at the small lockup */
    CHECK(w == 320 && h == 106);
    CHECK_EQ(early_logo_pick(800, 600, 30 | EARLY_LOGO_RETINA, &w, &h), 1); /* 640 > 3/4 of 800 */
    CHECK_EQ(early_logo_pick(1920, 1080, 32 | EARLY_LOGO_RETINA, &w, &h), 0);
    CHECK_EQ(early_logo_pick(400, 400, 30, &w, &h), 2);   /* lockup 320 > 300: paw mark */
    CHECK(w == 128 && h == 128);
    CHECK_EQ(early_logo_pick(160, 160, 30, &w, &h), EARLY_LOGO_NONE);
    CHECK(w == 0 && h == 0);
    CHECK_EQ(early_logo_pick(3456, 100, 30 | EARLY_LOGO_RETINA, &w, &h), EARLY_LOGO_NONE);
    /* whatever is picked always fits and is placeable */
    for (u32 sw = 0; sw < 4000; sw += 37)
        for (u32 sh = 0; sh < 2400; sh += 53) {
            u32 i = early_logo_pick(sw, sh, 30 | EARLY_LOGO_RETINA, &w, &h), x, y;
            if (i != EARLY_LOGO_NONE) {
                CHECK(early_logo_place(sw, sh, w, h, &x, &y));
                CHECK(x + w <= sw && y + h <= sh);
            }
        }
}

TEST(geometry_validation)
{
    struct boot_video v = good();
    CHECK(early_logo_geom_ok(&v, PHYS, MEM));
    v = good(); v.base = 0;                      CHECK(!early_logo_geom_ok(&v, PHYS, MEM));
    v = good(); v.base += 0x10;                  CHECK(!early_logo_geom_ok(&v, PHYS, MEM));
    v = good(); v.width = 0;                     CHECK(!early_logo_geom_ok(&v, PHYS, MEM));
    v = good(); v.height = 0;                    CHECK(!early_logo_geom_ok(&v, PHYS, MEM));
    v = good(); v.width = 9000;                  CHECK(!early_logo_geom_ok(&v, PHYS, MEM));
    v = good(); v.height = 100000;               CHECK(!early_logo_geom_ok(&v, PHYS, MEM));
    v = good(); v.stride = 3456 * 4 - 8;         CHECK(!early_logo_geom_ok(&v, PHYS, MEM));
    v = good(); v.stride = 13825;                CHECK(!early_logo_geom_ok(&v, PHYS, MEM));
    v = good(); v.base = PHYS - 0x4000;          CHECK(!early_logo_geom_ok(&v, PHYS, MEM));
    v = good(); v.base = PHYS + MEM + 0x1000000; CHECK(early_logo_geom_ok(&v, PHYS, MEM)); /* above the top of normal RAM, as on the M5 */
    v = good(); v.base = PHYS + (1ull << 38);  CHECK(!early_logo_geom_ok(&v, PHYS, MEM));
    v = good(); v.depth = 16;                    CHECK(!early_logo_geom_ok(&v, PHYS, MEM));
    v = good(); v.depth = 32;                    CHECK(early_logo_geom_ok(&v, PHYS, MEM));
    v = good(); v.stride = ~0ull;                CHECK(!early_logo_geom_ok(&v, PHYS, MEM));
}

TEST(render_clears_visible_only_and_draws_logo)
{
    enum { W = 37, H = 20, STRIDE = 160, LW = 10, LH = 6 };
    u32 *fb = aligned_alloc(16, STRIDE * H);
    u8 logo[LW * LH * 4];
    for (u32 i = 0; i < STRIDE / 4 * H; i++)
        fb[i] = 0x12345678;
    for (u32 i = 0; i < LW * LH; i++) {
        logo[i * 4] = (u8)i; logo[i * 4 + 1] = (u8)(i + 1); logo[i * 4 + 2] = (u8)(i + 2); logo[i * 4 + 3] = 0xff;
    }
    for (u32 d = 30; d <= 32; d += 2) {
        u32 x = 11, y = 6;
        early_logo_render(fb, STRIDE, W, H, d, logo, LW, LH, x, y);
        for (u32 r = 0; r < H; r++) {
            for (u32 c = 0; c < STRIDE / 4; c++) {
                u32 got = fb[r * (STRIDE / 4) + c], want;
                if (c >= W)
                    want = 0x12345678;
                else if (r >= y && r < y + LH && c >= x && c < x + LW) {
                    u32 i = (r - y) * LW + (c - x);
                    want = early_logo_pack(d, (u8)i, (u8)(i + 1), (u8)(i + 2));
                } else
                    want = 0;
                CHECK_EQ(got, want);
            }
        }
        for (u32 i = 0; i < STRIDE / 4 * H; i++)
            fb[i] = 0x12345678;
    }
    free(fb);
}

TEST(render_without_logo_only_clears)
{
    u32 fb[8 * 4];
    for (u32 i = 0; i < 32; i++)
        fb[i] = 0xffffffff;
    early_logo_render(fb, 32, 5, 4, 30, 0, 0, 0, 0, 0);
    for (u32 r = 0; r < 4; r++)
        for (u32 c = 0; c < 8; c++)
            CHECK_EQ(fb[r * 8 + c], c < 5 ? 0u : 0xffffffffu);
}

TEST(render_skips_logo_that_leaves_the_screen)
{
    enum { W = 20, H = 10, STRIDE = 96 };
    static u32 fb[STRIDE / 4 * H];
    static u8 logo[12 * 4 * 4];
    memset(logo, 0xff, sizeof(logo));
    for (u32 i = 0; i < STRIDE / 4 * H; i++)
        fb[i] = 0x12345678;
    early_logo_render(fb, STRIDE, W, H, 32, logo, 12, 4, 10, 2); /* x + lw = 22 > 20 */
    for (u32 r = 0; r < H; r++)
        for (u32 c = 0; c < STRIDE / 4; c++)
            CHECK_EQ(fb[r * (STRIDE / 4) + c], c < W ? 0u : 0x12345678u);
    early_logo_render(fb, STRIDE, W, H, 32, logo, 12, 4, 4, 7); /* y + lh = 11 > 10 */
    CHECK_EQ(fb[8 * (STRIDE / 4) + 5], 0u);
    early_logo_render(fb, STRIDE, W, H, 32, logo, 12, 4, 8, 6); /* exactly fits */
    CHECK_EQ(fb[9 * (STRIDE / 4) + 19], 0xffffffu);
}

TEST(shipped_rasters_have_the_declared_size)
{
    struct { const char *f; size_t n; } r[] = {
        {"../../openboot/data/bootlogo_lockup_640.bin", 640 * 212 * 4},
        {"../../openboot/data/bootlogo_lockup_320.bin", 320 * 106 * 4},
        {"../../openboot/data/bootlogo_128.bin", 128 * 128 * 4},
    };
    for (unsigned i = 0; i < 3; i++) {
        FILE *fp = fopen(r[i].f, "rb");
        CHECK(fp);
        fseek(fp, 0, SEEK_END);
        CHECK_EQ((size_t)ftell(fp), r[i].n);
        fclose(fp);
    }
}
