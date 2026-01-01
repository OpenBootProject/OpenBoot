// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The render job of agxsys from files (core/agx_rndjob.c): the carrier-file checks (container, .exp, picture, mask), the refusal reasons, and the pixel verdict. The synthetic files are built here;
 * the tests that need the bridge container ub_tri0 (tests/agxumd_host `make bridge BRIDGE_DIR=./scratch/h-artifacts/render`, AGX_RJ_DIR to point elsewhere) SKIP visibly without it: the container may hold
 * captured bytes and never enters the tree. The run through the scripted firmware is in test_light.c (tests rj_run_*). */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_fbc_view.h"
#include "agx_rndjob.h"

static fake_os f;

static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }

/* AGXEXP02 with one descriptor named `name` (+ optional second colour descriptor), pixels-only flag as asked, crc fixed up */
static size_t make_exp(uint8_t *b, size_t cap, const char *name, uint32_t flags, uint32_t w, uint32_t h, uint32_t nrun)
{
    size_t total = 0x40 + 0x80 + 0x100;

    CHECK(cap >= total);
    memset(b, 0, total);
    memcpy(b, "AGXEXP02", 8);
    put32(b + 8, 2);
    put32(b + 0xc, 1);
    put32(b + 0x10, (uint32_t)total);
    put32(b + 0x18, flags);
    put64(b + 0x40, 0x10000080000ull);
    put32(b + 0x48, 0x100);
    put32(b + 0x4c, 0xc0);
    put32(b + 0x50, w);
    put32(b + 0x54, h);
    put32(b + 0x58, 70);
    put32(b + 0x5c, 1);
    put32(b + 0x60, nrun);
    if (nrun) {
        put32(b + 0x40 + 0x28, 0x40);
        put32(b + 0x40 + 0x2c, 0x20);
        put32(b + 0x40 + 0x30, 0x7f);
    }
    strncpy((char *)b + 0x40 + 0x58, name, 16);
    put32(b + 0x14, agx_fbv_crc32(0, b + 0x40, total - 0x40));
    return total;
}

static void refix_crc(uint8_t *b, size_t total) { put32(b + 0x14, agx_fbv_crc32(0, b + 0x40, total - 0x40)); }

TEST(rj_parse_crc_takes_eight_hex_digits_and_nothing_else) {
    uint32_t c = 0;

    CHECK_EQ(agx_rj_parse_crc("10a6cd13\n", 9, &c), AGX_OK);
    CHECK_EQ(c, 0x10a6cd13u);
    CHECK_EQ(agx_rj_parse_crc("DEADBEEF", 8, &c), AGX_OK);
    CHECK_EQ(c, 0xdeadbeefu);
    CHECK_EQ(agx_rj_parse_crc("10a6cd1", 7, &c), AGX_EINVAL);
    CHECK_EQ(agx_rj_parse_crc("10a6cd1g", 8, &c), AGX_EINVAL);
    CHECK_EQ(agx_rj_parse_crc(NULL, 8, &c), AGX_EINVAL);
}

TEST(rj_exp_open_reads_the_colour_target_and_its_pre_pass_runs) {
    uint8_t b[0x200];
    struct agx_rj_target t;
    size_t n = make_exp(b, sizeof b, "color0", 1, 64, 64, 1);

    CHECK(agx_rj_exp_open(b, n, &t) == NULL);
    CHECK_EQ(t.gpu, 0x10000080000ull);
    CHECK_EQ(t.len, 0x100);
    CHECK_EQ(t.w, 64);
    CHECK_EQ(t.h, 64);
    CHECK_EQ(t.fmt, 70);
    CHECK_EQ(t.nrun, 1);
    CHECK_EQ(t.run[0][0], 0x40);
    CHECK_EQ(t.run[0][1], 0x20);
    CHECK_EQ(t.run[0][2], 0x7f);
    CHECK(t.pre == NULL);
    CHECK_STR(t.name, "color0");
}

TEST(rj_exp_open_refuses_each_class_with_its_reason) {
    uint8_t b[0x200];
    struct agx_rj_target t;
    size_t n;

    n = make_exp(b, sizeof b, "color0", 1, 64, 64, 0);
    CHECK_STR(agx_rj_exp_open(b, 0x40, &t), "size");
    CHECK_STR(agx_rj_exp_open(NULL, n, &t), "size");
    b[0] ^= 1;
    CHECK_STR(agx_rj_exp_open(b, n, &t), "magic");
    b[0] ^= 1;
    put32(b + 8, 3);
    CHECK_STR(agx_rj_exp_open(b, n, &t), "version");
    put32(b + 8, 2);
    put32(b + 0xc, 0);
    CHECK_STR(agx_rj_exp_open(b, n, &t), "bounds");
    put32(b + 0xc, 9);
    CHECK_STR(agx_rj_exp_open(b, n, &t), "bounds");
    put32(b + 0xc, 1);
    put32(b + 0x10, (uint32_t)n + 1);
    CHECK_STR(agx_rj_exp_open(b, n, &t), "bounds");
    put32(b + 0x10, (uint32_t)n);
    CHECK(agx_rj_exp_open(b, n, &t) == NULL);
    b[0x80] ^= 0xff; /* a byte under the crc */
    CHECK_STR(agx_rj_exp_open(b, n, &t), "crc");
    b[0x80] ^= 0xff;
    /* byte-compare only: the pixels-only flag is clear */
    n = make_exp(b, sizeof b, "color0", 0, 64, 64, 0);
    CHECK_STR(agx_rj_exp_open(b, n, &t), "byte-compare-only");
    /* no colour target: name is depth0 / colour without a digit */
    n = make_exp(b, sizeof b, "depth0", 1, 64, 64, 0);
    CHECK_STR(agx_rj_exp_open(b, n, &t), "no-colour-target");
    n = make_exp(b, sizeof b, "color", 1, 64, 64, 0);
    CHECK_STR(agx_rj_exp_open(b, n, &t), "no-colour-target");
    /* a run outside the target, too many runs, a post-pass image outside the file */
    n = make_exp(b, sizeof b, "color0", 1, 64, 64, 1);
    put32(b + 0x40 + 0x2c, 0x9000); /* a run longer than the target */
    refix_crc(b, n);
    CHECK_STR(agx_rj_exp_open(b, n, &t), "bounds");
    n = make_exp(b, sizeof b, "color0", 1, 64, 64, 5);
    refix_crc(b, n);
    CHECK_STR(agx_rj_exp_open(b, n, &t), "bounds");
    n = make_exp(b, sizeof b, "color0", 1, 64, 64, 0);
    put32(b + 0x40 + 0xc, 0x400);
    refix_crc(b, n);
    CHECK_STR(agx_rj_exp_open(b, n, &t), "bounds");
}

TEST(rj_exp_open_takes_color1_when_target_0_is_not_a_colour_and_the_full_pre_image_flag) {
    uint8_t b[0x400];
    struct agx_rj_target t;
    size_t total = 0x40 + 2 * 0x80 + 0x180;

    memset(b, 0, sizeof b);
    memcpy(b, "AGXEXP02", 8);
    put32(b + 8, 2);
    put32(b + 0xc, 2);
    put32(b + 0x10, (uint32_t)total);
    put32(b + 0x18, 1);
    for (unsigned i = 0; i < 2; i++) {
        uint8_t *d = b + 0x40 + 0x80 * i;

        put64(d, 0x10000000000ull + 0x100000ull * i);
        put32(d + 8, 0x80);
        put32(d + 0xc, 0x140);
        put32(d + 0x10, 32);
        put32(d + 0x14, 32);
        put32(d + 0x18, 70);
        strncpy((char *)d + 0x58, i ? "color1" : "depth0", 16);
    }
    put32(b + 0x40 + 0x80 + 0x24, 1);  /* flag 1: full pre-pass image */
    put32(b + 0x40 + 0x80 + 0x68, 0x1c0); /* pre_off: 0x1c0 + 0x80 = 0x240 <= total 0x2c0 */
    refix_crc(b, total);
    CHECK(agx_rj_exp_open(b, total, &t) == NULL);
    CHECK_EQ(t.index, 1);
    CHECK_STR(t.name, "color1");
    CHECK(t.pre == b + 0x1c0);
    CHECK_EQ(t.nall, 2); /* the pre-pass image of EVERY descriptor is kept: the depth buffer starts from its macOS contents too */
    CHECK(t.all[0].img == NULL && t.all[1].img == b + 0x1c0);
    CHECK_EQ(t.all[0].gpu, 0x10000000000ull);
    CHECK_EQ(t.all[1].gpu, 0x10000100000ull);
    put32(b + 0x40 + 0x80 + 0x68, (uint32_t)total - 0x40); /* the image would end outside the file */
    refix_crc(b, total);
    CHECK_STR(agx_rj_exp_open(b, total, &t), "bounds");
}

static size_t make_msk(uint8_t *b, uint32_t w, uint32_t h, uint8_t cls)
{
    memset(b, 0, 0x14 + (size_t)w * h);
    memcpy(b, "AGXMSK01", 8);
    put32(b + 8, w);
    put32(b + 0xc, h);
    memset(b + 0x14, cls, (size_t)w * h);
    return 0x14 + (size_t)w * h;
}

TEST(rj_check_picture_matches_picture_mask_and_target) {
    static uint8_t px[64 * 64 * 4], rgba[0x20 + 64 * 64 * 4], mask[0x14 + 64 * 64], mask2[0x14 + 32 * 32];
    size_t rn = 0, mn = make_msk(mask, 64, 64, 0), m2 = make_msk(mask2, 32, 32, 0);
    struct agx_rj_target t;

    memset(&t, 0, sizeof t);
    t.w = t.h = 64;
    CHECK_EQ(agx_rgba_make(64, 64, px, rgba, sizeof rgba, &rn), AGX_OK);
    CHECK(agx_rj_check_picture(&t, rgba, rn, mask, mn) == NULL);
    CHECK(agx_rj_check_picture(&t, rgba, rn, NULL, 0) == NULL); /* no mask: every pixel exact */
    CHECK_STR(agx_rj_check_picture(&t, rgba, rn - 1, NULL, 0), "rgba");
    CHECK_STR(agx_rj_check_picture(&t, NULL, 0, NULL, 0), "rgba");
    rgba[0x1c] ^= 1; /* the crc inside the file */
    CHECK_STR(agx_rj_check_picture(&t, rgba, rn, NULL, 0), "rgba");
    rgba[0x1c] ^= 1;
    CHECK_STR(agx_rj_check_picture(&t, rgba, rn, mask2, m2), "mask");
    mask[0] ^= 1;
    CHECK_STR(agx_rj_check_picture(&t, rgba, rn, mask, mn), "mask");
    mask[0] ^= 1;
    t.w = 32;
    CHECK_STR(agx_rj_check_picture(&t, rgba, rn, NULL, 0), "rgba-size");
    t.w = 0;
    CHECK_STR(agx_rj_check_picture(&t, rgba, rn, NULL, 0), "target-size");
    t.w = 1024;
    CHECK_STR(agx_rj_check_picture(&t, rgba, rn, NULL, 0), "target-size");
}

/* ---- the bridge container (artifact) ---- */

static const char *dir(void) { return getenv("AGX_RJ_DIR") != NULL ? getenv("AGX_RJ_DIR") : "./scratch/h-artifacts/render"; }

static uint8_t *slurp(const char *name, size_t *n)
{
    char path[512];
    FILE *fp;
    uint8_t *b;
    long sz;

    snprintf(path, sizeof path, "%s/%s", dir(), name);
    fp = fopen(path, "rb");
    if (fp == NULL)
        return NULL;
    fseek(fp, 0, SEEK_END);
    sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    b = malloc((size_t)sz + 1);
    if (b == NULL || fread(b, 1, (size_t)sz, fp) != (size_t)sz) {
        fclose(fp);
        free(b);
        return NULL;
    }
    fclose(fp);
    *n = (size_t)sz;
    return b;
}

TEST(rj_the_bridge_container_passes_the_loader_checks_and_its_own_post_pass_image_passes_the_pixel_verdict) {
    size_t rn, en, gn, mn, cn;
    uint8_t *rpl = slurp("ub_tri0.rpl", &rn), *exp = slurp("ub_tri0.exp", &en), *rgba = slurp("ub_tri0.rgba", &gn), *mask = slurp("ub_tri0.mask", &mn), *crc = slurp("ub_tri0.crc", &cn);
    uint32_t want, got, off, alen, doff;
    struct agx_rj_target t;
    struct agx_rj_verdict v;
    const char *why = NULL;

    if (!rpl || !exp || !rgba || !mask || !crc) {
        agx_skip("the bridge container ub_tri0 is not in AGX_RJ_DIR (default ./scratch/h-artifacts/render; make -C tests/agxumd_host bridge BRIDGE_DIR=<dir>)");
        free(rpl); free(exp); free(rgba); free(mask); free(crc);
        return;
    }
    fake_os_init(&f);
    CHECK_EQ(agx_rj_parse_crc((const char *)crc, cn, &want), AGX_OK);
    CHECK(agx_rj_check_rpl(rpl, rn, want, &got, &off, &alen) == NULL);
    CHECK_EQ(got, want);
    CHECK_EQ(alen, 2696);
    CHECK_STR(agx_rj_check_rpl(rpl, rn, want ^ 1, &got, &off, &alen), "crc");
    CHECK_STR(agx_rj_check_rpl(rpl, 0x20, want, &got, &off, &alen), "size");
    /* the submission flag cleared (crc recomputed so that only the flag speaks) */
    rpl[0xc] &= (uint8_t)~1u;
    CHECK_STR(agx_rj_check_rpl(rpl, rn, agx_fbv_crc32(0, rpl, rn), &got, &off, &alen), "not-submission");
    rpl[0xc] |= 1;
    put32(rpl + 0x30, 0x20000); /* an ABI blob larger than the format allows */
    CHECK_STR(agx_rj_check_rpl(rpl, rn, agx_fbv_crc32(0, rpl, rn), &got, &off, &alen), "abi-bounds");
    rpl[0] ^= 1; /* not AGXRPL01 */
    CHECK_STR(agx_rj_check_rpl(rpl, rn, agx_fbv_crc32(0, rpl, rn), &got, &off, &alen), "magic");

    CHECK(agx_rj_exp_open(exp, en, &t) == NULL);
    CHECK_STR(t.name, "color0");
    CHECK_EQ(t.w, 64);
    CHECK(agx_rj_check_picture(&t, rgba, gn, mask, mn) == NULL);
    /* the post-pass image the .exp carries IS the macOS target: the pixel verdict of it must pass, 64x64 */
    memcpy(&doff, exp + 0x40 + 0xc, 4);
    CHECK_EQ(agx_rj_pixel_verdict(&f.os, &t, exp + doff, rgba, gn, mask, mn, &v, &why), AGX_OK);
    CHECK(v.pass);
    CHECK_EQ(v.w, 64);
    CHECK(v.n[0] > 0 && v.bad[0] == 0 && v.bad[2] == 0);
    CHECK(v.has_mask);
    /* the target as the pre-pass left it is not the picture */
    {
        uint8_t *pre = calloc(1, t.len);

        CHECK(pre != NULL);
        memset(pre + 0x4000 * 0, 0, t.len);
        CHECK_EQ(agx_rj_pixel_verdict(&f.os, &t, pre, rgba, gn, mask, mn, &v, &why), AGX_OK);
        CHECK(!v.pass);
        CHECK(v.bad[0] > 0);
        free(pre);
    }
    /* a corrupted data plane: some required pixel differs */
    {
        uint8_t *bad = malloc(t.len);

        CHECK(bad != NULL);
        memcpy(bad, exp + doff, t.len);
        for (unsigned i = 0; i < 0x1000; i++)
            bad[i] ^= 0xa5;
        CHECK_EQ(agx_rj_pixel_verdict(&f.os, &t, bad, rgba, gn, mask, mn, &v, &why), AGX_OK);
        CHECK(!v.pass);
        free(bad);
    }
    /* an all-undefined mask judges nothing: PASS with every pixel skipped; the same target with no mask is judged exactly */
    {
        static uint8_t um[0x14 + 64 * 64];
        size_t un = make_msk(um, 64, 64, 3);

        CHECK_EQ(agx_rj_pixel_verdict(&f.os, &t, exp + doff, rgba, gn, um, un, &v, &why), AGX_OK);
        CHECK(v.pass);
        CHECK_EQ(v.n[3], 64 * 64);
        CHECK_EQ(agx_rj_pixel_verdict(&f.os, &t, exp + doff, rgba, gn, NULL, 0, &v, &why), AGX_OK);
        CHECK(!v.has_mask);
    }
    /* a target format the decoder does not take / a layout that does not fit the target */
    t.len = 0x100;
    CHECK_EQ(agx_rj_pixel_verdict(&f.os, &t, exp + doff, rgba, gn, mask, mn, &v, &why), AGX_EINVAL);
    CHECK_STR(why, "layout");
    free(rpl); free(exp); free(rgba); free(mask); free(crc);
}

TEST(rj_log_verdict_is_one_record_per_line_and_names_the_first_failing_pixel) {
    struct agx_rj_verdict v;

    memset(&v, 0, sizeof v);
    v.w = v.h = 64;
    v.n[0] = 3940;
    v.n[1] = 156;
    v.pass = 1;
    v.has_mask = 1;
    fake_os_init(&f); /* the fake keeps the newest line in last_log */
    agx_rj_log_verdict(&f.os, &v);
    CHECK(strstr(f.last_log, "agxsys: render pixel verdict PASS 64x64: exact 3940 (0 differ) edge 156 (0 differ, not required) approx 0 (0 beyond) undefined 0 skipped\n") != NULL);
    v.pass = 0;
    v.bad[0] = 2;
    v.first_x = 3;
    v.first_y = 4;
    v.first_got = 0x11223344;
    v.first_exp = 0xff0000ff;
    agx_rj_log_verdict(&f.os, &v);
    CHECK(strstr(f.last_log, "agxsys: render first differing required pixel (3,4) got 0x11223344 expected 0xff0000ff") != NULL);
}

/* every bridge container on hand (AGX_RJ_DIR: ub_tri0; AGX_RJ_V1_DIR, default ./scratch/h-artifacts/render-v1: ub_tri4 .. ub_tri7 of `make bridge_v1`) passes the driver's file checks, and the post-pass image
 * its .exp carries passes the pixel verdict under its own .rgba / .mask (what the macOS-like target must judge as). Missing files SKIP. */
static void one_container(const char *dirpath, const char *name, unsigned *seen)
{
    char p[600];
    size_t rn, en, gn, mn, cn;
    uint8_t *rpl, *exp, *rgba, *mask, *crc;
    uint32_t want, off, alen, doff;
    struct agx_rj_target t;
    struct agx_rj_verdict v;
    const char *why = NULL;

    snprintf(p, sizeof p, "%s/%s.rpl", dirpath, name);
    {
        FILE *fp = fopen(p, "rb");
        if (!fp)
            return;
        fclose(fp);
    }
    setenv("AGX_RJ_DIR", dirpath, 1);
    rpl = slurp((snprintf(p, sizeof p, "%s.rpl", name), p), &rn);
    exp = slurp((snprintf(p, sizeof p, "%s.exp", name), p), &en);
    rgba = slurp((snprintf(p, sizeof p, "%s.rgba", name), p), &gn);
    mask = slurp((snprintf(p, sizeof p, "%s.mask", name), p), &mn);
    crc = slurp((snprintf(p, sizeof p, "%s.crc", name), p), &cn);
    CHECK(rpl && exp && rgba && mask && crc);
    if (!(rpl && exp && rgba && mask && crc))
        return;
    (*seen)++;
    fake_os_init(&f);
    CHECK_EQ(agx_rj_parse_crc((const char *)crc, cn, &want), AGX_OK);
    CHECK(agx_rj_check_rpl(rpl, rn, want, NULL, &off, &alen) == NULL);
    CHECK(agx_rj_exp_open(exp, en, &t) == NULL);
    CHECK(agx_rj_check_picture(&t, rgba, gn, mask, mn) == NULL);
    memcpy(&doff, exp + 0x40 + 0x80 * t.index + 0xc, 4);
    CHECK_EQ(agx_rj_pixel_verdict(&f.os, &t, exp + doff, rgba, gn, mask, mn, &v, &why), AGX_OK);
    CHECK(v.pass);
    printf("  %s: target %s %ux%u, ABI %u bytes, post-pass image verdict %s (exact %u, edge %u, undefined %u)\n", name, t.name, (unsigned)t.w, (unsigned)t.h, (unsigned)alen, v.pass ? "PASS" : "FAIL", (unsigned)v.n[0],
           (unsigned)v.n[1], (unsigned)v.n[3]);
    free(rpl); free(exp); free(rgba); free(mask); free(crc);
}

TEST(rj_every_bridge_container_on_hand_passes_the_file_checks_and_its_own_post_pass_image_the_verdict) {
    unsigned seen = 0;
    const char *v1 = getenv("AGX_RJ_V1_DIR") != NULL ? getenv("AGX_RJ_V1_DIR") : "./scratch/h-artifacts/render-v1";
    char *save = getenv("AGX_RJ_DIR") ? strdup(getenv("AGX_RJ_DIR")) : NULL;
    const char *d0 = save ? save : "./scratch/h-artifacts/render";

    one_container(d0, "ub_tri0", &seen);
    for (unsigned i = 4; i <= 7; i++) {
        char nm[16];

        snprintf(nm, sizeof nm, "ub_tri%u", i);
        one_container(v1, nm, &seen);
    }
    if (save) {
        setenv("AGX_RJ_DIR", save, 1);
        free(save);
    } else {
        unsetenv("AGX_RJ_DIR");
    }
    if (seen == 0)
        agx_skip("no bridge container in AGX_RJ_DIR / AGX_RJ_V1_DIR");
}

/* P9HANG round 13: the replay jobs of Apple's two-record dwm9lit / pk capture (tools/agxcap/gen_job.py; capture bytes, artifact only: AGX_RJ_R13_DIR, default the 165 package's replay/)
 * pass the driver's file checks (container, 512x512 expectation, picture), and their ABI blob passes the validator with AGX_SUBMIT_LIM_REPLAY only: two render records each. Missing files SKIP. */
TEST(rj_round13_replay_jobs_pass_the_file_checks_and_need_the_replay_flag) {
    static const char *const names[] = {"rp_pk", "rp_dwm9lit", "rpb_dwm9lit"};
    const char *d = getenv("AGX_RJ_R13_DIR") != NULL ? getenv("AGX_RJ_R13_DIR") : "./scratch/h-artifacts/m2/agx-int-165-hw/replay";
    char *save = getenv("AGX_RJ_DIR") ? strdup(getenv("AGX_RJ_DIR")) : NULL;
    unsigned seen = 0;

    setenv("AGX_RJ_DIR", d, 1);
    for (unsigned i = 0; i < 3; i++) {
        char p[64];
        size_t rn, en, gn, cn;
        uint8_t *rpl = slurp((snprintf(p, sizeof p, "%s.rpl", names[i]), p), &rn), *exp = slurp((snprintf(p, sizeof p, "%s.exp", names[i]), p), &en);
        uint8_t *rgba = slurp((snprintf(p, sizeof p, "%s.rgba", names[i]), p), &gn), *crc = slurp((snprintf(p, sizeof p, "%s.crc", names[i]), p), &cn);
        uint32_t want, off, alen;
        struct agx_rj_target t;
        agx_submit_limits lim = {0, 1ull << 41, AGX_UMD_USC_EXEC_BASE, AGX_SUBMIT_MAX_PASSES, AGX_SUBMIT_SIZE(AGX_SUBMIT_MAX_PASSES), 0};
        agx_submit_hdr h;

        if (rpl && exp && rgba && crc) {
            seen++;
            CHECK_EQ(agx_rj_parse_crc((const char *)crc, cn, &want), AGX_OK);
            CHECK(agx_rj_check_rpl(rpl, rn, want, NULL, &off, &alen) == NULL);
            CHECK(agx_rj_exp_open(exp, en, &t) == NULL);
            CHECK(t.w == 512 && t.h == 512);
            CHECK(agx_rj_check_picture(&t, rgba, gn, NULL, 0) == NULL);
            agx_abi_copy(&h, rpl + off, sizeof h);
            CHECK_EQ(h.pass_count, 2u);
            CHECK(agx_submit_validate(rpl + off, alen, &lim) != AGX_SUBMIT_OK); /* Apple's identifiers are on no captured-values list */
            lim.flags = AGX_SUBMIT_LIM_REPLAY;
            CHECK_EQ(agx_submit_validate(rpl + off, alen, &lim), AGX_SUBMIT_OK);
            printf("  %s: target %s 0x%llx %ux%u, ABI %u bytes, %u records\n", names[i], t.name, (unsigned long long)t.gpu, (unsigned)t.w, (unsigned)t.h, (unsigned)alen, (unsigned)h.pass_count);
        }
        free(rpl); free(exp); free(rgba); free(crc);
    }
    if (save) {
        setenv("AGX_RJ_DIR", save, 1);
        free(save);
    } else {
        unsetenv("AGX_RJ_DIR");
    }
    if (seen == 0)
        agx_skip("the round-13 replay jobs are not in AGX_RJ_R13_DIR (tools/agxcap/gen_job.py)");
}
