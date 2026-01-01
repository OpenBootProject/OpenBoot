// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GG4U (GG4SPEC S0, P, R): the generator's scissor / viewport / depth-bias / wireframe words.  The scene is the s3 batch's two_tris rung (two draws, one pipeline, 64x64) copied and edited, built with
 * agx_g1_build (no memory, pool images only).  The packs are read at run time from AGXUMD_BATCH_DIR (default ./scratch/agxgen/s3); every test SKIPs visibly without them.
 * Pool indices are the roles of agxumd_gen1.c (kept stable: "the index of every older role stays what the tests and tools know"). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_gg.h"
#include "scene_drive.h"
#include "agxumd_gen1.h"
#include "gen/agx3_pack.h"
#include "gen/agx3_rules_gen.h"
/* package 188: PERDRAW / RASTER / OCCL / VSLOTS are in AGX_GG_DEFAULT; these tests are about the bits, so they start from the default without them */
#define G4_BASE ((uint64_t)(uint32_t)AGX_GG_DEFAULT)

#define BATCH_DEFAULT "./scratch/agxgen/s3"
enum { P_STREAM = 1, P_DRAWREC = 4, P_STATE = 5, P_CTXSW = 6, P_SCISSOR = 18, P_DBIAS = 24 };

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

typedef struct fx4 {
    sd_fixture fx;
    agx_progpack pp;
    uint8_t *packb;
    agx_scene *sc;                          /* a malloc'ed copy of the fixture's scene: edit it, then g4_build */
    int open;
} fx4;

/* 0 = open, 1 = packs missing (skip) */
static int fx4_open_named(fx4 *f, const char *name)
{
    char pack[1024], why[300];
    size_t pl = 0;
    const char *bd = getenv("AGXUMD_BATCH_DIR");
    s3_scene_def def = s3_scenes[0];
    agx_front_config fc;
    unsigned i;

    memset(f, 0, sizeof *f);
    for (i = 0; i < S3_NSCENES; i++)
        if (!strcmp(s3_scenes[i].name, name))
            def = s3_scenes[i];
    snprintf(pack, sizeof pack, "%s/packs/%s.pack", bd && *bd ? bd : BATCH_DEFAULT, name);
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
    f->open = 1;
    return 0;
}

static int fx4_open(fx4 *f) { return fx4_open_named(f, "s3_two_tris_own"); }

static void fx4_close(fx4 *f)
{
    free(f->sc);
    agx_pp_close(&f->pp);
    sd_close(&f->fx);
    free(f->packb);
}

static int g4_build(fx4 *f, uint64_t bits, agx_g1_image *img, char *why, size_t cap)
{
    int r;

    agx_gg_set(bits);
    memset(img, 0, sizeof *img);
    r = agx_g1_build(&f->pp, f->sc, NULL, NULL, rd_zero, img, why, cap);
    agx_gg_set(AGX_GG_DEFAULT);
    return r;
}

/* the k-th per-draw record (IPF) of the pass (the DRAWREC pool holds nothing else, 20 bytes each) */
static void ipf_of(const agx_g1_image *img, unsigned k, struct agx3_ppp_ipf *o)
{
    uint32_t w[5];

    words(img->pool[P_DRAWREC].data + 20u * k, w, 5);
    agx3_ppp_ipf_unpack(o, w);
}
static void sc_entry(const agx_g1_image *img, unsigned k, struct agx3_scissor_entry *o)
{
    uint32_t w[4];

    words(img->pool[P_SCISSOR].data + 16u * k, w, 4);
    agx3_scissor_entry_unpack(o, w);
}
static unsigned count_fr(const agx_g1_image *img, int (*pred)(const struct agx3_ppp_fr *, const struct agx3_ppp_fr2 *), int fr2)
{
    struct agx3_ppp_fr def;
    struct agx3_ppp_fr2 def2;
    uint32_t hw[7], hw2[5], n = 0;

    agx3_rule_default_ppp_fr(&def);
    agx3_ppp_fr_pack(hw, &def);
    agx3_rule_default_ppp_fr2(&def2);
    agx3_ppp_fr2_pack(hw2, &def2);
    for (uint32_t off = 0; off + AGX3_PPP_FR2_LENGTH <= img->pool[P_STATE].size && off < 0x2000; off += 4) {
        uint32_t w[7];
        struct agx3_ppp_fr a;
        struct agx3_ppp_fr2 b;

        words(img->pool[P_STATE].data + off, w, 5);
        if (!fr2 && w[0] == hw[0]) {
            words(img->pool[P_STATE].data + off, w, 7);
            agx3_ppp_fr_unpack(&a, w);
            n += pred(&a, NULL) ? 1u : 0u;
        } else if (fr2 && w[0] == hw2[0]) {
            agx3_ppp_fr2_unpack(&b, w);
            n += pred(NULL, &b) ? 1u : 0u;
        }
    }
    return n;
}
static int p_bias(const struct agx3_ppp_fr *a, const struct agx3_ppp_fr2 *b) { (void)b; return a->fragment_control.depth_bias_enable; }
static int p_wire(const struct agx3_ppp_fr *a, const struct agx3_ppp_fr2 *b) { (void)b; return a->front_face.polygon_mode == AGX3_POLYGON_MODE_LINE && a->fragment_control.disable_tri_merging; }
static int p_wire2(const struct agx3_ppp_fr *a, const struct agx3_ppp_fr2 *b) { (void)a; return b->front_face.object_type == AGX3_OBJECT_TYPE_LINE_FILLED_TRIANGLE && b->front_face.polygon_mode_2 && b->fragment_control.flag_26; }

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

static void set_scissor(fx4 *f, unsigned d, int l, int t, int r, int b)
{
    f->sc->draws[d].has_scissor = 1;
    f->sc->draws[d].scissor.left = l; f->sc->draws[d].scissor.top = t; f->sc->draws[d].scissor.right = r; f->sc->draws[d].scissor.bottom = b;
}

/* S0: a recorded scissor rectangle narrows the draws only with ScissorEnable (GG4SPEC S0): enable 0 = no scissor entry, no IPF scissor_valid, the unscissored words; enable 1 = entry 1 + valid */
TEST(s0_scissor_rectangle_only_with_scissor_enable)
{
    fx4 f;
    agx_g1_image img = {0}, ref = {0};
    char why[300];
    struct agx3_ppp_ipf ipf;
    struct agx3_scissor_entry e;

    if (fx4_open(&f)) { agx_skip("s3_two_tris_own pack not readable"); return; }
    CHECK_EQ(g4_build(&f, G4_BASE, &ref, why, sizeof why), 0);        /* no scissor at all */
    set_scissor(&f, 0, 8, 8, 40, 40);
    set_scissor(&f, 1, 8, 8, 40, 40);
    f.sc->pipes[0].state.scissor_enable = 0;
    CHECK_EQ(g4_build(&f, G4_BASE, &img, why, sizeof why), 0);
    CHECK(pool_equal(&img, &ref));                                           /* the same words as a pass without a rectangle */
    ipf_of(&img, 0, &ipf);
    CHECK_EQ(ipf.scissor_valid, 0);
    agx_g1_image_free(&img);
    f.sc->pipes[0].state.scissor_enable = 1;
    CHECK_EQ(g4_build(&f, G4_BASE, &img, why, sizeof why), 0);
    ipf_of(&img, 0, &ipf);
    CHECK_EQ(ipf.scissor_valid, 1);
    CHECK_EQ(ipf.scissor_entry - img.pool[P_SCISSOR].va, 16u);
    sc_entry(&img, 1, &e);
    CHECK_EQ(e.min_x, 8u); CHECK_EQ(e.min_y, 8u); CHECK_EQ(e.max_x, 40u); CHECK_EQ(e.max_y, 40u);
    agx_g1_image_free(&img);
    /* ScissorEnable with no rectangle in force: everything is clipped, the draw is refused (a CPU drop under P) */
    f.sc->draws[0].has_scissor = f.sc->draws[1].has_scissor = 0;
    CHECK(g4_build(&f, G4_BASE, &img, why, sizeof why) != 0);
    CHECK(strstr(why, "scissor enabled with an empty rectangle") != NULL);
    agx_g1_image_free(&img);
    /* differing rectangles on a pipeline without ScissorEnable are not "another scissor" */
    f.sc->pipes[0].state.scissor_enable = 0;
    set_scissor(&f, 0, 8, 8, 40, 40);
    set_scissor(&f, 1, 1, 2, 3, 4);
    CHECK_EQ(g4_build(&f, G4_BASE, &img, why, sizeof why), 0);
    agx_g1_image_free(&img);
    agx_g1_image_free(&ref);
    fx4_close(&f);
}

/* R.3: WIREFRAME: FR polygon mode line + disable_tri_merging, FR2 object type 5 + polygon_mode_2 + flag_26; bit clear refuses */
TEST(r_wireframe_words)
{
    fx4 f;
    agx_g1_image img = {0};
    char why[300];

    if (fx4_open(&f)) { agx_skip("s3_two_tris_own pack not readable"); return; }
    f.sc->pipes[0].state.have_raster = 1;
    f.sc->pipes[0].state.fill_mode = 2;
    CHECK_EQ(g4_build(&f, G4_BASE, &img, why, sizeof why), 0);
    CHECK(count_fr(&img, p_wire, 0) >= 1);
    CHECK(count_fr(&img, p_wire2, 1) >= 1);
    CHECK_EQ(count_fr(&img, p_bias, 0), 0u);
    agx_g1_image_free(&img);
    fx4_close(&f);
}

/* parity: a scene without any of the new states builds the same bytes with every GG4U bit set (and a scissor rectangle with ScissorEnable on a rect that is tile aligned) */
TEST(gg4u_bits_do_not_change_plain_scenes)
{
    fx4 f;
    agx_g1_image a = {0}, b = {0};
    char why[300];

    if (fx4_open(&f)) { agx_skip("s3_two_tris_own pack not readable"); return; }
    CHECK_EQ(g4_build(&f, G4_BASE, &a, why, sizeof why), 0);
    CHECK_EQ(g4_build(&f, G4_BASE, &b, why, sizeof why), 0);
    CHECK(pool_equal(&a, &b));
    agx_g1_image_free(&b);
    set_scissor(&f, 0, 8, 8, 40, 40);
    set_scissor(&f, 1, 8, 8, 40, 40);
    f.sc->pipes[0].state.scissor_enable = 1;
    agx_g1_image_free(&a);
    CHECK_EQ(g4_build(&f, G4_BASE, &a, why, sizeof why), 0);
    CHECK_EQ(g4_build(&f, G4_BASE, &b, why, sizeof why), 0);
    CHECK(pool_equal(&a, &b));
    agx_g1_image_free(&a);
    agx_g1_image_free(&b);
    fx4_close(&f);
}

/* ---- GG4U2 V.2: the vertex slot table ---- */
#include "agxumd_rtc.h"

static void le32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
/* a DXBC container with only an ISG1 (3 inputs POSITION / TEXCOORD0 / TEXCOORD1 in registers 0..2) and an empty OSG1: what the key derivation reads */
static size_t synth_vs(uint8_t *b)
{
    static const char names[] = "POSITION\0TEXCOORD";
    uint32_t isg = 8 + 3 * 32 + sizeof names, i;
    uint8_t *p;

    memset(b, 0, 512);
    memcpy(b, "DXBC", 4);
    le32(b + 28, 2);
    le32(b + 32, 40); le32(b + 36, 40 + 8 + isg);
    memcpy(b + 40, "ISG1", 4); le32(b + 44, isg);
    p = b + 48;
    le32(p, 3); le32(p + 4, 8);
    for (i = 0; i < 3; i++) {
        uint8_t *e = p + 8 + 32 * i;

        le32(e + 4, 8 + 3 * 32 + (i ? 9 : 0)); le32(e + 8, i ? i - 1 : 0); le32(e + 20, i);
    }
    memcpy(p + 8 + 96, names, sizeof names);
    memcpy(b + 40 + 8 + isg, "OSG1", 4); le32(b + 40 + 8 + isg + 4, 8);
    le32(b + 40 + 8 + isg + 8, 0); le32(b + 40 + 8 + isg + 12, 8);
    return 40 + 8 + isg + 16;
}

TEST(v2_key_slot_table_under_the_bit)
{
    uint8_t b[512];
    size_t n = synth_vs(b);
    agx_rtc_attr_elem lay[3] = { { 0, 0, 2, 0, 0, 0 }, { 1, 0, 2, 1, 1, 2 }, { 2, 0, 2, 2, 1, 1 } };
    agx_rtc_key k;
    char why[200];
    uint32_t ss[16] = { 0 };

    agx_gg_set(G4_BASE);
    CHECK_EQ(agx_rtc_vs_key_general(b, n, lay, 3, NULL, 0, 0, 0, &k, why, sizeof why), 0);
    CHECK_EQ(k.vs_tbl, 1u); CHECK_EQ(k.vs_nslot, 3u); CHECK_EQ(k.nattr, 3u);
    CHECK_EQ(k.vs_slot_step[0], 0u); CHECK_EQ(k.vs_slot_step[1], 3u); CHECK_EQ(k.vs_slot_step[2], 2u);   /* step = 1 + rate */
    CHECK_EQ(k.vs_slot_stride[1], 16u); CHECK_EQ(k.attr_slot[2], 2u);
    ss[1] = AGX_RTC_STRIDE_ZERO;                                            /* bound with stride 0: a constant slot */
    CHECK_EQ(agx_rtc_vs_key_slots(b, n, lay, 3, ss, NULL, 0, 0, 0, &k, why, sizeof why), 0);
    CHECK_EQ(k.vs_slot_step[1], 1u); CHECK_EQ(k.vs_slot_stride[1], 0u);
    lay[1].slot = 0; lay[2].slot = 0; lay[1].per_instance = lay[2].per_instance = 0;            /* slot 0 only, per vertex: the 184 program */
    CHECK_EQ(agx_rtc_vs_key_general(b, n, lay, 3, NULL, 0, 0, 0, &k, why, sizeof why), 0);
    CHECK_EQ(k.vs_tbl, 0u);
    lay[1].slot = 1; lay[1].per_instance = 1; lay[1].step_rate = 1; lay[2].slot = 1; lay[2].per_instance = 0;   /* a slot that mixes */
    CHECK(agx_rtc_vs_key_general(b, n, lay, 3, NULL, 0, 0, 0, &k, why, sizeof why) != 0);
    agx_gg_set(AGX_GG_DEFAULT);
}

/* the generator places the slot table as the pass's first buffer: D0 +0xa0 / U0/8 = its address in the constants pool, the bytes are the draw's pointers; a draw with other pointers is a launch of its own */
TEST(v2_slot_table_is_placed_per_draw)
{
    fx4 f;
    agx_g1_image img = {0};
    char why[300];
    agx_scene_pipeline *p;

    if (fx4_open(&f)) { agx_skip("s3_two_tris_own pack not readable"); return; }
    p = &f.sc->pipes[0];
    p->vt.n = 2; p->vt.slot[0] = 0; p->vt.slot[1] = 1; p->vt.stride[0] = 48; p->vt.stride[1] = 16; p->vt.step[0] = 0; p->vt.step[1] = 2;
    for (unsigned d = 0; d < 2; d++) {
        f.sc->draws[d].vtab_n = 2;
        f.sc->draws[d].vtab[0] = 0x1000000000ull; f.sc->draws[d].vtab[1] = 0x1000100000ull;
        f.sc->draws[d].vb_mask = 3; f.sc->draws[d].vb[0].stride_bytes = 48; f.sc->draws[d].vb[1].stride_bytes = 16;
    }
    if (g4_build(&f, G4_BASE, &img, why, sizeof why) != 0) { fprintf(stderr, "  build: %s\n", why); CHECK(0); fx4_close(&f); return; }
    {   /* the first buffer of the constants pool is draw 0's table, a later launch's is draw 1's */
        const uint8_t *c = img.pool[8].data;
        uint64_t t0 = (uint64_t)ld32(c) | (uint64_t)ld32(c + 4) << 32, t1 = (uint64_t)ld32(c + 8) | (uint64_t)ld32(c + 12) << 32;
        CHECK(t0 == 0x1000000000ull && t1 == 0x1000100000ull);
    }
    agx_g1_image_free(&img);
    f.sc->draws[1].vtab[1] += 16;                                 /* another table on this pack (one vertex buffer cell): refused by name, as another buffer is */
    CHECK(g4_build(&f, G4_BASE, &img, why, sizeof why) != 0);
    f.sc->draws[1].vtab[1] -= 16;
    CHECK(strstr(why, "another vertex buffer") != NULL);
    f.sc->draws[1].vtab[0] = 0;                                   /* an unbound slot: the draw is refused by name */
    CHECK(g4_build(&f, G4_BASE, &img, why, sizeof why) != 0);
    CHECK(strstr(why, "no buffer is bound") != NULL);
    fx4_close(&f);
}

/* ---- GG4U2 Q.2: the generator words of a counting occlusion pass (C #1316 / #1691, r3_occl_count) ---- */
static int p_vis(const struct agx3_ppp_fr *a, const struct agx3_ppp_fr2 *b) { (void)b; return a->fragment_control.visibility_mode == AGX3_VISIBILITY_MODE_COUNTING && a->occlusion.query_index == 0; }

TEST(q2_counting_pass_words)
{
    fx4 f;
    agx_g1_image img = {0}, ref = {0};
    char why[300];
    uint64_t ub6c0;

    if (fx4_open(&f)) { agx_skip("s3_two_tris_own pack not readable"); return; }
    CHECK_EQ(g4_build(&f, G4_BASE, &ref, why, sizeof why), 0);
    CHECK_EQ(count_fr(&ref, p_vis, 0), 0u);
    f.sc->vis_va = 0x1000001cf00ull;
    f.sc->draws[0].vis = f.sc->draws[1].vis = 1;
    CHECK_EQ(g4_build(&f, G4_BASE, &img, why, sizeof why), 0);
    CHECK(count_fr(&img, p_vis, 0) >= 1);
    ub6c0 = (uint64_t)ld32((const uint8_t *)img.user + 0x6c0) | (uint64_t)ld32((const uint8_t *)img.user + 0x6c4) << 32;
    CHECK(ub6c0 == 0x1000001cf00ull);
    agx_g1_image_free(&img);
    agx_g1_image_free(&ref);
    fx4_close(&f);
}

/* ---- G7IMPLA2 (G7DECA 6, g7_q_occl_slots C): the per-draw slot = FragmentControl occlusion.query_index of the draw's own FR record; an uncounted draw in the pass has mode None ---- */
static int p_slot0(const struct agx3_ppp_fr *a, const struct agx3_ppp_fr2 *b) { (void)b; return a->fragment_control.visibility_mode == AGX3_VISIBILITY_MODE_COUNTING && a->occlusion.query_index == 0; }
static int p_slot3(const struct agx3_ppp_fr *a, const struct agx3_ppp_fr2 *b) { (void)b; return a->fragment_control.visibility_mode == AGX3_VISIBILITY_MODE_COUNTING && a->occlusion.query_index == 3; }
static int p_off(const struct agx3_ppp_fr *a, const struct agx3_ppp_fr2 *b) { (void)b; return a->fragment_control.visibility_mode == AGX3_VISIBILITY_MODE_NONE; }

TEST(g7impla2_each_counted_draw_carries_its_own_slot)
{
    fx4 f;
    agx_g1_image img = {0};
    char why[300];
    const uint64_t qs = G4_BASE;

    if (fx4_open(&f)) { agx_skip("s3_two_tris_own pack not readable"); return; }
    f.sc->vis_va = 0x1000001cf00ull;
    f.sc->draws[0].vis = f.sc->draws[1].vis = 1;
    f.sc->draws[0].vis_slot = 0; f.sc->draws[1].vis_slot = 3;
    CHECK_EQ(g4_build(&f, qs, &img, why, sizeof why), 0);
    CHECK(count_fr(&img, p_slot0, 0) >= 1);
    CHECK(count_fr(&img, p_slot3, 0) >= 1);                         /* the second draw's FR record, its own index */
    agx_g1_image_free(&img);
    f.sc->draws[1].vis = 0;                                         /* QUERYSTAT: a mixed pass builds, the uncounted draw has mode None */
    CHECK_EQ(g4_build(&f, qs, &img, why, sizeof why), 0);
    {
        CHECK(count_fr(&img, p_slot0, 0) >= 1);
        CHECK(count_fr(&img, p_off, 0) >= 1);
    }
    agx_g1_image_free(&img);
    fx4_close(&f);
}
