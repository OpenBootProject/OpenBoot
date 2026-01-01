// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* PACKS (PACKS.md): the capture-derived Load packs of the 2026-11-27 g4 / g5 trip and the generator forms that use them, against the capture words (data/packs_cap.h, tools/agxpacks/make-test-data.py).
 * G3: g4_mrt2_d32_ld (2 x RGBA8 Load + D32 Load, class bit 512, behind AGX_GG_GENGAP | MRT | ZLOAD); R3: g5_rtv_slice_load / g5_rtv_3d_load (class bits 1024 / 2048, behind AGX_GG_RTVIEW).
 * The packs are read at run time from AGXUMD_BATCH_DIR/packs (tools/agxpacks/make-view-pack.py writes s4_*.pack); every test SKIPs visibly without them. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_gg.h"
#include "agxumd_fmt_hw.h"
#include "gen/agx3_rules_gen.h"
#include "gen/agx3_desc_pack.h"
#include "scene_drive.h"
#include "agxumd_gen1.h"
#include "agxumd_d3d11.h"
#include "agxumd_rtview.h"
#include "agxumd_layout.h"
#include "agxumd_fmt.h"
#include "agx_render_replay.h"
#include "data/packs_cap.h"

#define BATCH_DEFAULT "./scratch/agxgen/s3"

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

/* a state compared by every field but base / tag (the capture's addresses are its own) */
static int __attribute__((unused)) state_eq(const uint8_t *a, const uint8_t *b, int write)
{
    uint32_t wa[8], wb[8], ra[8], rb[8], i;

    for (i = 0; i < 8; i++) {
        wa[i] = ld32(a + 4 * i);
        wb[i] = ld32(b + 4 * i);
    }
    if (write) {
        struct agx3_tex_state_write x, y;

        agx3_tex_state_write_unpack(&x, wa);
        agx3_tex_state_write_unpack(&y, wb);
        if (y.type == AGX3_TEX_TYPE_TEX3_D && x.type != AGX3_TEX_TYPE_TEX3_D)
            y.type = x.type;                                /* RTV3DTYPE2D (retired, GGRETIRE3): the plane of a 3-D target keeps the 2-D type; the capture has Tex3D */
        x.base = x.tag = y.base = y.tag = 0;
        agx3_tex_state_write_pack(ra, &x);
        agx3_tex_state_write_pack(rb, &y);
    } else {
        struct agx3_tex_state_read x, y;

        agx3_tex_state_read_unpack(&x, wa);
        agx3_tex_state_read_unpack(&y, wb);
        x.base = x.tag = y.base = y.tag = 0;
        agx3_tex_state_read_pack(ra, &x);
        agx3_tex_state_read_pack(rb, &y);
    }
    if (memcmp(ra, rb, 32)) {
        for (i = 0; i < 8; i++)
            if (ra[i] != rb[i])
                printf("      state word %u ours %08x capture %08x\n", i, ra[i], rb[i]);
        return 0;
    }
    return 1;
}

static uint8_t *load_pack(const char *name, size_t *len)
{
    char path[1024];
    const char *d = getenv("AGXUMD_BATCH_DIR");

    snprintf(path, sizeof path, "%s/packs/%s.pack", d && *d ? d : BATCH_DEFAULT, name);
    return slurp(path, len);
}

enum { K_MRT2, K_SLICE, K_3D };

/* one build of the pass of case k through its pack; the scene is the s3 batch's single triangle with the colour targets, depth and view of the case.  99 = pack not readable */
static int build_case(int k, uint64_t gg, agx_g1_image *img, char *why, size_t wl)
{
    static const char *const pn[3] = { "s4_g4_mrt2_d32_ld", "s4_g5_rtv_slice_load", "s4_g5_rtv_3d_load" };
    uint8_t *packb;
    size_t pl = 0;
    s3_scene_def def = s3_scenes[0];
    agx_front_config fc;
    sd_fixture fx;
    agx_progpack pp;
    agx_scene *sc;
    int rc;
    const uint64_t saved = agx_gg_bits();

    packb = load_pack(pn[k], &pl);
    if (!packb)
        return 99;
    memset(&fc, 0, sizeof fc);
    memset(img, 0, sizeof *img);
    sd_load = 0;
    rc = sd_open(&fx, &def, &fc, AGX_GEN1_RT_VA, 0);
    if (rc != 0) { free(packb); return 98; }
    if (agx_pp_open(&pp, packb, pl, why, wl) != 0) { sd_close(&fx); free(packb); return 97; }
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    sc->rt[0].load_action = AGX_SCENE_LOAD;
    if (k == K_MRT2) {
        agx_gen1_zls zl;

        (void)agx_gen1_zls_size(40u, 64, 64, &zl);
        sc->num_rt = 2;
        sc->rt[1] = sc->rt[0];
        sc->rt[1].gpu_va = sc->rt[0].gpu_va + 0x10000;
        memset(&sc->depth, 0, sizeof sc->depth);
        sc->depth.present = 1;
        sc->depth.gpu_va = sc->rt[0].gpu_va + 0x20000;   /* the capture: targets at 0x80000 / 0x90000, depth at 0xa0000 */
        sc->depth.size_bytes = zl.alloc;
        sc->depth.width = sc->depth.height = 64;
        sc->depth.dxgi_format = 40u;
        sc->depth.layout = AGX_LAYOUT_COMPRESSED;
        sc->depth.resource_id = 7;
        sc->depth.depth_load = AGX_SCENE_LOAD;
        sc->depth.stencil_load = AGX_SCENE_CLEAR;
        sc->depth.clear_depth = 1.0f;
    } else {
        agx_rtview *rv = &sc->rt[0].rtv;
        const agx_gen1_rtfmt *rf = agx_gen1_rt_format(28);

        (void)rf;
        memset(rv, 0, sizeof *rv);
        /* g5_rtv_slice_load: slice 3 of a 32x32 array of 6; g5_rtv_3d_load: plane 2 of 32x32x4 (RGBA8) */
        agx_gg_set(gg);
        if (agx_rtview_make(k == K_SLICE ? AGX_D11_DIM_TEX2D : AGX_D11_DIM_TEX3D, 32, 32, k == K_SLICE ? 6 : 4, 1, agx_fmt_get(28), 0, k == K_SLICE ? 3 : 2, rv) != 0) {
            agx_gg_set(saved);
            snprintf(why, wl, "agx_rtview_make");
            sd_close(&fx); free(packb); free(sc); return 96;
        }
        rv->on = 1;
        sc->rt[0].width = sc->rt[0].height = 32;
        sc->rt[0].size_bytes = rv->alloc_bytes;
        sc->rt[0].layout = AGX_LAYOUT_COMPRESSED;
        memset(&sc->depth, 0, sizeof sc->depth);
    }
    agx_gg_set(gg);
    rc = agx_g1_build(&pp, sc, NULL, NULL, rd_zero, img, why, wl);
    agx_gg_set(saved);
    free(sc);
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
    return rc;
}

#define MRTON AGX_GG_DEFAULT

static uint32_t uw(const agx_g1_image *img, uint32_t off) { return ld32(img->user + off); }

TEST(packs_g3_mrt2_load_depth_load)
{
    agx_g1_image img = {0};
    char why[400] = "";
    uint32_t i, n = 0;
    int rc = build_case(K_MRT2, MRTON, &img, why, sizeof why);

    if (rc == 99) { agx_skip("s4_g4_mrt2_d32_ld.pack not readable (tools/agxpacks/make-view-pack.py)"); return; }
    if (rc != 0)
        printf("      build: %s\n", why);
    CHECK_EQ(rc, 0);
    if (rc != 0)
        return;
    for (i = 0; i < 628; i++)
        if (uw(&img, 4 * i) != g4_mrt2_d32_ld_ub[i] && i != 0x810 / 4 && i != 0x830 / 4) {   /* the pass id; the scene block's place in the constants heap (the capture's app buffers) */
            printf("      user +0x%03x ours %08x capture %08x\n", 4 * i, uw(&img, 4 * i), g4_mrt2_d32_ld_ub[i]);
            n++;
        }
    CHECK_EQ(n, 0);
    CHECK_EQ(uw(&img, 0x3c8), 0x00088044u);                      /* Z Load + store + tag bits (K1 allows it) */
    CHECK_EQ(uw(&img, 0x7d8), 0x01010000u);
    CHECK_EQ(uw(&img, 0x820), 0u);
    CHECK_EQ(uw(&img, 0x644) >> 8 & 0xff, 1u);                   /* +0x645 */
    {   /* the ATT pool (D1): compact set A with both read states at +0x20 / +0x40, the two-target store set of eot_a at +0xe0 (write states +0x100 / +0x120), the partial end-of-tile block at +0x160 */
        const uint8_t *a = img.pool[15].data, *c = g4_mrt2_d32_ld_att;

        CHECK(a != NULL);
        if (a) {
            CHECK(state_eq(a + 0x20, c + 0x20, 0));
            CHECK(state_eq(a + 0x40, c + 0x40, 0));
            CHECK(memcmp(a + 0x60, c + 0x60, 0x70) == 0);              /* the samplers and the unit pattern of both targets */
            CHECK(memcmp(a + 0xe8, c + 0xe8, 24) == 0);                /* the store set's head words */
            CHECK(state_eq(a + 0x100, c + 0x100, 1));
            CHECK(state_eq(a + 0x120, c + 0x120, 1));
            CHECK(memcmp(a + 0x140, c + 0x140, 12) == 0);              /* 0, ffffffff, 4 */
            CHECK_EQ(ld32(a + 0x20 + 0x14), ld32(c + 0x20 + 0x14));
        }
    }
    agx_g1_image_free(&img);
}

/* R3 (G4DEC 5b, g5_rtv_slice_load / g5_rtv_3d_load C): the Load pass into a slice of an array / a plane of a 3-D texture runs Apple's own programs and reads the whole allocation (Tex2DArray / Tex3D, tag plane at data_total) */
static void view_case(int k, const uint32_t *cub, const uint8_t *catt, uint32_t read_w0, uint32_t write_off)
{
    agx_g1_image img = {0};
    char why[400] = "";
    uint32_t i, n = 0;
    int rc = build_case(k, AGX_GG_DEFAULT /* RTV3DTYPE2D (retired) keeps the 2-D state type; the capture has the Tex3D one */, &img, why, sizeof why);

    if (rc == 99) { agx_skip("s4_g5_rtv_*_load.pack not readable (tools/agxpacks/make-view-pack.py)"); return; }
    if (rc != 0)
        printf("      build: %s\n", why);
    CHECK_EQ(rc, 0);
    if (rc != 0)
        return;
    for (i = 0; i < 628; i++)
        if (uw(&img, 4 * i) != cub[i] && i != 0x810 / 4) {                  /* the pass id */
            if ((i == 0x370 / 4 || i == 0x6e8 / 4) && uw(&img, 4 * i) == 0 && cub[i] == 0x40)
                continue;                                                   /* the first-use bit of the background words (0x40): the slice capture is the first pass of its process (P9HANG round 8 knob) */
            printf("      user +0x%03x ours %08x capture %08x\n", 4 * i, uw(&img, 4 * i), cub[i]);
            n++;
        }
    CHECK_EQ(n, 0);
    {
        const uint8_t *a = img.pool[15].data;

        CHECK(a != NULL);
        if (a) {
            CHECK(state_eq(a + 0x20, catt + 0x20, 0));
            CHECK_EQ(ld32(a + 0x20), read_w0);
            CHECK(state_eq(a + write_off, catt + write_off, 1));
        }
    }
    agx_g1_image_free(&img);
}

TEST(packs_r3_slice_load)
{
    view_case(K_SLICE, g5_rtv_slice_load_ub, g5_rtv_slice_load_att, 0xf6880a23u, 0xc0);
}

TEST(packs_r3_3d_load)
{
    view_case(K_3D, g5_rtv_3d_load_ub, g5_rtv_3d_load_att, 0xf6880a25u, 0xc0);
}

TEST(packs_pack_class_comes_from_the_key)
{
    static const char *const pn[3] = { "s4_g4_mrt2_d32_ld", "s4_g5_rtv_slice_load", "s4_g5_rtv_3d_load" };
    static const uint32_t want[3] = { 512, 1024, 2048 };
    int err = 0, k;
    sd_fixture fx;
    agx_front_config fc;
    s3_scene_def def = s3_scenes[0];
    agx_gen1 *g1;

    memset(&fc, 0, sizeof fc);
    if (sd_open(&fx, &def, &fc, AGX_GEN1_RT_VA, 0)) { agx_skip("sd_open"); return; }
    g1 = agx_gen1_create(fx.k, NULL, &err);
    for (k = 0; k < 3; k++) {
        size_t pl = 0;
        uint8_t *b = load_pack(pn[k], &pl);

        if (!b) { agx_skip("s4_*.pack not readable (tools/agxpacks/make-view-pack.py)"); break; }
        CHECK_EQ(agx_gen1_pack_view_classes(g1, 1000 + (uint64_t)k, 2000 + (uint64_t)k), 0u);
        CHECK_EQ(agx_gen1_add_pack(g1, 1000 + (uint64_t)k, 2000 + (uint64_t)k, b, pl), 0);
        CHECK_EQ(agx_gen1_pack_view_classes(g1, 1000 + (uint64_t)k, 2000 + (uint64_t)k), want[k]);
        free(b);
    }
    agx_gen1_destroy(g1);
    sd_close(&fx);
}

/* a view pack serves only the shape it was made for: the slice pack on a 3-D plane is refused with the reason */
TEST(packs_view_pack_of_the_wrong_shape_is_refused)
{
    agx_g1_image img = {0};
    char why[400] = "";
    size_t pl = 0;
    uint8_t *b = load_pack("s4_g5_rtv_slice_load", &pl);
    agx_progpack pp;
    agx_scene *sc;
    s3_scene_def def = s3_scenes[0];
    agx_front_config fc;
    sd_fixture fx;
    int rc;
    agx_rtview *rv;

    if (!b) { agx_skip("s4_g5_rtv_slice_load.pack not readable"); return; }
    memset(&fc, 0, sizeof fc);
    memset(&img, 0, sizeof img);
    CHECK_EQ(sd_open(&fx, &def, &fc, AGX_GEN1_RT_VA, 0), 0);
    CHECK_EQ(agx_pp_open(&pp, b, pl, why, sizeof why), 0);
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    sc->rt[0].load_action = AGX_SCENE_LOAD;
    rv = &sc->rt[0].rtv;
    memset(rv, 0, sizeof *rv);
    agx_gg_set(AGX_GG_DEFAULT);
    CHECK_EQ(agx_rtview_make(AGX_D11_DIM_TEX3D, 32, 32, 4, 1, agx_fmt_get(28), 0, 2, rv), 0);
    rv->on = 1;
    sc->rt[0].width = sc->rt[0].height = 32;
    sc->rt[0].size_bytes = rv->alloc_bytes;
    rc = agx_g1_build(&pp, sc, NULL, NULL, rd_zero, &img, why, sizeof why);
    agx_gg_set(AGX_GG_DEFAULT);
    CHECK(rc != 0);
    CHECK(strstr(why, "capture-derived form") != NULL);
    free(sc);
    agx_pp_close(&pp);
    sd_close(&fx);
    free(b);
}
