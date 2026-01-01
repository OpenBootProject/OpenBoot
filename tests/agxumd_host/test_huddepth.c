// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* CSM11 HUDDEPTH: a depth-off pipeline in a pass with a depth target takes the pack of the class without the depth bit.
 * Reference: sdk_cascadedshadowmaps11 UMD log (p215-p217): "no program pack of the pass's class for pipeline ... class tried 15 ... registered class mask 0x313"
 * (the HUD pair has depth off, the pass has the scene's DSV).  The s3_depth_a_own rung (pass with a depth Clear, want class 2) is built with the colour-only s3_two_tris_own pack (class 0) registered; the pipeline's depth state is switched off for the bit-on build.  Packs are read from AGXUMD_BATCH_DIR (default ./scratch/agxgen/s3); SKIP without them. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_gg.h"
#include "scene_drive.h"
#include "agxumd_gen1.h"
#include "agx_render_replay.h"
#include "agxumd_kmt_fake.h"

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

static const agx_scene_pipeline *lookup(void *u, uint32_t id) { return agx_front_pso_find((const agx_front *)u, id); }

/* returns -1 packs absent, else the pass rc; why gets the generator's reason */
static int build(uint64_t bits, int depth_off, char *why, size_t wl)
{
    char path[1024];
    sd_fixture fx;
    agx_front_config fc;
    agx_gen1 *g1;
    const s3_scene_def *def = NULL;
    uint8_t *packb, blob[AGX_SUBMIT_SIZE(1)];
    size_t pl = 0, size = 0;
    const char *dir = getenv("AGXUMD_BATCH_DIR");
    int err = 0, rc, gst = 0;
    uint32_t i;

    for (i = 0; i < S3_NSCENES; i++)
        if (!strcmp(s3_scenes[i].name, "s3_depth_a_own"))
            def = &s3_scenes[i];
    snprintf(path, sizeof path, "%s/packs/s3_two_tris_own.pack", dir && *dir ? dir : "./scratch/agxgen/s3");
    packb = def ? slurp(path, &pl) : NULL;
    if (!packb)
        return -1;
    agx_gg_set(bits);
    memset(&sd_depth, 0, sizeof sd_depth);
    if (depth_off) {
        sd_depth.on = 1;
        for (i = 0; i < 4; i++) { sd_depth.enable[i] = 0; sd_depth.write[i] = 1; sd_depth.func[i] = 2; }
    }
    memset(&fc, 0, sizeof fc);
    if (sd_open(&fx, def, &fc, AGX_GEN1_RT_VA, AGX_GEN1_DEPTH_VA)) {
        free(packb);
        agx_gg_set(AGX_GG_DEFAULT);
        return -99;
    }
    g1 = agx_gen1_create(fx.k, NULL, &err);
    agx_gen1_set_pso_lookup(g1, lookup, fx.front);
    rc = agx_gen1_add_pack(g1, fx.svs.key, fx.sps.key, packb, pl);   /* the colour-only template: its own class is 0, the pass wants class 2 */
    if (rc == 0) {
        agx_gen1_register_buffer(g1, &fx.heap);
        rc = agx_submit_from_cl(&fx.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &gst);
    } else {
        rc = -98;
    }
    snprintf(why, wl, "%s", agx_gen1_reason(g1));
    agx_gen1_destroy(g1);
    sd_close(&fx);
    free(packb);
    memset(&sd_depth, 0, sizeof sd_depth);
    agx_gg_set(AGX_GG_DEFAULT);
    return rc;
}

TEST(huddepth_bit_clear_refuses_a_depth_off_pipeline_in_a_depth_pass)
{
    char why[600];
    int r = build(AGX_GG_DEFAULT & ~AGX_GG_HUDDEPTH, 1, why, sizeof why);

    if (r == -1) { agx_skip("s3 pack not readable"); return; }
    CHECK(r != 0);
    CHECK(strstr(why, "no program pack of the pass's class") != NULL);
}

TEST(huddepth_bit_serves_a_depth_off_pipeline_from_the_class_without_depth)
{
    char why[600];
    int r = build(AGX_GG_DEFAULT | AGX_GG_HUDDEPTH, 1, why, sizeof why);

    if (r == -1) { agx_skip("s3 pack not readable"); return; }
    CHECK_EQ(r, 0);
    CHECK(strstr(why, "no program pack") == NULL);
}

TEST(huddepth_bit_keeps_the_refusal_for_a_pipeline_that_tests_depth)
{
    char why[600];
    int r = build(AGX_GG_DEFAULT | AGX_GG_HUDDEPTH, 0, why, sizeof why);

    if (r == -1) { agx_skip("s3 pack not readable"); return; }
    CHECK(r != 0);
    CHECK(strstr(why, "no program pack of the pass's class") != NULL);
}

TEST(huddepth_predicate_needs_the_bit_a_depth_class_no_msaa_and_depth_off)
{
    agx_scene_pipeline p;

    memset(&p, 0, sizeof p);
    p.state.have_depth = 1;
    agx_gg_set(AGX_GG_DEFAULT | AGX_GG_HUDDEPTH);
    CHECK_EQ(agx_gen1_hud_depth_off(&p, 15), 1);
    CHECK_EQ(agx_gen1_hud_depth_off(&p, 13), 0);            /* no depth bit */
    CHECK_EQ(agx_gen1_hud_depth_off(&p, 2 | 64), 0);        /* MSAA stays out (R11) */
    p.state.depth_write = 1;                                /* DepthEnable FALSE ignores the write mask (the HUD of cascadedshadowmaps11: enable 0, write ALL) */
    CHECK_EQ(agx_gen1_hud_depth_off(&p, 15), 1);
    p.state.depth_enable = 1;
    CHECK_EQ(agx_gen1_hud_depth_off(&p, 15), 0);
    p.state.depth_enable = 0; p.state.stencil_enable = 1;
    CHECK_EQ(agx_gen1_hud_depth_off(&p, 15), 0);
    p.state.stencil_enable = 0; p.state.have_depth = 0;     /* no state object: the D3D default tests depth */
    CHECK_EQ(agx_gen1_hud_depth_off(&p, 15), 0);
    p.state.have_depth = 1;
    agx_gg_set(AGX_GG_DEFAULT & ~AGX_GG_HUDDEPTH);
    CHECK_EQ(agx_gen1_hud_depth_off(&p, 15), 0);
    agx_gg_set(AGX_GG_DEFAULT);
}
