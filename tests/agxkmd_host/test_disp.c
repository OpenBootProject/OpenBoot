// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DISPLAY.md stage 2A, the pure part (core/agx_disp.c): panel timing, the EDID (byte-identical to openboot/src/edid.c, the GOP's), the scan-out plan and copy of a primary
 * (linear rows, R/B swizzle, compressed decode through core/agx_fbc.c), and the simulated scan line. */
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agx_disp.h"
#include "../../openboot/src/edid.h"

TEST(disp_timing_of_the_post_mode)
{
    struct agx_disp_timing t;

    CHECK_EQ(agx_disp_timing(&t, 3456, 2234, 60), AGX_OK);
    CHECK_EQ(t.htotal, 3616);
    CHECK_EQ(t.vtotal, 2375);
    CHECK_EQ(t.pixel_hz, 515280000ull); /* the DTD clock of the GOP's EDID (51528 x 10 kHz) */
    CHECK_EQ(t.hsync_hz, 142500);
    CHECK_EQ(t.period_us, 16667);
    CHECK_EQ(agx_disp_timing(&t, 0, 2234, 60), AGX_EINVAL);
    CHECK_EQ(agx_disp_timing(&t, 4096, 2234, 60), AGX_EINVAL);
    CHECK_EQ(agx_disp_timing(&t, 3456, 2234, 0), AGX_EINVAL);
    CHECK_EQ(agx_disp_timing(NULL, 3456, 2234, 60), AGX_EINVAL);
}

TEST(disp_edid_is_the_gop_edid)
{
    static const uint32_t g[][3] = {{3456, 2234, 254600}, {3024, 1964, 254600}, {1920, 1080, 96000}, {640, 480, 72000}, {4095, 4095, 600000}};
    uint8_t a[AGX_EDID_BYTES], b[EDID_SIZE];
    unsigned i, sum, k;

    for (i = 0; i < sizeof g / sizeof g[0]; i++) {
        memset(a, 0xa5, sizeof a);
        memset(b, 0x5a, sizeof b);
        CHECK_EQ(agx_edid_build(a, g[i][0], g[i][1], g[i][2]), edid_build(b, g[i][0], g[i][1], g[i][2]));
        if (edid_build(b, g[i][0], g[i][1], g[i][2]))
            CHECK_MEM(a, b, sizeof a);
    }
    CHECK(agx_edid_build(a, 3456, 2234, AGX_DISP_PPI_MILLI));
    for (sum = 0, k = 0; k < AGX_EDID_BYTES; k++)
        sum += a[k];
    CHECK_EQ(sum & 0xff, 0);
    CHECK_EQ(a[54] | (a[55] << 8), 51528); /* pixel clock, 10 kHz */
    CHECK_EQ(a[66], 345 & 0xff);             /* 345 x 223 mm */
    CHECK_EQ(a[67], 223);
    /* refusals leave the buffer alone and agree with the GOP builder */
    memset(a, 0x11, sizeof a);
    CHECK(!agx_edid_build(a, 0, 2234, AGX_DISP_PPI_MILLI));
    CHECK(!agx_edid_build(a, 3456, 2234, 0));
    CHECK(!agx_edid_build(a, 5000, 2234, AGX_DISP_PPI_MILLI));
    CHECK(!agx_edid_build(a, 4000, 4000, 1000)); /* > 4095 mm */
    CHECK_EQ(a[0], 0x11);
    CHECK_EQ(a[127], 0x11);
}

static struct agx_m2_alloc target(uint32_t w, uint32_t h, uint32_t fmt, uint32_t layout, uint32_t pitch)
{
    struct agx_m2_alloc d;

    memset(&d, 0, sizeof d);
    d.kind = AGX_ALLOC_KIND_TARGET;
    d.width = w;
    d.height = h;
    d.format = fmt;
    d.layout = layout;
    d.pitch_bytes = pitch;
    d.size_bytes = (uint64_t)(pitch ? pitch : w * 4) * h;
    return d;
}

static void pattern(uint8_t *b, size_t n, uint32_t seed)
{
    uint32_t x = seed;

    while (n--) {
        x = x * 1664525u + 1013904223u;
        *b++ = (uint8_t)(x >> 24);
    }
}

TEST(disp_plan_refusals)
{
    struct agx_disp_plan p;
    struct agx_m2_alloc d = target(64, 32, AGX_FMT_BGRA8_UNORM, AGX_LAYOUT_LINEAR, 0);
    const char *why = NULL;

    CHECK_EQ(agx_disp_plan_make(&p, &d, d.size_bytes, 3456, 2234, &why), AGX_OK);
    CHECK_EQ(p.how, AGX_DISP_COPY_ROWS);
    CHECK_EQ(p.src_pitch, 256);
    CHECK_EQ(p.span, 64 * 32 * 4);
    CHECK_EQ(agx_disp_plan_make(&p, &d, d.size_bytes - 1, 3456, 2234, &why), AGX_EINVAL);
    CHECK(why && why[0]);
    d.kind = AGX_ALLOC_KIND_BUFFER;
    CHECK_EQ(agx_disp_plan_make(&p, &d, 1u << 20, 3456, 2234, &why), AGX_EINVAL);
    d = target(64, 32, AGX_FMT_RGBA16_FLOAT, AGX_LAYOUT_LINEAR, 0);
    CHECK_EQ(agx_disp_plan_make(&p, &d, 1u << 20, 3456, 2234, &why), AGX_EINVAL);
    d = target(64, 32, AGX_FMT_RGBA8_SNORM, AGX_LAYOUT_LINEAR, 0);
    CHECK_EQ(agx_disp_plan_make(&p, &d, 1u << 20, 3456, 2234, &why), AGX_EINVAL);
    d = target(64, 32, AGX_FMT_BGRA8_UNORM, AGX_LAYOUT_LINEAR, 200); /* pitch below a row */
    CHECK_EQ(agx_disp_plan_make(&p, &d, 1u << 20, 3456, 2234, &why), AGX_EINVAL);
    d = target(64, 32, AGX_FMT_BGRA8_UNORM, 7, 0);
    CHECK_EQ(agx_disp_plan_make(&p, &d, 1u << 20, 3456, 2234, &why), AGX_EINVAL);
    d = target(64, 32, AGX_FMT_BGRA8_UNORM, AGX_LAYOUT_LINEAR, 0);
    CHECK_EQ(agx_disp_plan_make(&p, &d, 1u << 20, 0, 2234, &why), AGX_EINVAL);
    CHECK_EQ(agx_disp_plan_make(&p, NULL, 1u << 20, 3456, 2234, &why), AGX_EINVAL);
}

TEST(disp_rows_copy_and_crop)
{
    enum { W = 40, H = 20, SP = 192, MW = 32, MH = 16, DP = 160 };
    static uint8_t src[SP * H], dst[DP * MH + 64];
    struct agx_m2_alloc d = target(W, H, AGX_FMT_BGRX8_UNORM, AGX_LAYOUT_LINEAR, SP);
    struct agx_disp_plan p;
    uint32_t y;

    pattern(src, sizeof src, 7);
    memset(dst, 0xee, sizeof dst);
    CHECK_EQ(agx_disp_plan_make(&p, &d, sizeof src, MW, MH, NULL), AGX_OK);
    CHECK_EQ(p.cw, MW);
    CHECK_EQ(p.ch, MH);
    CHECK_EQ(agx_disp_scanout(&p, src, sizeof src, dst, DP, NULL, 0, NULL), AGX_OK);
    for (y = 0; y < MH; y++) {
        CHECK_MEM(dst + y * DP, src + y * SP, MW * 4);
        CHECK_EQ(dst[y * DP + MW * 4], 0xee); /* the pitch tail is not written */
    }
    CHECK_EQ(dst[DP * MH], 0xee);
}

TEST(disp_rgba_is_swizzled_to_bgrx)
{
    static uint8_t src[8 * 4 * 4], dst[8 * 4 * 4];
    struct agx_m2_alloc d = target(8, 4, AGX_FMT_RGBA8_UNORM, AGX_LAYOUT_LINEAR, 0);
    struct agx_disp_plan p;
    unsigned i;

    pattern(src, sizeof src, 3);
    CHECK_EQ(agx_disp_plan_make(&p, &d, sizeof src, 3456, 2234, NULL), AGX_OK);
    CHECK(p.swiz_rb);
    CHECK_EQ(agx_disp_scanout(&p, src, sizeof src, dst, 32, NULL, 0, NULL), AGX_OK);
    for (i = 0; i < 32; i++) {
        CHECK_EQ(dst[i * 4 + 0], src[i * 4 + 2]);
        CHECK_EQ(dst[i * 4 + 1], src[i * 4 + 1]);
        CHECK_EQ(dst[i * 4 + 2], src[i * 4 + 0]);
        CHECK_EQ(dst[i * 4 + 3], src[i * 4 + 3]);
    }
}

/* a compressed target from the codec's own encoder decodes back into the scan-out buffer exactly (BGRA8 as stored, RGBA8 swizzled) */
static void decode_case(uint32_t w, uint32_t h, uint32_t agxfmt, unsigned fbcfmt, int solid)
{
    struct agx_fbc_surf s;
    struct agx_disp_plan p;
    struct agx_m2_alloc d;
    uint8_t *img, *alloc, *dst, *stg;
    uint64_t abytes;
    uint32_t x, y;
    struct agx_fbc_stats st;

    CHECK_EQ(agx_fbc_layout(&s, w, h, fbcfmt, 1, 1), AGX_OK);
    abytes = (uint64_t)s.data_bytes + s.tag_bytes;
    img = malloc((size_t)w * h * 4);
    alloc = calloc(1, (size_t)abytes);
    dst = malloc((size_t)w * h * 4);
    stg = malloc((size_t)w * h * 4);
    pattern(img, (size_t)w * h * 4, w ^ h);
    if (solid)
        for (x = 0; x < w * h; x++)
            memcpy(img + x * 4, "\x10\x20\x30\xff", 4);
    CHECK_EQ(agx_fbc_encode(&s, img, (size_t)w * h * 4, 1, alloc, s.data_bytes, alloc + s.data_bytes, s.tag_bytes), AGX_OK);
    d = target(w, h, agxfmt, AGX_LAYOUT_COMPRESSED, 0);
    CHECK_EQ(agx_disp_plan_make(&p, &d, abytes, w, h, NULL), AGX_OK);
    CHECK_EQ(p.how, AGX_DISP_COPY_DECODE);
    CHECK_EQ(p.staging, (uint64_t)w * h * 4);
    memset(dst, 0, (size_t)w * h * 4);
    CHECK_EQ(agx_disp_scanout(&p, alloc, abytes, dst, w * 4, stg, p.staging - 1, NULL), AGX_EINVAL); /* short staging: nothing written */
    CHECK_EQ(dst[0] | dst[w * h * 4 - 1], 0);
    CHECK_EQ(agx_disp_scanout(&p, alloc, abytes, dst, w * 4, stg, p.staging, &st), AGX_OK);
    CHECK_EQ(st.unknown, 0);
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            const uint8_t *a = img + ((size_t)y * w + x) * 4, *b = dst + ((size_t)y * w + x) * 4;

            if (p.swiz_rb)
                CHECK(a[0] == b[2] && a[1] == b[1] && a[2] == b[0] && a[3] == b[3]);
            else
                CHECK(memcmp(a, b, 4) == 0);
        }
    free(img);
    free(alloc);
    free(dst);
    free(stg);
}

TEST(disp_compressed_target_decodes_into_the_scanout_buffer)
{
    decode_case(64, 64, AGX_FMT_BGRA8_UNORM, AGX_FBC_BGRA8, 0);
    decode_case(64, 64, AGX_FMT_RGBA8_UNORM, AGX_FBC_RGBA8, 0);
    decode_case(100, 37, AGX_FMT_BGRA8_UNORM, AGX_FBC_BGRA8, 0);
    decode_case(256, 128, AGX_FMT_BGRA8_UNORM, AGX_FBC_BGRA8, 1);
}

/* KBLT: the present blt of a compressed source. The reference is the UMD's readback (agxumd_front.c run_readback: rt_layout = agx_fbc_layout with the agx_gen1_rt_compressed rule, then
 * agx_fbc_decode into a w x h x 4 image); the destination must hold exactly that image in the rectangles (R/B swapped when the formats differ) and every other byte untouched. */
static void blt_case(uint32_t w, uint32_t h, uint32_t sfmt, unsigned fbcfmt, uint32_t dfmt, uint32_t dw, uint32_t dh, const struct agx_fb_rect *rs, unsigned nr, int solid)
{
    struct agx_fbc_surf s;
    struct agx_disp_blt b;
    struct agx_m2_alloc sd, dd;
    uint8_t *img, *ref, *alloc, *dst, *band;
    uint64_t abytes;
    uint32_t dpitch = dw * 4u + 16u, x, y;
    int comp = w >= 16 && h >= 16;
    const char *why = NULL;
    struct agx_fbc_stats st;

    CHECK_EQ(agx_fbc_layout(&s, w, h, fbcfmt, 1, comp), AGX_OK);
    abytes = (uint64_t)s.data_bytes + s.tag_bytes;
    img = malloc((size_t)w * h * 4);
    ref = malloc((size_t)w * h * 4);
    alloc = calloc(1, (size_t)abytes);
    dst = malloc((size_t)dpitch * dh);
    pattern(img, (size_t)w * h * 4, w * 31u + h);
    if (solid)
        for (y = 0; y < h; y += 2)
            for (x = 0; x < w; x++)
                memcpy(img + ((size_t)y * w + x) * 4, "\x10\x20\x30\xff", 4);
    if (comp)
        CHECK_EQ(agx_fbc_encode(&s, img, (size_t)w * h * 4, 1, alloc, s.data_bytes, alloc + s.data_bytes, s.tag_bytes), AGX_OK);
    else
        CHECK_EQ(agx_fbc_encode_plain(&s, img, (size_t)w * h * 4, alloc, s.data_bytes), AGX_OK);
    CHECK_EQ(agx_fbc_decode(&s, alloc, s.data_bytes, alloc + s.data_bytes, s.tag_bytes, ref, (size_t)w * h * 4, NULL), AGX_OK);   /* the UMD readback */
    sd = target(w, h, sfmt, AGX_LAYOUT_COMPRESSED, 0);
    dd = target(dw, dh, dfmt, AGX_LAYOUT_LINEAR, dpitch);
    CHECK_EQ(agx_disp_blt_plan(&b, &sd, &dd, abytes, &why), AGX_OK);
    CHECK_EQ(b.span, abytes);
    CHECK_EQ(b.band_bytes, (uint64_t)w * 64u);
    band = malloc((size_t)b.band_bytes);
    memset(dst, 0x5A, (size_t)dpitch * dh);
    CHECK_EQ(agx_disp_blt_decode(&b, alloc, abytes - 1, dst, dpitch, rs, nr, band, b.band_bytes, NULL), AGX_EINVAL);   /* short source: nothing written */
    CHECK_EQ(agx_disp_blt_decode(&b, alloc, abytes, dst, dpitch, rs, nr, band, b.band_bytes - 1, NULL), AGX_EINVAL);   /* short band */
    CHECK_EQ(dst[0], 0x5A);
    CHECK_EQ(agx_disp_blt_decode(&b, alloc, abytes, dst, dpitch, rs, nr, band, b.band_bytes, &st), AGX_OK);
    CHECK_EQ(st.unknown, 0);
    for (y = 0; y < dh; y++)
        for (x = 0; x < dpitch / 4u; x++) {
            const uint8_t *g = dst + (size_t)y * dpitch + (size_t)x * 4u;
            int in = 0;

            for (unsigned i = 0; i < nr; i++)
                in |= (int32_t)x >= rs[i].left && (int32_t)x < rs[i].right && (int32_t)y >= rs[i].top && (int32_t)y < rs[i].bottom;
            if (in) {
                const uint8_t *a = ref + ((size_t)y * w + x) * 4;

                if (b.swiz_rb)
                    CHECK(a[0] == g[2] && a[1] == g[1] && a[2] == g[0] && a[3] == g[3]);
                else
                    CHECK(memcmp(a, g, 4) == 0);
            } else {
                CHECK(g[0] == 0x5A && g[1] == 0x5A && g[2] == 0x5A && g[3] == 0x5A);
            }
        }
    free(img);
    free(ref);
    free(alloc);
    free(dst);
    free(band);
}

TEST(disp_blt_compressed_equals_the_umd_readback)
{
    static const struct agx_fb_rect full64 = {0, 0, 64, 64};
    static const struct agx_fb_rect subs[] = {{3, 5, 40, 19}, {20, 17, 64, 64}, {0, 63, 64, 64}};
    static const struct agx_fb_rect full100 = {0, 0, 100, 37};
    static const struct agx_fb_rect inner = {17, 3, 88, 29};
    static const struct agx_fb_rect tiny = {0, 0, 8, 8};

    blt_case(64, 64, AGX_FMT_RGBA8_UNORM, AGX_FBC_RGBA8, AGX_FMT_RGBA8_UNORM, 64, 64, &full64, 1, 0);   /* the brief's 64x64 RGBA8 */
    blt_case(64, 64, AGX_FMT_RGBA8_UNORM, AGX_FBC_RGBA8, AGX_FMT_BGRA8_UNORM, 64, 64, &full64, 1, 1);   /* RGBA8 render target into a BGRA8 window surface: R/B swapped */
    blt_case(64, 64, AGX_FMT_BGRA8_UNORM, AGX_FBC_BGRA8, AGX_FMT_BGRX8_UNORM, 64, 64, subs, 3, 0);
    blt_case(100, 37, AGX_FMT_BGRA8_UNORM, AGX_FBC_BGRA8, AGX_FMT_BGRA8_UNORM, 120, 50, &full100, 1, 1);  /* partial tiles; destination larger */
    blt_case(100, 37, AGX_FMT_RGBA8_SRGB, AGX_FBC_SRGBA8, AGX_FMT_BGRA8_UNORM, 90, 30, &inner, 1, 0);    /* destination smaller than the source */
    blt_case(8, 8, AGX_FMT_BGRA8_UNORM, AGX_FBC_BGRA8, AGX_FMT_BGRA8_UNORM, 8, 8, &tiny, 1, 0);         /* under 16 px: plain twiddled, as the UMD stores it */
}

TEST(disp_blt_plan_refusals)
{
    struct agx_disp_blt b;
    struct agx_m2_alloc s = target(64, 64, AGX_FMT_BGRA8_UNORM, AGX_LAYOUT_COMPRESSED, 0), d = target(64, 64, AGX_FMT_BGRA8_UNORM, AGX_LAYOUT_LINEAR, 256);
    struct agx_m2_alloc t;
    const char *why = NULL;

    CHECK_EQ(agx_disp_blt_plan(&b, &s, &d, 1u << 20, &why), AGX_OK);
    CHECK_EQ(agx_disp_blt_plan(&b, &s, &d, 4096, &why), AGX_EINVAL);   /* smaller than its layout */
    CHECK(why != NULL && why[0] != 0);
    t = s;
    t.format = AGX_FMT_RGBA16_FLOAT;
    CHECK_EQ(agx_disp_blt_plan(&b, &t, &d, 1u << 20, &why), AGX_EINVAL);
    t = d;
    t.layout = AGX_LAYOUT_COMPRESSED;
    CHECK_EQ(agx_disp_blt_plan(&b, &s, &t, 1u << 20, &why), AGX_EINVAL);
    t = s;
    t.width = 16384;
    t.height = 16;
    CHECK_EQ(agx_disp_blt_plan(&b, &t, &d, 1u << 30, &why), AGX_OK);
    CHECK_EQ(b.band_bytes, (uint64_t)AGX_DISP_BLT_BAND_MAX);
    CHECK_EQ(agx_disp_blt_plan(NULL, &s, &d, 1u << 20, &why), AGX_EINVAL);
}

TEST(disp_scanout_checks_lengths_first)
{
    static uint8_t src[16 * 16 * 4], dst[16 * 16 * 4];
    struct agx_m2_alloc d = target(16, 16, AGX_FMT_BGRA8_UNORM, AGX_LAYOUT_LINEAR, 0);
    struct agx_disp_plan p;

    pattern(src, sizeof src, 9);
    memset(dst, 0x77, sizeof dst);
    CHECK_EQ(agx_disp_plan_make(&p, &d, sizeof src, 16, 16, NULL), AGX_OK);
    CHECK_EQ(agx_disp_scanout(&p, src, sizeof src - 1, dst, 64, NULL, 0, NULL), AGX_EINVAL);
    CHECK_EQ(agx_disp_scanout(&p, src, sizeof src, dst, 63, NULL, 0, NULL), AGX_EINVAL);
    CHECK_EQ(agx_disp_scanout(NULL, src, sizeof src, dst, 64, NULL, 0, NULL), AGX_EINVAL);
    CHECK_EQ(dst[0], 0x77);
    CHECK_EQ(dst[sizeof dst - 1], 0x77);
}

TEST(disp_scanline_runs_from_the_blank)
{
    struct agx_disp_timing t;
    uint32_t line = 99;
    _Bool vb = 0;

    CHECK_EQ(agx_disp_timing(&t, 3456, 2234, 60), AGX_OK);
    agx_disp_scanline(1000, 1000, &t, &line, &vb);
    CHECK_EQ(line, 2234);
    CHECK(vb);
    agx_disp_scanline(1000 + t.period_us / 2, 1000, &t, &line, &vb); /* half a frame later: inside the active area */
    CHECK(!vb);
    CHECK(line < 2234);
    agx_disp_scanline(1000 + t.period_us * 3, 1000, &t, &line, &vb); /* whole periods wrap */
    CHECK_EQ(line, 2234);
    agx_disp_scanline(500, 1000, &t, &line, &vb); /* clock before the vsync: treated as the vsync itself */
    CHECK_EQ(line, 2234);
    agx_disp_scanline(1000, 0, NULL, &line, &vb);
    CHECK_EQ(line, 0);
    CHECK(!vb);
}

TEST(disp_pace_default_clamp_and_rate_limit)
{
    struct agx_disp_pace p;

    agx_disp_pace_init(&p, 0, 60); /* DisplayCopyHz absent: 10 */
    CHECK_EQ(p.hz, 10);
    CHECK_EQ(p.period_us, 100000);
    agx_disp_pace_init(&p, 500, 60); /* above the refresh: the refresh */
    CHECK_EQ(p.hz, 60);
    agx_disp_pace_init(&p, 1, 0);
    CHECK_EQ(p.hz, 1);
    agx_disp_pace_init(&p, 10, 60);
    CHECK(agx_disp_pace_due(&p, 0));
    CHECK(!agx_disp_pace_done(&p, 1000, 6000)); /* a 5 ms copy: the next one a period after this start */
    CHECK(!agx_disp_pace_due(&p, 100999));
    CHECK(agx_disp_pace_due(&p, 101000));
    CHECK_EQ(p.slow, 0);
    CHECK_EQ(p.max_us, 5000);
}

TEST(disp_pace_watchdog_drops_to_10_hz_and_keeps_half_a_core)
{
    struct agx_disp_pace p;

    agx_disp_pace_init(&p, 60, 60);
    CHECK(!agx_disp_pace_done(&p, 0, 40000)); /* 40 ms at 60 Hz: idle as long as busy, so 80 ms */
    CHECK_EQ(p.hz, 60);
    CHECK_EQ(p.next_ok_us, 80000);
    CHECK(agx_disp_pace_done(&p, 100000, 230000)); /* 130 ms > 100 ms: down to 10 Hz */
    CHECK_EQ(p.hz, 10);
    CHECK_EQ(p.slow, 1);
    CHECK_EQ(p.next_ok_us, 360000); /* end + duration beats start + 100 ms */
    CHECK(!agx_disp_pace_done(&p, 400000, 550000)); /* slow again at 10 Hz: no further drop, still the 50 % budget */
    CHECK_EQ(p.hz, 10);
    CHECK_EQ(p.slow, 2);
    CHECK_EQ(p.next_ok_us, 700000);
    CHECK(!agx_disp_pace_done(&p, 800000, 790000)); /* a clock that runs backwards counts as 0 */
    CHECK_EQ(p.next_ok_us, 900000);
}

TEST(disp_bars_are_eight_bgrx_bars_and_refuse_short_buffers)
{
    enum { W = 37, H = 3, PITCH = W * 4 + 12 };
    static uint8_t fb[PITCH * H];
    const uint32_t *r1 = (const uint32_t *)(const void *)(fb + PITCH);

    memset(fb, 0x5a, sizeof fb);
    CHECK_EQ(agx_disp_bars(NULL, PITCH, W, H), AGX_EINVAL);
    CHECK_EQ(agx_disp_bars(fb, W * 4 - 1, W, H), AGX_EINVAL);
    CHECK_EQ(agx_disp_bars(fb, PITCH, 0, H), AGX_EINVAL);
    CHECK_EQ(fb[0], 0x5a); /* refused: nothing written */
    CHECK_EQ(agx_disp_bars(fb, PITCH, W, H), AGX_OK);
    CHECK_EQ(r1[0], 0xffffffffu);      /* white */
    CHECK_EQ(r1[4], 0xff00ffffu);      /* bar 1 (37 / 8 = 4 px wide): yellow */
    CHECK_EQ(r1[4 * 5], 0xffff0000u);  /* bar 5: red */
    CHECK_EQ(r1[4 * 6], 0xff0000ffu);  /* bar 6: blue */
    CHECK_EQ(r1[W - 1], 0xff000000u);  /* the last bar takes the remainder: black */
    CHECK_EQ(fb[W * 4], 0x5a);         /* the pitch padding is not written */
    CHECK_EQ(agx_disp_bar_pixel(0, 3), 0xffffffffu); /* narrower than 8: white */
}

TEST(disp_sample_reads_the_same_rows_of_source_and_copy)
{
    enum { W = 16, H = 9 };
    static uint8_t a[W * 4 * H], b[(W * 4 + 8) * H];
    struct agx_disp_sample sa, sb;

    memset(a, 0, sizeof a);
    agx_disp_sample(a, W * 4, W, H, &sa);
    CHECK_EQ(sa.n, W * AGX_DISP_SAMPLE_ROWS);
    CHECK_EQ(sa.nonzero, 0);
    CHECK_EQ(sa.sum, 0);
    a[0] = 0x10;                       /* row 0 is sampled */
    a[3] = 0xff;                       /* the X byte does not count */
    a[W * 4 * 1 + 4] = 0x20;           /* row 1 is not (rows 0, 2, 4, 6, 8 of 9) */
    a[W * 4 * (H - 1) + 6] = 0x01;     /* the last row is */
    agx_disp_sample(a, W * 4, W, H, &sa);
    CHECK_EQ(sa.nonzero, 2);
    CHECK_EQ(sa.sum, 0x10u + 0x010000u);
    for (unsigned y = 0; y < H; y++)
        memcpy(b + y * (W * 4 + 8), a + y * W * 4, W * 4);
    agx_disp_sample(b, W * 4 + 8, W, H, &sb);
    CHECK_EQ(sb.sum, sa.sum);
    CHECK_EQ(sb.nonzero, sa.nonzero);
    agx_disp_sample(a, W * 4 - 1, W, H, &sa);
    CHECK_EQ(sa.n, 0);
}

/* DISPLAY.md 8 (058): the DX11 slot of UserModeDriverName decides whether DWM can have a D3D11 device on the adapter (dwmcore fail-fast 0x889800b0 otherwise) */
static size_t disp_msz(uint16_t *out, size_t cap, const char *s, size_t bytes)
{
    size_t i;

    for (i = 0; i < bytes && i < cap; i++)
        out[i] = (uint16_t)(unsigned char)s[i];
    return i;
}

TEST(disp_umd_dx11_slot_decides_d3d11on12)
{
    static const char four[] = "C:\\d\\agxumd.dll\0C:\\d\\agxumd.dll\0C:\\d\\agxumd.dll\0C:\\d\\agxumd.dll\0";
    static const char lt[] = "<>\0<>\0<>\0C:\\d\\agxumd.dll\0";
    static const char empty3[] = "\0\0\0C:\\d\\agxumd.dll\0";
    static const char two[] = "a.dll\0b.dll\0";
    static const char ltx[] = "<>\0<>\0<>x\0C:\\d\\agxumd.dll\0";
    static const char noterm[] = "a\0b\0c.dll";
    uint16_t w[128];
    size_t n, off, len;

    n = disp_msz(w, 128, four, sizeof four);
    CHECK(!agx_disp_dx11_on12(w, n));
    agx_disp_msz_slot(w, n, AGX_UMD_SLOT_DX11, &off, &len);
    CHECK_EQ(len, 15);
    CHECK_EQ(off, 32);
    agx_disp_msz_slot(w, n, 3, &off, &len);
    CHECK_EQ(off, 48);
    CHECK_EQ(len, 15);
    n = disp_msz(w, 128, lt, sizeof lt);
    CHECK(agx_disp_dx11_on12(w, n));
    agx_disp_msz_slot(w, n, 3, &off, &len);
    CHECK_EQ(off, 9);
    CHECK_EQ(len, 15);
    n = disp_msz(w, 128, empty3, sizeof empty3);
    CHECK(agx_disp_dx11_on12(w, n));          /* an empty string keeps its position */
    agx_disp_msz_slot(w, n, 3, &off, &len);
    CHECK_EQ(off, 3);
    CHECK_EQ(len, 15);
    n = disp_msz(w, 128, two, sizeof two);
    CHECK(agx_disp_dx11_on12(w, n));          /* fewer strings: no DX11 name */
    n = disp_msz(w, 128, ltx, sizeof ltx);
    CHECK(!agx_disp_dx11_on12(w, n));         /* "<>x" is a name */
    n = disp_msz(w, 128, noterm, sizeof noterm - 1);
    CHECK(!agx_disp_dx11_on12(w, n));         /* no final terminator: the last string ends at n */
    agx_disp_msz_slot(w, n, 2, &off, &len);
    CHECK_EQ(off, 4);
    CHECK_EQ(len, 5);
    CHECK(agx_disp_dx11_on12(NULL, 0));
    CHECK(agx_disp_dx11_on12(w, 0));
}

/* D3D11-PATH.md "DWM": the DX10 slot must name a file for dxgi's ID3D10Device1 probe (DWM's FL ceiling); the DWM INF has "<>", agxumd, "<>", agxumd */
TEST(disp_umd_dx10_slot_decides_dwm_feature_levels)
{
    static const char dwm[] = "<>\0C:\\d\\agxumd.dll\0<>\0C:\\d\\agxumd.dll\0";
    static const char lt[] = "<>\0<>\0<>\0C:\\d\\agxumd.dll\0";
    static const char four[] = "a.dll\0a.dll\0a.dll\0a.dll\0";
    static const char empty1[] = "<>\0\0<>\0a.dll\0";
    static const char one[] = "a.dll\0";
    uint16_t w[128];
    size_t n;

    n = disp_msz(w, 128, dwm, sizeof dwm);
    CHECK(agx_disp_dwm_fl_probe(w, n));
    CHECK(agx_disp_dx11_on12(w, n));          /* and the DX11 slot still falls back */
    n = disp_msz(w, 128, lt, sizeof lt);
    CHECK(!agx_disp_dwm_fl_probe(w, n));      /* the 062 INF: the probe fails, DWM stops at FL 10_0 */
    n = disp_msz(w, 128, four, sizeof four);
    CHECK(agx_disp_dwm_fl_probe(w, n));
    CHECK(!agx_disp_dx11_on12(w, n));         /* the 4-slot INF: probe passes, but no D3D11On12 */
    n = disp_msz(w, 128, empty1, sizeof empty1);
    CHECK(!agx_disp_dwm_fl_probe(w, n));
    n = disp_msz(w, 128, one, sizeof one);
    CHECK(!agx_disp_dwm_fl_probe(w, n));      /* no DX10 string */
    CHECK(!agx_disp_dwm_fl_probe(NULL, 0));
}

TEST(disp_describe_target_carries_the_mode_refresh_for_set_display_mode)
{
    struct agx_m2_alloc d = {0};
    struct agx_disp_describe o;

    d.kind = 1; d.width = 3456; d.height = 2234; d.format = AGX_FMT_BGRA8_UNORM; d.flags = 0x40;
    memset(&o, 0xa5, sizeof o);
    agx_disp_describe_target(&o, &d, 1, 120);
    CHECK(o.width == 3456 && o.height == 2234 && o.fmt == AGX_D3DFMT_A8R8G8B8);
    CHECK(o.rr_num == 120 && o.rr_den == 1);        /* the research notes line 0x1bf7: never Denominator 0 on a display adapter */
    CHECK(o.ms_count == 0 && o.ms_quality == 0 && o.pdfa == 0);
    agx_disp_describe_target(&o, &d, 1, 60);
    CHECK(o.rr_num == 60 && o.rr_den == 1);         /* DisplayMode 1 keeps 60 Hz */
    d.format = AGX_FMT_BGRX8_UNORM;
    agx_disp_describe_target(&o, &d, 1, 120);
    CHECK(o.fmt == AGX_D3DFMT_X8R8G8B8);
    d.format = AGX_FMT_BGRA8_SRGB;
    agx_disp_describe_target(&o, &d, 1, 120);
    CHECK(o.fmt == AGX_D3DFMT_A8R8G8B8);
    d.format = AGX_FMT_RGBA8_UNORM;
    agx_disp_describe_target(&o, &d, 1, 120);
    CHECK(o.fmt == AGX_D3DFMT_A8B8G8R8);
    memset(&o, 0xa5, sizeof o);
    agx_disp_describe_target(&o, &d, 0, 120);       /* render-only: no mode, the old answer */
    CHECK(o.rr_num == 0 && o.rr_den == 0 && o.ms_count == 0 && o.pdfa == 0);
    agx_disp_describe_target(&o, &d, 1, 0);
    CHECK(o.rr_num == 0 && o.rr_den == 0);
}

/* 140b: dxgkrnl 28000 DXGCONTEXT::SubmitPresent's flip list for a GPU-VA context, byte for byte: entry 1 = {source, GPU VA, PhysicalAddress ~0 (dxgmms2), segment 0xffff}, entries 0 and 2
 * zero (DXGK_PRESENTALLOCATIONINFO, 0x20 a piece). Read with the legacy 0x18 stride (140), the destination's handle was the source's ~0 PhysicalAddress. */
TEST(disp_present_entry_reads_the_gpu_va_flip_list_dxgkrnl_builds)
{
    uint8_t list[0x60];
    uint64_t h = 0xffffb80ab7dc7d30ull, va = 0x1000220000ull, pa = ~0ull;
    uint16_t seg = 0xffff;
    struct agx_disp_present_ent e;

    memset(list, 0, sizeof list);
    memcpy(list + 0x20, &h, 8);
    memcpy(list + 0x28, &va, 8);
    memcpy(list + 0x30, &pa, 8);
    memcpy(list + 0x38, &seg, 2);
    agx_disp_present_entry(list, 1, AGX_PRESENT_INDEX_SOURCE, &e);
    CHECK(e.hdev == (const void *)(uintptr_t)h && e.va == va && e.seg == 0xffff && !e.pa_known);
    agx_disp_present_entry(list, 1, AGX_PRESENT_INDEX_DEST, &e);
    CHECK(e.hdev == NULL && e.pa == 0 && e.pa_known);
    agx_disp_present_entry(list, 0, AGX_PRESENT_INDEX_DEST, &e);   /* the 140 bug: the legacy stride on this list */
    CHECK(e.hdev == (const void *)(uintptr_t)~0ull);
    agx_disp_present_entry(NULL, 1, AGX_PRESENT_INDEX_SOURCE, &e);
    CHECK(e.hdev == NULL && e.pa == 0);
}

TEST(disp_present_entry_reads_the_legacy_cdd_list)
{
    uint8_t list[0x48];
    uint64_t hs = 0x1111, hd = 0x2222, ps = 0x1000220000ull, pd = 0x1002000000ull;
    uint32_t ws = 1u << 1, wd = (1u << 1) | 1u; /* SegmentId 1 (bits 1..5), the destination with WriteOperation */
    struct agx_disp_present_ent e;

    memset(list, 0, sizeof list);
    memcpy(list + 0x18, &hs, 8); memcpy(list + 0x20, &ws, 4); memcpy(list + 0x28, &ps, 8);
    memcpy(list + 0x30, &hd, 8); memcpy(list + 0x38, &wd, 4); memcpy(list + 0x40, &pd, 8);
    agx_disp_present_entry(list, 0, AGX_PRESENT_INDEX_SOURCE, &e);
    CHECK(e.hdev == (const void *)(uintptr_t)hs && e.seg == 1 && e.pa == ps && e.pa_known && e.va == 0);
    agx_disp_present_entry(list, 0, AGX_PRESENT_INDEX_DEST, &e);
    CHECK(e.hdev == (const void *)(uintptr_t)hd && e.seg == 1 && e.pa == pd);
}

TEST(disp_present_plan_supports_a_user_flip_and_refuses_what_lacks_a_description)
{
    const char *why;

    /* kmtflip's flip: list, source described as a 2-D target, no destination, no physical address */
    CHECK_EQ(agx_disp_present_plan(0, 1, 1, 1, 1, 0, 0, 1, &why), AGX_PRESENT_ACT_FLIP);
    CHECK(why == NULL);
    CHECK_EQ(agx_disp_present_plan(0, 1, 1, 0, 0, 0, 0, 1, &why), AGX_PRESENT_ACT_REFUSE);   /* no agx_alloc_priv: refused, never read */
    CHECK(why != NULL);
    CHECK_EQ(agx_disp_present_plan(0, 1, 1, 1, 0, 0, 0, 1, &why), AGX_PRESENT_ACT_REFUSE);   /* a buffer, not a target */
    CHECK_EQ(agx_disp_present_plan(0, 1, 0, 0, 0, 0, 0, 0, &why), AGX_PRESENT_ACT_REFUSE);   /* no list */
    /* the CDD's blts */
    CHECK_EQ(agx_disp_present_plan(1, 0, 1, 1, 1, 1, 1, 1, &why), AGX_PRESENT_ACT_BLT);
    CHECK_EQ(agx_disp_present_plan(1, 0, 1, 1, 1, 0, 1, 1, &why), AGX_PRESENT_ACT_SKIP);
    CHECK_EQ(agx_disp_present_plan(1, 0, 1, 1, 1, 1, 0, 1, &why), AGX_PRESENT_ACT_SKIP);     /* a GPU-VA list without physical addresses */
    CHECK_EQ(agx_disp_present_plan(1, 0, 0, 0, 0, 0, 0, 0, &why), AGX_PRESENT_ACT_SKIP);
    CHECK_EQ(agx_disp_present_plan(0, 0, 1, 1, 1, 1, 1, 1, &why), AGX_PRESENT_ACT_SKIP);     /* colour fill etc. */
    CHECK(why != NULL);
}

/* MPO3.md: the one-plane SetVidPnSourceAddressWithMultiPlaneOverlay3 */
static struct agx_mpo3_plane mpo3_plane(uint32_t layer, _Bool en, uintptr_t h, int64_t addr, uint64_t pid)
{
    struct agx_mpo3_plane q;

    memset(&q, 0, sizeof q);
    q.layer = layer;
    q.enabled = en;
    q.h = (const void *)h;
    q.seg = 1;
    q.addr = addr;
    q.pid = pid;
    q.in_flags = en ? 0x5u : 0u; /* Enabled | FlipOnNextVSync */
    return q;
}

TEST(disp_mpo3_plane0_flip_is_the_svsa_latch)
{
    const struct agx_mpo3_plane p0 = mpo3_plane(0, 1, 0x1000, 0x10000000, 77);
    const struct agx_mpo3_plane *pp[1] = {&p0};
    struct agx_mpo3_pick k;
    const char *why;

    CHECK_EQ(agx_disp_mpo3_pick(pp, 1, 1, &k, &why), AGX_OK);
    CHECK_EQ(k.kind, AGX_MPO3_FLIP);
    /* the same three values a SetVidPnSourceAddress(hAllocation, PrimarySegment, PrimaryAddress) of that primary latches */
    CHECK(k.h == (const void *)0x1000);
    CHECK_EQ(k.seg, 1u);
    CHECK_EQ(k.addr, 0x10000000);
    CHECK_EQ(k.pid, 77u);
    CHECK_EQ(k.in_flags, 0x5u);
    CHECK_EQ(k.idx, 0u);
}

TEST(disp_mpo3_plane0_disabled_or_without_allocation_is_the_null_flip)
{
    /* DisableMPOPlanes: PlaneCount 1, LayerIndex 0, every field 0 */
    const struct agx_mpo3_plane d0 = mpo3_plane(0, 0, 0, 0, 0);
    const struct agx_mpo3_plane e0 = mpo3_plane(0, 1, 0, 0x10000000, 9); /* enabled, no context data */
    const struct agx_mpo3_plane *pd[1] = {&d0}, *pe[1] = {&e0};
    struct agx_mpo3_pick k;
    const char *why;

    CHECK_EQ(agx_disp_mpo3_pick(pd, 1, 1, &k, &why), AGX_OK);
    CHECK_EQ(k.kind, AGX_MPO3_NULL);
    CHECK(k.h == NULL);
    CHECK_EQ(k.addr, 0);
    CHECK_EQ(agx_disp_mpo3_pick(pe, 1, 1, &k, &why), AGX_OK);
    CHECK_EQ(k.kind, AGX_MPO3_NULL);
    CHECK_EQ(k.pid, 9u);
    CHECK_EQ(k.addr, 0);
}

TEST(disp_mpo3_another_plane_is_refused_unless_disabled)
{
    const struct agx_mpo3_plane p0 = mpo3_plane(0, 1, 0x1000, 0x10000000, 5);
    const struct agx_mpo3_plane p1 = mpo3_plane(1, 1, 0x2000, 0x12000000, 6);
    const struct agx_mpo3_plane d1 = mpo3_plane(1, 0, 0, 0, 0);
    const struct agx_mpo3_plane *both[2] = {&p1, &p0}, *only1[1] = {&p1}, *off1[1] = {&d1}, *mix[2] = {&d1, &p0}, *twice[2] = {&p0, &p0}, *nul[1] = {NULL};
    struct agx_mpo3_pick k;
    const char *why;

    CHECK_EQ(agx_disp_mpo3_pick(both, 2, 1, &k, &why), AGX_EINVAL);
    CHECK(*why != 0);
    CHECK_EQ(k.kind, AGX_MPO3_NONE);
    CHECK_EQ(agx_disp_mpo3_pick(only1, 1, 1, &k, &why), AGX_EINVAL);
    CHECK_EQ(agx_disp_mpo3_pick(only1, 1, 2, &k, &why), AGX_EINVAL); /* even below MaxOverlayPlanes: no hardware overlays */
    CHECK_EQ(agx_disp_mpo3_pick(twice, 2, 1, &k, &why), AGX_EINVAL);
    CHECK_EQ(agx_disp_mpo3_pick(nul, 1, 1, &k, &why), AGX_EINVAL);
    /* a disabled plane 1 alone: accepted, nothing latched */
    CHECK_EQ(agx_disp_mpo3_pick(off1, 1, 1, &k, &why), AGX_OK);
    CHECK_EQ(k.kind, AGX_MPO3_NONE);
    /* a disabled plane 1 beside plane 0: plane 0 is flipped, its index in the call kept */
    CHECK_EQ(agx_disp_mpo3_pick(mix, 2, 1, &k, &why), AGX_OK);
    CHECK_EQ(k.kind, AGX_MPO3_FLIP);
    CHECK_EQ(k.idx, 1u);
    CHECK_EQ(k.pid, 5u);
    /* no planes at all: nothing */
    CHECK_EQ(agx_disp_mpo3_pick(NULL, 0, 1, &k, &why), AGX_OK);
    CHECK_EQ(k.kind, AGX_MPO3_NONE);
}
