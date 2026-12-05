// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* CAPIMPL3 (CAPIMPL3.md): the two PSUAV forms of G4DEC 8 against the capture words (data/capimpl3_cap.h, tools/agxpacks/make-capimpl3-data.py).
 * P2: the pass with no colour target and no depth (g4_psuav_noatt), built from its pack (tools/agxpacks/make-view-pack.py ... noatt -> AGXUMD_BATCH_DIR/packs/s4_g4_psuav_noatt.pack; SKIP without it).
 * P3: the fragment RW texture binding of g4_psuav_tex (read states, write states, samplers at D5 + 0xba0 / + 0xbe0 / + 0xc20). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_gg.h"
#include "scene_drive.h"
#include "agxumd_gen1.h"
#include "agxumd_pipe.h"
#include "agxumd_rtc.h"
#include "agx_render_replay.h"
#include "data/capimpl3_cap.h"

#define BATCH_DEFAULT "./scratch/agxgen/s3"

static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b = NULL;
    long n;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = (uint8_t *)malloc(n ? (size_t)n : 1);
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) {
        free(b);
        b = NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return b;
}

static int rd_zero(void *u, uint64_t va, size_t len, void *out) { (void)u; (void)va; memset(out, 0, len); return 0; }
static uint32_t ld32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t uw(const agx_g1_image *img, uint32_t off) { return ld32(img->user + off); }

#define NOATT_ON (AGX_GG_DEFAULT)
#define NOATT_OFF (AGX_GG_DEFAULT)

/* the s3 batch's single triangle with no colour target and no depth, viewport 64 x 64 (the capture's renderTargetWidth / Height); 99 = pack not readable */
static int build_noatt_in(uint64_t gg, int viewport, const agx_pipe_in *in, agx_g1_image *img, char *why, size_t wl)
{
    char path[1024];
    const char *d = getenv("AGXUMD_BATCH_DIR");
    uint8_t *packb;
    size_t pl = 0;
    s3_scene_def def = s3_scenes[0];
    agx_front_config fc;
    sd_fixture fx;
    agx_progpack pp;
    agx_scene *sc;
    int rc;
    const uint64_t saved = agx_gg_bits();

    snprintf(path, sizeof path, "%s/packs/s4_g4_psuav_noatt.pack", d && *d ? d : BATCH_DEFAULT);
    packb = slurp(path, &pl);
    if (!packb)                                 /* CAPIMPL4: the pack is in the tree */
        packb = slurp("../../win/gpu/agxumd/m2/packs/s4_g4_psuav_noatt.pack", &pl);
    if (!packb)
        return 99;
    memset(&fc, 0, sizeof fc);
    memset(img, 0, sizeof *img);
    sd_load = 0;
    if (sd_open(&fx, &def, &fc, AGX_GEN1_RT_VA, 0) != 0) { free(packb); return 98; }
    if (agx_pp_open(&pp, packb, pl, why, wl) != 0) { sd_close(&fx); free(packb); return 97; }
    if (in) {                                   /* the derivation of the front: the compiled records' words on the template */
        agx_pipe_out out;

        if (agx_pipe_apply(&pp, in, &out, why, wl) != 0) { agx_pp_close(&pp); sd_close(&fx); free(packb); return 96; }
    }
    pp.fs_psuav = 1u | 4u;                      /* agx3c ps_uav of the capture's program: side effects, the late frame (no [[early_fragment_tests]]) */
    pp.fs_depth_out = 1;                        /* agx3c's late frame is the depth frame (ps_depth_out), as the derived pipeline of the front says */
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    sc->num_rt = 0;
    memset(&sc->rt[0], 0, sizeof sc->rt[0]);
    memset(&sc->depth, 0, sizeof sc->depth);
    sc->draws[0].has_viewport = viewport;
    sc->draws[0].viewport.x = sc->draws[0].viewport.y = 0.0f;
    sc->draws[0].viewport.w = sc->draws[0].viewport.h = 64.0f;
    sc->draws[0].viewport.zmin = 0.0f;
    sc->draws[0].viewport.zmax = 1.0f;
    agx_gg_set(gg);
    rc = agx_g1_build(&pp, sc, NULL, NULL, rd_zero, img, why, wl);
    agx_gg_set(saved);
    free(sc);
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
    return rc;
}

static int build_noatt(uint64_t gg, int viewport, agx_g1_image *img, char *why, size_t wl)
{
    return build_noatt_in(gg, viewport, NULL, img, why, wl);
}

TEST(capimpl3_noatt_pass_user_words_are_the_captures)
{
    agx_g1_image img = {0};
    char why[400] = "";
    uint32_t i, n = 0;
    int rc = build_noatt(NOATT_ON, 1, &img, why, sizeof why);

    if (rc == 99) { agx_skip("s4_g4_psuav_noatt.pack not readable (tools/agxpacks/make-view-pack.py ... noatt)"); return; }
    if (rc != 0)
        printf("      build: %s\n", why);
    CHECK_EQ(rc, 0);
    if (rc != 0)
        return;
    for (i = 0; i < 628; i++)
        if (uw(&img, 4 * i) != g4_psuav_noatt_ub[i] && i != 0x810 / 4) {
            printf("      user +0x%03x ours %08x capture %08x\n", 4 * i, uw(&img, 4 * i), g4_psuav_noatt_ub[i]);
            n++;
        }
    CHECK_EQ(n, 0);
    CHECK_EQ(uw(&img, 0x3c8), 0u);                                /* no ZLS */
    CHECK_EQ(uw(&img, 0x7d8), 0x00010000u);                       /* b2 only */
    CHECK_EQ(uw(&img, 0x820), 0u);                                /* process_tiles 0 */
    CHECK_EQ(uw(&img, 0x63c) >> 9 & 1u, 0u);
    CHECK_EQ(uw(&img, 0x644) >> 8 & 0xff, 1u);                    /* +0x645: side effects */
    {   /* D1: the no-colour attachment set and its tail (+0x301 .. +0x313) are the capture's bytes, addresses relative to the pool */
        const uint8_t *a = img.pool[15].data, *c = g4_psuav_noatt_d1;
        uint32_t o, bad = 0;

        CHECK(a != NULL);
        for (o = 0; a && o < 0x313; o += 4) {
            uint32_t x = ld32(a + o), y = ld32(c + o);

            if (o % 8 == 0 && ld32(c + o + 4) == 0x100u && (y & 0xffff0000u) == 0x00110000u)   /* a D1 pointer (capture D1 at 0x10000110000) */
                y = (uint32_t)(img.pool[15].va & 0xffffffffu) + (y & 0xffffu);
            if (x != y) {
                printf("      D1 +0x%03x ours %08x capture %08x\n", o, x, y);
                bad++;
            }
        }
        CHECK_EQ(bad, 0);
    }
    {   /* FR2 of the draw (R_STATE, header 0x02000062): Apple's late-frame words without a depth / stencil test (C: 44000200 07200000 07200000 00000000) */
        static const uint32_t fr2[4] = { 0x44000200u, 0x07200000u, 0x07200000u, 0u };
        const uint8_t *st = img.pool[5].data;
        uint32_t o, k, hits = 0;

        for (o = 0; st && o + 20 <= img.pool[5].size; o += 4)
            if (ld32(st + o) == 0x02000062u) {
                for (k = 0; k < 4 && ld32(st + o + 4 + 4 * k) == fr2[k]; k++)
                    ;
                if (k != 4)
                    printf("      FR2 at +0x%x: %08x %08x %08x %08x\n", o, ld32(st + o + 4), ld32(st + o + 8), ld32(st + o + 12), ld32(st + o + 16));
                hits += k == 4;
            }
        CHECK_EQ(hits, 1);
    }
    if (getenv("CAPIMPL3_POOLS"))
        for (i = 0; i < AGX_G1_NROLE; i++)
            if (img.pool[i].present)
                printf("      pool %u va %llx size %x\n", i, (unsigned long long)img.pool[i].va, (unsigned)img.pool[i].size);
    agx_g1_image_free(&img);
}

/* the front's derivation on the no-attachment template: a compiled pixel program with UAV stores and no colour output (agx3c ps_uav 5, the late frame = ps_depth_out) */
TEST(capimpl3_noatt_derived_pipeline_keeps_the_pass_words)
{
    agx_pipe_in in;
    agx_g1_image img = {0};
    char why[400] = "";
    uint32_t i, n = 0;
    int rc;

    memset(&in, 0, sizeof in);
    in.vs_record_size = in.fs_record_size = 320;
    in.vs_nouts = 4;
    in.props_valid = 1;
    in.vs_stack_bytes = 8;
    in.fs_psuav = 5;
    in.fs_depth_out = 1;
    in.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
    rc = build_noatt_in(NOATT_ON, 1, &in, &img, why, sizeof why);
    if (rc == 99) { agx_skip("s4_g4_psuav_noatt.pack not readable"); return; }
    if (rc != 0)
        printf("      build (%d): %s\n", rc, why);
    CHECK_EQ(rc, 0);
    if (rc != 0)
        return;
    for (i = 0; i < 628; i++)
        if (uw(&img, 4 * i) != g4_psuav_noatt_ub[i] && i != 0x810 / 4) {
            printf("      user +0x%03x ours %08x capture %08x\n", 4 * i, uw(&img, 4 * i), g4_psuav_noatt_ub[i]);
            n++;
        }
    printf("      %u user words differ from the capture (the compiled programs' words)\n", n);
    CHECK_EQ(uw(&img, 0x3c8), 0u);
    CHECK_EQ(uw(&img, 0x7d8), 0x00010000u);
    CHECK_EQ(uw(&img, 0x820), 0u);
    CHECK_EQ(uw(&img, 0x644) >> 8 & 0xff, 1u);
    agx_g1_image_free(&img);
}

