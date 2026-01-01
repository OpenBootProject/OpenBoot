// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx_fbc_judge: the pixel verdict of one render target (core/agx_fbc_judge.c, moved from the monitor's agx_fbc_cmd.c): decode of a compressed target, RGBA8 view, the
 * comparison under the confidence mask and the verdict lines, byte for byte the monitor's (the line texts below are the ones tests/agx_el2_host test_fwboot pins for
 * `render 12` and the hardware console prints, e.g. dn-23b ub_tri0), behind a caller prefix. */
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agx_fbc.h"
#include "agx_fbc_view.h"
#include "agx_fbc_judge.h"
#include "fake_os.h"

#define W 64u
#define H 64u
#define MTL_RGBA8 70u
#define MTL_DEPTH32F 252u

static uint8_t g_out[AGX_FBJ_OUT_MAX], g_rgba[AGX_FBJ_RGBA_MAX];
static const struct agx_fbj_work g_wk = {g_out, sizeof g_out, g_rgba, sizeof g_rgba};

/* a 64x64 RGBA8 picture: a triangle-ish split (x > y: red, else blue), compressed by the core's encoder into data + tags (one buffer, the target layout) */
static void picture(uint8_t *img)
{
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++) {
            uint8_t *p = img + 4 * (y * W + x);

            p[0] = x > y ? 0xff : 0x00, p[1] = 0x00, p[2] = x > y ? 0x00 : 0xff, p[3] = 0xff;
        }
}

static uint32_t encode(unsigned fmt, const uint8_t *img, size_t img_len, uint8_t *rt, size_t cap)
{
    struct agx_fbc_surf sf = {0};

    CHECK_EQ(agx_fbc_layout(&sf, W, H, fmt, 1, 1), AGX_OK);
    CHECK(sf.data_bytes + sf.tag_bytes <= cap);
    CHECK_EQ(agx_fbc_encode(&sf, img, img_len, 1, rt, sf.data_bytes, rt + sf.data_bytes, sf.tag_bytes), AGX_OK);
    return sf.data_bytes + sf.tag_bytes;
}

static const char *find(const fake_os *f, const char *needle)
{
    for (unsigned i = 0; i < f->nlog && i < 64; i++)
        if (strstr(f->log_hist[i], needle))
            return f->log_hist[i];
    return NULL;
}

TEST(fbj_colour_pass_prints_the_monitors_line_with_and_without_prefix)
{
    static uint8_t img[W * H * 4], rt[0x8000], file[AGX_RGBA_HDR + W * H * 4], mask[W * H];
    struct agx_rgba ex;
    struct agx_fbv_mres m;
    const struct agx_fbj_tgt t = {0, "color0", MTL_RGBA8, W, H};
    fake_os f;
    size_t n = 0;
    uint32_t len;

    picture(img);
    len = encode(AGX_FBC_RGBA8, img, sizeof img, rt, sizeof rt);
    CHECK_EQ(agx_rgba_make(W, H, img, file, sizeof file, &n), AGX_OK);
    CHECK_EQ(agx_rgba_open(&ex, file, n), AGX_OK);
    memset(mask, 0, sizeof mask);
    for (uint32_t i = 0; i < W; i++)
        mask[i * W + i] = 1; /* the diagonal is an edge: counted, not required */
    fake_os_init(&f);
    CHECK_EQ(agx_fbj_size_ok(&f.os, "", "ub_tri0", &t), 1);
    CHECK_EQ(agx_fbj_colour(&f.os, "", "ub_tri0", &t, rt, len, &ex, mask, &g_wk, &m), 1);
    CHECK_STR(f.last_log, "agxfw render tri: ub_tri0 pixels 64x64: target 0 color0 fmt 70: exact 4032 (0 differ), edge 64 (0 differ, not required), approx 0 (0 beyond 2 codes), undefined 0 skipped; every required pixel equal: PASS\n");
    CHECK_EQ(m.n[0], 4032);
    CHECK_EQ(m.n[1], 64);
    CHECK_EQ(m.pass, 1);
    CHECK_EQ(f.nlog, 1); /* a pass is one line */
    fake_os_init(&f);
    CHECK_EQ(agx_fbj_colour(&f.os, "agxsys: ", "ub_tri0", &t, rt, len, &ex, NULL, &g_wk, NULL), 1);
    CHECK_STR(f.last_log, "agxsys: agxfw render tri: ub_tri0 pixels 64x64: target 0 color0 fmt 70: exact 4096 (0 differ), edge 0 (0 differ, not required), approx 0 (0 beyond 2 codes), undefined 0 skipped (no .mask file: every pixel exact); every required pixel equal: PASS\n");
}

TEST(fbj_colour_fail_names_the_first_required_pixel_and_ignores_edges)
{
    static uint8_t img[W * H * 4], ref[W * H * 4], rt[0x8000], file[AGX_RGBA_HDR + W * H * 4], mask[W * H];
    struct agx_rgba ex;
    struct agx_fbv_mres m;
    const struct agx_fbj_tgt t = {2, "color1", MTL_RGBA8, W, H};
    fake_os f;
    size_t n = 0;
    uint32_t len;

    picture(img);
    memcpy(ref, img, sizeof ref);
    ref[4 * (5 * W + 7) + 0] = 0x10; /* (7,5): a required pixel differs */
    ref[4 * (9 * W + 9) + 1] = 0x77; /* (9,9): an edge pixel differs: counted only */
    len = encode(AGX_FBC_RGBA8, img, sizeof img, rt, sizeof rt);
    CHECK_EQ(agx_rgba_make(W, H, ref, file, sizeof file, &n), AGX_OK);
    CHECK_EQ(agx_rgba_open(&ex, file, n), AGX_OK);
    memset(mask, 0, sizeof mask);
    mask[9 * W + 9] = 1;
    mask[0] = 3; /* undefined: skipped */
    fake_os_init(&f);
    CHECK_EQ(agx_fbj_colour(&f.os, "", "g12_rtri", &t, rt, len, &ex, mask, &g_wk, &m), 0);
    CHECK_EQ(f.nlog, 2);
    CHECK_STR(f.log_hist[0], "agxfw render tri: g12_rtri pixels 64x64: target 2 color1 fmt 70: exact 4094 (1 differ), edge 1 (1 differ, not required), approx 0 (0 beyond 2 codes), undefined 1 skipped; a required pixel differs: FAIL\n");
    CHECK_STR(f.log_hist[1], "agxfw render tri: g12_rtri pixels: first differing required pixel (7,5) got 0xff0000ff expected 0xff000010\n");
    CHECK_EQ(m.first_x, 7);
    CHECK_EQ(m.first_y, 5);
}

TEST(fbj_refusals_are_fail_lines)
{
    static uint8_t img[W * H * 4], rt[0x8000], file[AGX_RGBA_HDR + W * H * 4];
    struct agx_rgba ex;
    const struct agx_fbj_tgt big = {1, "color0", MTL_RGBA8, 513, 1}, many = {1, "color0", MTL_RGBA8, 512, 256}, t = {0, "color0", MTL_RGBA8, W, H};
    const struct agx_fbj_work small = {g_out, 0x100, g_rgba, sizeof g_rgba};
    fake_os f;
    size_t n = 0;
    uint32_t len;

    fake_os_init(&f);
    CHECK_EQ(agx_fbj_size_ok(&f.os, "", "s", &big), 0);
    CHECK_STR(f.last_log, "agxfw render tri: s pixels: FAIL: target 1 color0 513x1 is beyond the picture decoder (at most 512x512, 65536 pixels)\n");
    CHECK_EQ(agx_fbj_size_ok(&f.os, "agxsys: ", "s", &many), 0);
    CHECK_STR(f.last_log, "agxsys: agxfw render tri: s pixels: FAIL: target 1 color0 512x256 is beyond the picture decoder (at most 512x512, 65536 pixels)\n");
    picture(img);
    len = encode(AGX_FBC_RGBA8, img, sizeof img, rt, sizeof rt);
    CHECK_EQ(agx_rgba_make(W, H, img, file, sizeof file, &n), AGX_OK);
    CHECK_EQ(agx_rgba_open(&ex, file, n), AGX_OK);
    fake_os_init(&f);
    CHECK_EQ(agx_fbj_colour(&f.os, "", "s", &t, rt, len - 1, &ex, NULL, &g_wk, NULL), 0); /* the target segment is one byte short */
    CHECK(strstr(f.last_log, "agxfw render tri: s pixels: FAIL: 64x64 does not fit the target (layout status 0, ") == f.last_log);
    fake_os_init(&f);
    CHECK_EQ(agx_fbj_colour(&f.os, "", "s", &t, rt, len, &ex, NULL, &small, NULL), 0); /* the caller's texel buffer is too small */
    CHECK(strstr(f.last_log, "does not fit the target") != NULL);
    CHECK_EQ(f.nlog, 1);
}

TEST(fbj_depth_plane_pass_and_fail)
{
    static uint8_t img[W * H * 4], rt[0x8000], mask[W * H];
    struct agx_fbv_mres m;
    const struct agx_fbj_tgt t = {0, "depth", MTL_DEPTH32F, W, H};
    fake_os f;
    uint32_t len;

    for (uint32_t i = 0; i < W * H; i++) {
        const uint32_t v = 0x3f800000u - (i & 0xff); /* 1.0f and a little below */

        memcpy(img + 4 * i, &v, 4);
    }
    len = encode(AGX_FBC_DEPTH32F, img, sizeof img, rt, sizeof rt);
    memset(mask, 0, sizeof mask);
    fake_os_init(&f);
    CHECK_EQ(agx_fbj_depth(&f.os, "", "m4", &t, rt, len, img, mask, &g_wk, &m), 1);
    CHECK_STR(f.last_log, "agxfw render tri: m4 pixels 64x64: target 0 depth fmt 252 (depth plane): exact 4096 (0 differ), edge 0 (0 differ, not required), approx 0 (0 beyond 84 ulps), undefined 0 skipped; every required pixel equal: PASS\n");
    img[4 * (3 * W + 2)] ^= 0x01; /* (2,3) one ulp off in the expectation: exact pixels must be equal */
    fake_os_init(&f);
    CHECK_EQ(agx_fbj_depth(&f.os, "", "m4", &t, rt, len, img, NULL, &g_wk, &m), 0);
    CHECK(find(&f, "(no .depth.mask file: every pixel exact); a required pixel differs: FAIL\n") != NULL);
    CHECK(find(&f, "agxfw render tri: m4 pixels: first differing required pixel (2,3) got ") != NULL);
    fake_os_init(&f);
    CHECK_EQ(agx_fbj_depth(&f.os, "", "m4", &t, rt, 0x100, img, NULL, &g_wk, NULL), 0);
    CHECK(strstr(f.last_log, "agxfw render tri: m4 pixels: FAIL: 64x64 does not fit the depth target (layout status 0, ") == f.last_log);
}
