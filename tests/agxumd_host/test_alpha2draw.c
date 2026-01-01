// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* ALPHA2DRAW (PTRPASS.md, ptrpass variant A with one scissor): one pass, draw 0 = an opaque pipeline (the erase), draw 1 = a pipeline that reads the tile colour (blend, pass type Translucent: the pointer).
 * On hardware the fractional-alpha pixels of draw 1 kept the old destination.  Host findings (explore in git history of this file): the stream of the second launch group is Apple's (vdm state, VC pair, PppFs,
 * PppOs, PppFr, PppFr2 Translucent: g8_ms4_blend3 MSAA-DECODE.md 3.1) and the VA-0 / state records are right, so no word is missing; the fix is a pass split (bit ALPHASPLIT), the shape that is right on hardware. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_cmd.h"
#include "agxumd_gen1.h"
#include "agxumd_pipe.h"
#include "agxumd_progpack.h"
#include "agxumd_gg.h"
#include "scene_drive.h"
#include "agx3_pack.h"

static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b;
    long n;

    if (!f) return NULL;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    b = malloc(n ? (size_t)n : 1);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(b); return NULL; }
    fclose(f);
    *len = (size_t)n;
    return b;
}
static uint8_t *load_pack(const char *name, size_t *len)
{
    char path[1024];
    const char *v = getenv("AGXUMD_BATCH_DIR");

    snprintf(path, sizeof path, "%s/packs/%s.pack", v && *v ? v : "./scratch/agxgen/s3", name);
    return slurp(path, len);
}
static int rd_zero(void *u, uint64_t va, size_t len, void *out) { (void)u; (void)va; memset(out, 0, len); return 0; }

typedef struct { agx_g1_image img; } bimg;

/* order: 0 = {A}, 1 = {B}, 2 = {A, B}, 3 = {B, A}; A = opaque, B = the blending pack */
static int a_blend;   /* 1: the first pack (A) reads the tile too (ptrpass variant D) */
static int build(int order, int blend_on_b, bimg *o, char *why, size_t wc)
{
    size_t pl0 = 0, pl1 = 0;
    uint8_t *own = load_pack("s3_two_tris_own", &pl0), *ctl = load_pack("s3_two_tris_ctl", &pl1);
    sd_fixture fx;
    agx_front_config fc;
    agx_progpack p0, p1;
    const agx_progpack *packs[2];
    uint8_t pipe_pack[AGX_SCENE_MAX_PIPES] = { 0, 1 };
    agx_gen1_config cfg;
    agx_scene *sc;
    uint32_t idx;
    int rc;

    if (!own || !ctl) { free(own); free(ctl); return 99; }
    for (idx = 0; idx < S3_NSCENES; idx++)
        if (!strcmp(s3_scenes[idx].name, "s3_two_tris_own")) break;
    memset(&fc, 0, sizeof fc); memset(&cfg, 0, sizeof cfg); memset(o, 0, sizeof *o);
    if (sd_open(&fx, &s3_scenes[idx], &fc, AGX_GEN1_RT_VA, 0)) return 98;
    agx_pp_open(&p0, own, pl0, why, wc);
    agx_pp_open(&p1, ctl, pl1, why, wc);
    if (blend_on_b) { p1.fs_blend_key = 1; p1.fs_blend_tile = 1; }
    if (a_blend) { p0.fs_blend_key = 1; p0.fs_blend_tile = 1; }
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    sc->pipes[1] = sc->pipes[0];
    sc->pipes[1].vs_key ^= 0x5555; sc->pipes[1].ps_key ^= 0x5555;
    sc->npipes = 2;
    sc->draws[1].pipeline = 1;
    switch (order) {
    case 0: sc->ndraws = 1; packs[0] = &p0; packs[1] = &p1; sc->draws[0].pipeline = 0; break;
    case 1: sc->ndraws = 1; packs[0] = &p1; packs[1] = &p0; sc->draws[0].pipeline = 0; pipe_pack[0] = 0; pipe_pack[1] = 1; break;
    case 2: packs[0] = &p0; packs[1] = &p1; break;
    default: packs[0] = &p1; packs[1] = &p0; sc->draws[0].pipeline = 0; sc->draws[1].pipeline = 1; break;
    }
    if (order == 1 || order == 3) {      /* pipe 0 = the blending one */
        agx_pso_state *st = &sc->pipes[0].state;
        st->have_blend = 1; st->blend[0].enable = 1; st->blend[0].write_mask = 15;
    } else {
        agx_pso_state *st = &sc->pipes[1].state;
        st->have_blend = blend_on_b; st->blend[0].enable = blend_on_b; st->blend[0].write_mask = 15;
    }
    rc = agx_g1_build_multi(packs, 2, pipe_pack, sc, &cfg, NULL, rd_zero, &o->img, why, wc);
    agx_pp_close(&p0); agx_pp_close(&p1);
    free(sc); sd_close(&fx); free(own); free(ctl);
    return rc;
}


static uint64_t dflt_mask;
static void with_bit(int on)
{
    if (!dflt_mask) dflt_mask = agx_gg_bits();
    agx_gg_set(on ? (dflt_mask | AGX_GG_ALPHASPLIT) : (dflt_mask & ~AGX_GG_ALPHASPLIT));
}

static int same_pools(const agx_g1_image *a, const agx_g1_image *b)
{
    uint32_t r;

    for (r = 0; r < AGX_G1_NROLE; r++) {
        if (a->pool[r].size != b->pool[r].size || a->pool[r].va != b->pool[r].va) return 0;
        if (a->pool[r].data && b->pool[r].data && memcmp(a->pool[r].data, b->pool[r].data, a->pool[r].size)) return 0;
    }
    return 1;
}

TEST(an_opaque_draw_then_a_blending_draw_builds_in_one_pass_without_the_bit_and_splits_with_it)
{
    bimg off, on, ref;
    char why[400] = "";
    int rc;

    with_bit(0);
    rc = build(2, 1, &off, why, sizeof why);
    if (rc == 99) { agx_skip("packs"); return; }
    CHECK_EQ(rc, 0);
    with_bit(1);
    rc = build(2, 1, &on, why, sizeof why);
    CHECK(rc != 0);                                                       /* refused, the front splits the pass at the draw named below */
    CHECK_EQ(on.img.fail_kind, (uint32_t)AGX_G1F_SPLIT);
    CHECK_EQ(on.img.fail_draw, 1u);
    CHECK(strstr(why, "ALPHASPLIT") != NULL);
    /* the opaque draw alone, the segment the split leaves, builds under the bit; the blending pipeline alone too */
    CHECK_EQ(build(0, 1, &ref, why, sizeof why), 0);
    agx_g1_image_free(&ref.img);
    CHECK_EQ(build(1, 1, &ref, why, sizeof why), 0);
    with_bit(0);
    agx_g1_image_free(&on.img);
    agx_g1_image_free(&off.img);
    agx_g1_image_free(&ref.img);
}

TEST(the_blending_draw_first_the_same_pipeline_twice_and_two_opaque_pipelines_are_not_split)
{
    bimg a, b;
    char why[400] = "";
    int rc;

    with_bit(1);
    rc = build(3, 1, &a, why, sizeof why);                                 /* blending then opaque: variant E, right on hardware */
    if (rc == 99) { with_bit(0); agx_skip("packs"); return; }
    CHECK_EQ(rc, 0);
    rc = build(2, 0, &b, why, sizeof why);                                 /* two opaque pipelines: no tile read in either pack */
    CHECK_EQ(rc, 0);
    with_bit(0);
    agx_g1_image_free(&a.img);
    agx_g1_image_free(&b.img);
}

TEST(with_the_bit_clear_the_image_of_an_opaque_then_blending_pass_is_unchanged)
{
    bimg a, b;
    char why[400] = "";
    int rc;

    with_bit(0);
    rc = build(2, 1, &a, why, sizeof why);
    if (rc == 99) { agx_skip("packs"); return; }
    CHECK_EQ(rc, 0);
    CHECK_EQ(build(2, 1, &b, why, sizeof why), 0);
    CHECK(same_pools(&a.img, &b.img));
    agx_g1_image_free(&a.img);
    agx_g1_image_free(&b.img);
}

TEST(two_blending_pipelines_one_pass_split_at_the_pipeline_change_but_not_on_the_same_pipeline)
{
    bimg on, ref;
    char why[400] = "";
    int rc;

    a_blend = 1;
    with_bit(0);
    rc = build(2, 1, &ref, why, sizeof why);
    if (rc == 99) { a_blend = 0; agx_skip("packs"); return; }
    CHECK_EQ(rc, 0);                                                       /* without the bit: one pass */
    agx_g1_image_free(&ref.img);
    with_bit(1);
    rc = build(2, 1, &on, why, sizeof why);                                /* variant D shape: both pipelines tile-reading, different pipeline index */
    CHECK(rc != 0);
    CHECK_EQ(on.img.fail_kind, (uint32_t)AGX_G1F_SPLIT);
    CHECK_EQ(on.img.fail_draw, 1u);
    CHECK(strstr(why, "ALPHASPLIT") != NULL);
    with_bit(0);
    a_blend = 0;
    agx_g1_image_free(&on.img);
}
