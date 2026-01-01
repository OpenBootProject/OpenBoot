// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GEO4 (AGX_GG_VPARRAY): multiple viewports, SV_ViewportArrayIndex of a geometry shader.  Words checked against the g10 captures of ./scratch/agxcap-m5-2026-11-29-g10 (GEO4-DECODE.md 2.2 / 2.4):
 *   g10_vp_psread      : outputs 6 (4 position + 1 flat varying + 1 viewport select), PppFs unk_4 0x1000040 (the pixel program reads the index), PppOs unk_19 = 1, PppViewportArray2 TwoViewports,
 *                        PppIpf scissor_valid + entry 1, FragmentControl scissor_enable, scissor entries 1 / 2 = the two viewports clipped to the target
 *   g10_vp_scis_one    : rect[1] unset gives the EMPTY entry 2 (words 0x00100010 0x00000000 on the 32x32 target: min = max = the viewport's min)
 *   g10_vp_scis_two    : both rects set: entry k = rect_k inside viewport k
 * The generator scene is the s3 two_tris rung (64x64); the pack's pipeline is marked with vs_vpslot (what agx_pipe_apply does for a pipeline whose vertex program exports the viewport select).  SKIPs without the packs. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_gg.h"
#include "scene_drive.h"
#include "agxumd_gen1.h"
#include "agxumd_pipe.h"
#include "gen/agx3_pack.h"
#include "gen/agx3_rules_gen.h"

#define GBASE ((uint64_t)AGX_GG_DEFAULT)
#define BATCH_DEFAULT "./scratch/agxgen/s3"
enum { P_STREAM = 1, P_DRAWREC = 4, P_STATE = 5, P_CTXSW = 6, P_SCISSOR = 18 };

static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b;
    long n;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = (uint8_t *)malloc(n ? (size_t)n : 1);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(b);
        return NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return b;
}
static int rd_zero(void *u, uint64_t va, size_t len, void *out) { (void)u; (void)va; memset(out, 0, len); return 0; }
static uint32_t ld32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void words(const uint8_t *p, uint32_t *w, unsigned n) { for (unsigned i = 0; i < n; i++) w[i] = ld32(p + 4 * i); }

typedef struct fx { sd_fixture fx; agx_progpack pp; uint8_t *packb; agx_scene *sc; } fx;

static int fx_open(fx *f)
{
    char pack[1024], why[300];
    size_t pl = 0;
    const char *bd = getenv("AGXUMD_BATCH_DIR");
    s3_scene_def def = s3_scenes[0];
    agx_front_config fc;
    unsigned i;

    memset(f, 0, sizeof *f);
    for (i = 0; i < S3_NSCENES; i++)
        if (!strcmp(s3_scenes[i].name, "s3_two_tris_own"))
            def = s3_scenes[i];
    snprintf(pack, sizeof pack, "%s/packs/s3_two_tris_own.pack", bd && *bd ? bd : BATCH_DEFAULT);
    f->packb = slurp(pack, &pl);
    if (!f->packb)
        return 1;
    memset(&fc, 0, sizeof fc);
    if (sd_open(&f->fx, &def, &fc, AGX_GEN1_RT_VA, 0) != 0 || agx_pp_open(&f->pp, f->packb, pl, why, sizeof why) != 0) {
        free(f->packb);
        return 1;
    }
    f->sc = (agx_scene *)malloc(sizeof *f->sc);
    *f->sc = *f->fx.sc;
    return 0;
}
static void fx_close(fx *f) { free(f->sc); agx_pp_close(&f->pp); sd_close(&f->fx); free(f->packb); }

static int build(fx *f, agx_g1_image *img, char *why, size_t cap)
{
    int r;

    agx_gg_set(GBASE);
    memset(img, 0, sizeof *img);
    r = agx_g1_build(&f->pp, f->sc, NULL, NULL, rd_zero, img, why, cap);
    agx_gg_set(AGX_GG_DEFAULT);
    return r;
}

/* the pair of the pack: one flat varying component + the viewport select = outputs 4 + 1 + 1 */
static void mark_vp(fx *f)
{
    agx_pp_pipe *pl = &f->pp.pipes[0];

    pl->vs_vpslot = 1;
    pl->vs_outputs_word = agx_pipe_outputs_word(6);
    pl->vc_flat = 1;
    pl->vc_nop = 0;
}

/* two 32-wide viewports side by side (the g10 layout scaled to the 64x64 target), every draw of the scene */
static void two_vp(fx *f)
{
    for (uint32_t d = 0; d < f->sc->ndraws; d++) {
        agx_scene_draw *q = &f->sc->draws[d];

        q->has_viewport = 1;
        q->nvp = 2;
        q->viewport.x = 0; q->viewport.y = 0; q->viewport.w = 32; q->viewport.h = 64; q->viewport.zmin = 0.0f; q->viewport.zmax = 1.0f;
        q->vp[0] = q->viewport;
        q->vp[1] = q->viewport;
        q->vp[1].x = 32;
    }
}
static void rect(agx_scene_rect *r, int l, int t, int rr, int b) { r->left = l; r->top = t; r->right = rr; r->bottom = b; }

static int pool_equal(const agx_g1_image *a, const agx_g1_image *b)
{
    for (unsigned i = 0; i < AGX_G1_NROLE; i++) {
        if (a->pool[i].present != b->pool[i].present || a->pool[i].va != b->pool[i].va || a->pool[i].size != b->pool[i].size)
            return 0;
        if (a->pool[i].data && b->pool[i].data && memcmp(a->pool[i].data, b->pool[i].data, a->pool[i].size))
            return 0;
    }
    return memcmp(a->user, b->user, sizeof a->user) == 0;
}

/* the first record of the pool with this header word */
static const uint8_t *find_hdr(const agx_g1_image *img, int pool, uint32_t hdr, uint32_t maxoff)
{
    for (uint32_t off = 0; off + 8 <= img->pool[pool].size && off < maxoff; off += 4)
        if (ld32(img->pool[pool].data + off) == hdr)
            return img->pool[pool].data + off;
    return NULL;
}
static void entry_words(const agx_g1_image *img, unsigned k, uint32_t w[4]) { words(img->pool[P_SCISSOR].data + 16u * k, w, 4); }
static unsigned expect_entry(const agx_g1_image *img, unsigned k, uint32_t w0, uint32_t w1)
{
    uint32_t w[4];

    entry_words(img, k, w);
    return w[0] == w0 && w[1] == w1;
}

/* g10_vp_psread (no scissor): the words of GEO4-DECODE 2.2 / 2.4 on the 64x64 target */
TEST(geo4_viewport_array_words_follow_g10_vp_psread)
{
    fx f;
    agx_g1_image img = {0};
    char why[300];
    struct agx3_ppp_viewport_array2 va;
    struct agx3_ppp_ipf ipf;
    struct agx3_ppp_os os;
    uint32_t w[24];
    const uint8_t *p;

    if (fx_open(&f)) { agx_skip("s3_two_tris_own pack not readable"); return; }
    mark_vp(&f);
    two_vp(&f);
    CHECK_EQ(build(&f, &img, why, sizeof why), 0);
    p = find_hdr(&img, P_CTXSW, AGX3_VIEWPORT_TOKEN_TWO_VIEWPORTS, 0x2000);
    CHECK(p != NULL);                                                          /* g10: PppViewportArray2 (18 words) in the context-switch viewport slot */
    if (p) {
        words(p, w, 18);
        agx3_ppp_viewport_array2_unpack(&va, w);
        CHECK_EQ(va.region_clip[0].enable, 1); CHECK_EQ(va.region_clip[1].enable, 1);
        CHECK_EQ(va.region_clip[0].min_x, 0u); CHECK_EQ(va.region_clip[0].max_x, 0u);        /* 32 wide: tile 0 .. 0 */
        CHECK_EQ(va.region_clip[1].min_x, 1u); CHECK_EQ(va.region_clip[1].max_x, 1u);        /* 32 .. 64: tile 1 */
        CHECK_EQ(va.viewport[0].translate_x == 16.0f && va.viewport[0].scale_x == 16.0f, 1);
        CHECK_EQ(va.viewport[1].translate_x == 48.0f && va.viewport[1].scale_x == 16.0f, 1);
        CHECK_EQ(va.viewport[0].translate_y == 32.0f && va.viewport[0].scale_y == -32.0f, 1);
    }
    CHECK(find_hdr(&img, P_CTXSW, AGX3_VIEWPORT_TOKEN_ONE_VIEWPORT, 0x2000) == NULL);   /* instead of the single PppViewport */
    p = find_hdr(&img, P_STATE, 0xc280000u, 0x2000);
    CHECK(p != NULL);
    if (p) {
        words(p, w, 5);
        agx3_ppp_os_unpack(&os, w);
        CHECK_EQ(os.output_select.unk_19, 1u); CHECK_EQ(os.output_select.varyings, 1); CHECK_EQ(os.vertex_outputs, 6u);   /* PppOs 0x0c280000, unk_19 1, 6 outputs */
    }
    words(img.pool[P_DRAWREC].data, w, 5);
    agx3_ppp_ipf_unpack(&ipf, w);
    CHECK_EQ(ipf.scissor_valid, 1);
    CHECK_EQ(ipf.scissor_entry - img.pool[P_SCISSOR].va, 16u);                 /* PppIpf scissor_entry = SCISSOR + 0x10 */
    CHECK(expect_entry(&img, 0, 0x00000040, 0x00000040));                      /* entry 0 = the target */
    CHECK(expect_entry(&img, 1, 0x00000020, 0x00000040));                      /* psread entry 1: x 0..32, y 0..64 (g10: 0x20 / 0x20 on 32x32 halves: 00000010 00000020) */
    CHECK(expect_entry(&img, 2, 0x00200040, 0x00000040));                 /* entry 2: x 32..64 */
    agx_g1_image_free(&img);
    fx_close(&f);
}

/* scis_one: ScissorEnable, only rect[0] set: entry 2 is EMPTY (min = max = the viewport's min x, y 0 .. 0: g10 words 00100010 00000000 on the 32x32 target) */
TEST(geo4_unset_rect_slot_gives_an_empty_scissor_entry)
{
    fx f;
    agx_g1_image img = {0};
    char why[300];

    if (fx_open(&f)) { agx_skip("s3_two_tris_own pack not readable"); return; }
    mark_vp(&f);
    two_vp(&f);
    f.sc->pipes[0].state.scissor_enable = 1;
    for (uint32_t d = 0; d < f.sc->ndraws; d++) {
        f.sc->draws[d].has_scissor = 1;
        f.sc->draws[d].nsc = 1;
        rect(&f.sc->draws[d].scissor, 0, 0, 16, 16);
        f.sc->draws[d].sc[0] = f.sc->draws[d].scissor;
    }
    CHECK_EQ(build(&f, &img, why, sizeof why), 0);
    CHECK(expect_entry(&img, 1, 0x00000010, 0x00000010));                      /* rect[0] inside viewport 0: x 0..16, y 0..16 (g10 scis_one entry 1 = 00000010 00000010) */
    CHECK(expect_entry(&img, 2, 0x00200020, 0x00000000));                      /* the empty entry of viewport 1 (g10 scis_one entry 2 = 00100010 00000000, scaled) */
    agx_g1_image_free(&img);
    /* scis_two: both rects: entry k = rect_k inside viewport k */
    for (uint32_t d = 0; d < f.sc->ndraws; d++) {
        f.sc->draws[d].nsc = 2;
        rect(&f.sc->draws[d].sc[1], 32, 0, 64, 16);
    }
    CHECK_EQ(build(&f, &img, why, sizeof why), 0);
    CHECK(expect_entry(&img, 1, 0x00000010, 0x00000010));
    CHECK(expect_entry(&img, 2, 0x00200040, 0x00000010));                      /* g10 scis_two entry 2 = 00100020 00000010, scaled */
    agx_g1_image_free(&img);
    fx_close(&f);
}

/* one bound viewport: slot 1 is cleared (D3D10 SetViewports), its entry is empty; bit-clear parity: a pipeline without the viewport select builds the single-viewport words */
TEST(geo4_one_viewport_leaves_slot_one_empty_and_plain_pipelines_are_unchanged)
{
    fx f;
    agx_g1_image img = {0}, a = {0}, b = {0};
    char why[300];

    if (fx_open(&f)) { agx_skip("s3_two_tris_own pack not readable"); return; }
    mark_vp(&f);
    two_vp(&f);
    for (uint32_t d = 0; d < f.sc->ndraws; d++)
        f.sc->draws[d].nvp = 1;
    CHECK_EQ(build(&f, &img, why, sizeof why), 0);
    CHECK(expect_entry(&img, 1, 0x00000020, 0x00000040));
    CHECK(expect_entry(&img, 2, 0x00000000, 0x00000000));
    agx_g1_image_free(&img);
    fx_close(&f);
    /* a plain pipeline (no viewport select): the scene's second viewport is never read, the words are those of the scene without it */
    if (fx_open(&f)) return;
    CHECK_EQ(build(&f, &a, why, sizeof why), 0);
    two_vp(&f);
    for (uint32_t d = 0; d < f.sc->ndraws; d++) {
        f.sc->draws[d].nvp = 1;
        f.sc->draws[d].vp[0] = f.sc->draws[d].viewport = f.fx.sc->draws[d].viewport;
    }
    CHECK_EQ(build(&f, &b, why, sizeof why), 0);
    CHECK(pool_equal(&a, &b));
    agx_g1_image_free(&a);
    agx_g1_image_free(&b);
    fx_close(&f);
}

/* the pipeline words (agx_pipe_derive): g10_vp_psread outputs 6 = 4 + 1 flat + 1 select, PppFs unk_4 0x1000040 only when the pixel program reads the index (g8_viewports: 0x1000000) */
TEST(geo4_pipe_words_follow_g10_vp_psread)
{
    agx_pipe_in in;
    agx_pipe_out out;
    char why[300];

    memset(&in, 0, sizeof in);
    in.vs_record_size = in.fs_record_size = 320;
    in.vs_nouts = 6;
    in.vs_vpslot = 1;
    in.fs_vpread = 1;
    in.fs_nvarying = 1;
    in.fs_varying[0].slot = 1; in.fs_varying[0].location = 30; in.fs_varying[0].component = 0; in.fs_varying[0].mode = 1; in.fs_varying[0].cf = 0;
    in.fs_nouts = 1;
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.vs_outputs_word, 0x606u);
    CHECK_EQ(out.fs_w4, 0x1000040u);
    CHECK_EQ(out.vs_vpslot, 1u);
    CHECK_EQ(out.flat_comps, 1u);
    CHECK_EQ(out.smooth_comps, 0u);
    in.fs_vpread = 0;
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.fs_w4, 0x1000000u);
    in.vs_vpslot = 0; in.fs_vpread = 1;                                          /* no select: the read flag is ignored, the word is the plain one */
    in.vs_nouts = 5;
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.fs_w4, 0x1000000u);
    CHECK_EQ(out.vs_vpslot, 0u);
    in.vs_vpslot = 1; in.vs_nouts = 4;                                          /* the select needs its output */
    CHECK(agx_pipe_derive(&in, &out, why, sizeof why) != 0);
}
