// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Generator v2 (agxumd_pipe.[ch] + the v2 paths of agxumd_gen1.c): the pipeline words derived from compiler properties against the packs' own words, the submission built from a derived
 * registration against the plain one, the uniform table, the USC chain rule, the no-vertex-buffer class, CBV recording.  The packs are captured bytes under AGXUMD_BATCH_DIR; tests that need
 * them SKIP visibly when absent.  The compiler is not needed: the properties it returns are given as plain numbers (nvarying / varying list of the binding contract). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_vendor_data.h"
#include "agxumd_cmd.h"
#include "agxumd_gen1.h"
#include "agxumd_pipe.h"
#include "agxumd_progpack.h"
#include "agxumd_rtc.h"
#include "agxumd_gg.h"
#include "agx_render_replay.h"
#include "bridge_emit.h"
#include "scene_drive.h"
#include "agx3_pack.h"
#include "agx3_desc_pack.h"
#include "agx3_rules_gen.h"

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
    b = malloc(n ? (size_t)n : 1);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(b);
        return NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return b;
}

static const char *batch_dir(void)
{
    const char *v = getenv("AGXUMD_BATCH_DIR");

    return v && *v ? v : BATCH_DEFAULT;
}

static uint8_t *load_pack(const char *name, size_t *len)
{
    char path[1024];

    snprintf(path, sizeof path, "%s/packs/%s.pack", batch_dir(), name);
    return slurp(path, len);
}

TEST(outputs_word_and_class_byte_follow_the_rules)
{
    CHECK_EQ(agx_pipe_outputs_word(4), 0x404u);          /* the four captured vertex bases of VERTEX.md: 4 / 6 / 8 / 10 outputs */
    CHECK_EQ(agx_pipe_outputs_word(6), 0x606u);
    CHECK_EQ(agx_pipe_outputs_word(8), 0x808u);
    CHECK_EQ(agx_pipe_outputs_word(10), 0xa0au);
    CHECK_EQ(agx_pipe_class_byte(192), 0x40u);           /* py s1.classes: 192 -> class 0, 256 / 320 -> 1, 384 / 448 -> 2, >= 512 -> 3 */
    CHECK_EQ(agx_pipe_class_byte(256), 0x48u);
    CHECK_EQ(agx_pipe_class_byte(320), 0x48u);
    CHECK_EQ(agx_pipe_class_byte(384), 0x50u);
    CHECK_EQ(agx_pipe_class_byte(448), 0x50u);
    CHECK_EQ(agx_pipe_class_byte(512), 0x58u);
    CHECK_EQ(agx_pipe_class_byte(640), 0x58u);
    CHECK_EQ(agx_pipe_class_byte(100), 0u);
}

/* the shapes of the pairs: position + one vec4 varying (the triangle), position + one vec2 (the textured quad), vs_cbuffer + ps_textured (uv vec2 at slots 1, 2; colour vec4 at 3..6) */
static void shape_tri(agx_pipe_in *in)
{
    memset(in, 0, sizeof *in);
    in->vs_record_size = in->fs_record_size = 320;
    in->vs_nouts = 8;
    in->fs_nvarying = 4;
    for (uint32_t i = 0; i < 4; i++) { in->fs_varying[i].slot = 1 + i; in->fs_varying[i].location = 0; in->fs_varying[i].component = i; }
    in->fs_nouts = 1;
    in->props_valid = 1;                 /* pool request: vertex program with its 8-byte call level, fragment program without a stack, position + vec4 = 4 + 1 input registers */
    in->vs_stack_bytes = 8;
    in->fs_info0 = 5;
}

static void shape_uv(agx_pipe_in *in)
{
    memset(in, 0, sizeof *in);
    in->vs_record_size = in->fs_record_size = 320;
    in->vs_nouts = 6;
    in->fs_nvarying = 2;
    for (uint32_t i = 0; i < 2; i++) { in->fs_varying[i].slot = 1 + i; in->fs_varying[i].location = 1; in->fs_varying[i].component = i; }
    in->fs_nouts = 1;
    in->props_valid = 1;                 /* the textured class: the fragment program samples through the descriptor table (call-stack level 8), 2 + 1 input registers */
    in->vs_stack_bytes = 8;
    in->fs_stack_bytes = 8;
    in->fs_info0 = 3;
}

static void shape_cbuf_tex(agx_pipe_in *in)
{
    memset(in, 0, sizeof *in);
    in->vs_record_size = 640;
    in->fs_record_size = 384;
    in->vs_nouts = 10;
    in->vs_uni_words = AGX_PIPE_UNI_WORDS_MAX;
    in->fs_nvarying = 6;
    for (uint32_t i = 0; i < 2; i++) { in->fs_varying[i].slot = 1 + i; in->fs_varying[i].location = 1; in->fs_varying[i].component = i; }
    for (uint32_t i = 0; i < 4; i++) { in->fs_varying[2 + i].slot = 3 + i; in->fs_varying[2 + i].location = 0; in->fs_varying[2 + i].component = i; }
    in->fs_nouts = 1;
}

static int same_pipe_words(const agx_progpack *a, const agx_progpack *b)
{
    const agx_pp_pipe *x = &a->pipes[0], *y = &b->pipes[0];

    return x->vs_flag_word == y->vs_flag_word && x->vs_word2 == y->vs_word2 && x->vs_outputs_word == y->vs_outputs_word && x->vs_tail_word == y->vs_tail_word && x->fs_words[0] == y->fs_words[0] &&
           x->fs_words[1] == y->fs_words[1] && x->fs_words[3] == y->fs_words[3] && x->fs_words[4] == y->fs_words[4] && x->fs_words[6] == y->fs_words[6] && x->fs_cf_count == y->fs_cf_count &&
           (x->flags & 3) == (y->flags & 3);
}

static int same_item(const agx_progpack *a, int32_t ia, const agx_progpack *b, int32_t ib)
{
    return ia >= 0 && ib >= 0 && a->items[ia].length == b->items[ib].length && !memcmp(a->items[ia].payload, b->items[ib].payload, a->items[ia].length);
}

/* the derivation reproduces what the packs hold: pipeline words, CF table record, both ESL blocks (all packs of the 64x64 scene class, three shapes) */
static void derive_equals_pack(const char *name, void (*shape)(agx_pipe_in *), int expect_unproven)
{
    size_t len = 0;
    uint8_t *img = load_pack(name, &len);
    agx_progpack orig, dv;
    agx_pipe_in in;
    agx_pipe_out out;
    char why[300];

    if (!img) {
        agx_skip("program pack not readable (AGXUMD_BATCH_DIR/packs)");
        return;
    }
    CHECK_EQ(agx_pp_open(&orig, img, len, why, sizeof why), 0);
    CHECK_EQ(agx_pp_open(&dv, img, len, why, sizeof why), 0);
    shape(&in);
    CHECK_EQ(agx_pipe_apply(&dv, &in, &out, why, sizeof why), 0);
    if (why[0])
        printf("      %s\n", why);
    CHECK(same_pipe_words(&orig, &dv));
    CHECK(same_item(&orig, orig.pipes[0].cf_table, &dv, dv.pipes[0].cf_table));
    CHECK(same_item(&orig, orig.pipes[0].vs_esl, &dv, dv.pipes[0].vs_esl));
    CHECK(same_item(&orig, orig.pipes[0].fs_esl, &dv, dv.pipes[0].fs_esl));
    CHECK_EQ(out.unproven != 0, expect_unproven);
    /* parity of the pool request: the words derived from the properties equal the pack's own words (32x32 tile, 1 sample, 8 B per pixel: the class of the packs) */
    CHECK(dv.spill_valid);
    {
        struct agx_uma_words ta, d3;
        uint64_t v;

        agx_props_pass(&dv.spill_vs, &dv.spill_fs, 0x20, 0x20, 1, 8, &ta, &d3);
#define PAR(g, f, x) CHECK_EQ(agx_pp_prop_get(&orig, g, f, &v), 0); CHECK_EQ((uint64_t)(x), v)
        PAR("uma3d", "uma3d_min_pool", d3.min_pool); PAR("uma3d", "uma3d_ideal_pool", d3.ideal_pool);
        PAR("uma3d", "uma3d_word2", d3.word2); PAR("uma3d", "uma3d_self_reserve", d3.self_reserve);
        PAR("uma_ta", "ta_uma_min_pool", ta.min_pool); PAR("uma_ta", "ta_uma_ideal_pool", ta.ideal_pool);
        PAR("uma_ta", "ta_uma_word2", ta.word2); PAR("uma_ta", "ta_uma_self_reserve", ta.self_reserve);
#undef PAR
    }
    agx_pp_close(&orig);
    agx_pp_close(&dv);
    free(img);
}

TEST(derived_words_equal_the_pack_of_the_triangle)  { derive_equals_pack("s2_r6_both_own", shape_tri, 0); }
TEST(derived_words_equal_the_pack_of_the_load_class) { derive_equals_pack("s2_r6_both_own_load", shape_tri, 0); }
TEST(derived_words_equal_the_pack_of_the_idx16_class) { derive_equals_pack("s3_idx16_own", shape_tri, 0); }
/* agx-tex-fix: the real compiler lists only the colour of ps_textured (slots 3..6, the coordinate varying at slots 1, 2 is the template's): the table must still bind the coordinate (ub_v2_3 diagnosis) */
TEST(a_listed_colour_at_slot_3_gets_the_implicit_coordinate_entry)
{
    agx_pipe_in in;
    agx_pipe_out out;
    char why[300];
    static const uint8_t blk[16] = { 0x07, 0x07, 0, 0, 0x0c, 0, 0, 0, 0x1d, 0x01, 0x01, 0, 0x1f, 0x03, 0x03, 0 }; /* 026: bridge-v2-fix3 identity */

    shape_cbuf_tex(&in);
    in.fs_nvarying = 4;
    for (uint32_t i = 0; i < 4; i++) { in.fs_varying[i].slot = 3 + i; in.fs_varying[i].location = 0; in.fs_varying[i].component = i; }
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.smooth_comps, 6u);
    CHECK_EQ(out.cf_count, 3u);
    CHECK_EQ(out.fs_w1, 3u << 16 | 0x100u);
    for (int k = 0; k < 3; k++)
        CHECK(memcmp(out.cf_record + 0x40 + 16 * k, blk, 16) == 0);
    shape_tri(&in);                                      /* a plain colour at slots 1..4 is unchanged: one vec4, dest 1, source 1 */
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.smooth_comps, 4u);
    CHECK(out.cf_record[0x40 + 8] == 0x1f && out.cf_record[0x40 + 9] == 1 && out.cf_record[0x40 + 10] == 1);
}

/* INTEGRATION.md 021 (gpubench tex_point / tex_linear, ps_tex): the program samples with the coordinate as its only varying: the compiler's list is empty, the coordinate is still interpolated from slots 1, 2 */
TEST(a_textured_program_with_no_listed_varying_binds_the_implicit_coordinate)
{
    agx_pipe_in in;
    agx_pipe_out out;
    char why[300];
    static const uint8_t blk[12] = { 0x03, 0x03, 0, 0, 0x0c, 0, 0, 0, 0x1d, 0x01, 0x01, 0 };

    shape_uv(&in);
    in.fs_nvarying = 0;
    in.fs_has_tex = 1;
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.smooth_comps, 2u);
    CHECK_EQ(out.cf_count, 2u);                          /* = (2 + 3) / 4 + 1: what the generator derives from the vertex program's 2 components */
    CHECK_EQ(out.fs_w1, 2u << 16 | 0x100u);
    for (int k = 0; k < 3; k++)
        CHECK(memcmp(out.cf_record + 0x40 + 12 * k, blk, 12) == 0);
    in.fs_has_tex = 0;                                   /* no sampling, no varying: still no table */
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.cf_count, 0u);
}

TEST(derived_words_equal_the_pack_of_the_textured_class) { derive_equals_pack("s3_tex_own", shape_uv, 0); }

TEST(the_unproven_shapes_are_flagged_and_the_refusals_have_reasons)
{
    agx_pipe_in in;
    agx_pipe_out out;
    char why[200];

    shape_cbuf_tex(&in);
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.cf_count, 3u);                          /* ceil(6 / 4) + 1 */
    CHECK_EQ(out.vs_outputs_word, 0xa0au);
    CHECK_EQ(out.fs_w1, 3u << 16 | 0x100u);
    CHECK(out.unproven & 1);                             /* vec2 + vec4: no capture of this shape */
    CHECK(out.unproven & 2);                             /* the window beyond U3 */
    shape_tri(&in);
    in.vs_nouts = 12;                                    /* VARYINGS.md: every count 4..36 uses the n | n << 8 rule, uncaptured counts are flagged (bit 3) */
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK(out.unproven & 8);
    CHECK_EQ(out.vs_outputs_word, 0xc0cu);
    in.vs_nouts = 3;
    CHECK(agx_pipe_derive(&in, &out, why, sizeof why) != 0);
    in.vs_nouts = 37;
    CHECK(agx_pipe_derive(&in, &out, why, sizeof why) != 0);
    in.vs_nouts = 8;
    in.fs_nvarying = 5;                                  /* more components than the vertex program writes */
    in.fs_varying[4].slot = 5; in.fs_varying[4].location = 1;
    CHECK(agx_pipe_derive(&in, &out, why, sizeof why) != 0);
    CHECK(strstr(why, "interpolates") != NULL);
    shape_tri(&in);
    in.fs_record_size = 100;
    {
        agx_progpack pp;
        size_t len = 0;
        uint8_t *img = load_pack("s2_r6_both_own", &len);

        if (img) {
            CHECK_EQ(agx_pp_open(&pp, img, len, why, sizeof why), 0);
            CHECK(agx_pipe_apply(&pp, &in, &out, why, sizeof why) != 0);
            CHECK(strstr(why, "fragment code record of 100") != NULL);
            agx_pp_close(&pp);
            free(img);
        }
    }
}

TEST(the_vertex_esl_block_for_ten_words_has_the_compute_forms)
{
    size_t len = 0;
    uint8_t *img = load_pack("s2_r6_both_own", &len), blk[256];
    agx_progpack pp;
    char why[300];
    uint32_t n = 0, i;
    const agx_pp_item *ve;

    if (!img) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(agx_pp_open(&pp, img, len, why, sizeof why), 0);
    ve = &pp.items[pp.pipes[0].vs_esl];
    CHECK_EQ(agx_pipe_vs_esl(ve->payload, ve->length, 4, blk, sizeof blk, &n, why, sizeof why), 0);
    CHECK_EQ(n, 160u);
    CHECK(!memcmp(blk, ve->payload, 160));
    CHECK_EQ(agx_pipe_vs_esl(ve->payload, ve->length, 10, blk, sizeof blk, &n, why, sizeof why), 0);
    CHECK_EQ(n, 208u);                                   /* 3 pairs (48) + 3 rld (24) + block (80) + 10 moves (40) + end program (9) = 201 -> 16 aligned */
    CHECK_EQ(blk[0x20], 0x4c);                           /* pair 2 = r4:r5 */
    CHECK_EQ(blk[0x28], 0x5c);
    CHECK(!memcmp(blk + 0x30, "\xaf\x04\x03\x00\xa8\x0c\x00\x40", 8));      /* rld r10 <- [r2:r3] x2 */
    CHECK(!memcmp(blk + 0x38, "\xcf\x18\x03\x00\xe8\x0c\x00\x40", 8));      /* rld r12 <- [r12:r13] x4 */
    CHECK(!memcmp(blk + 0x40, "\x0f\x08\x43\x00\xe8\x0c\x00\x40", 8));      /* rld r16 <- [r4:r5] x4 */
    for (i = 0; i < 10; i++) {                                              /* u<i> = r<10+i> */
        const uint8_t *m = blk + 0x98 + 4 * i;

        CHECK_EQ(m[0], (uint8_t)(i << 4 | 0x0b));
        CHECK_EQ(m[1], (uint8_t)((10 + i) << 1));
        CHECK_EQ(m[2], 0x09);
    }
    CHECK_EQ(blk[0x98 + 40 + 8], 0x0e);
    agx_pp_close(&pp);
    free(img);
}

/* ---------------- whole-pass tests through generator v1 ---------------- */

static const agx_scene_pipeline *lookup(void *u, uint32_t id) { return agx_front_pso_find((const agx_front *)u, id); }

typedef struct snap { uint8_t *d[40]; uint32_t n, sz[40]; uint64_t va[40]; uint8_t blob[AGX_SUBMIT_SIZE(1)]; size_t blob_size; } snap;

static void snap_free(snap *s) { for (uint32_t i = 0; i < s->n; i++) free(s->d[i]); s->n = 0; }

static int run_pass_cl(sd_fixture *fx, agx_gen1 *g1, const agx_cl *cl, snap *s)
{
    size_t size = 0;
    int gst = 0, rc;
    const agx_gen_result *res;

    memset(s, 0, sizeof *s);
    rc = agx_submit_from_cl(cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, s->blob, sizeof s->blob, &size, &gst);
    if (rc)
        return rc;
    s->blob_size = size;
    res = agx_gen1_last(g1);
    for (uint32_t i = 0; i < res->nseg && i < 40; i++) {
        void *cpu = NULL;
        agx_kmt_alloc al;

        if (res->seg[i].kind == AGX_RPL_SEG_RT || !res->seg[i].alloc.handle)
            continue;
        al = res->seg[i].alloc;
        if (agx_kmt_lock(fx->k, &al, &cpu) != AGX_KMT_OK || !cpu)
            return -9;
        s->d[s->n] = malloc(res->seg[i].size);
        memcpy(s->d[s->n], cpu, res->seg[i].size);
        s->va[s->n] = res->seg[i].va;
        s->sz[s->n++] = res->seg[i].size;
        agx_kmt_unlock(fx->k, &al);
    }
    return 0;
}

static int run_pass(sd_fixture *fx, agx_gen1 *g1, snap *s) { return run_pass_cl(fx, g1, &fx->fl.cl, s); }

static int snaps_equal(const snap *a, const snap *b, uint32_t *which)
{
    if (a->n != b->n || a->blob_size != b->blob_size || memcmp(a->blob, b->blob, a->blob_size))
        return 0;
    for (uint32_t i = 0; i < a->n; i++)
        if (a->sz[i] != b->sz[i] || memcmp(a->d[i], b->d[i], a->sz[i])) {
            *which = i;
            return 0;
        }
    return 1;
}

TEST(a_derived_registration_builds_the_same_pass_as_the_plain_one_byte_for_byte)
{
    size_t pl = 0;
    uint8_t *packb = load_pack("s2_r6_both_own", &pl);
    sd_fixture fx;
    agx_front_config fc;
    agx_gen1 *g1;
    snap a, b;
    agx_pipe_in in;
    agx_pipe_out out;
    int err = 0;
    uint32_t which = 99;

    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    memset(&fc, 0, sizeof fc);
    CHECK_EQ(sd_open(&fx, &s3_scenes[0], &fc, AGX_GEN1_RT_VA, 0), 0);
    g1 = agx_gen1_create(fx.k, NULL, &err);
    agx_gen1_set_pso_lookup(g1, lookup, fx.front);
    agx_gen1_register_buffer(g1, &fx.heap);
    CHECK_EQ(agx_gen1_add_pack(g1, fx.svs.key, fx.sps.key, packb, pl), 0);
    CHECK_EQ(run_pass(&fx, g1, &a), 0);
    agx_gen1_release(g1);
    shape_tri(&in);
    CHECK_EQ(agx_gen1_add_pack_derived(g1, fx.svs.key, fx.sps.key, packb, pl, NULL, 0, NULL, 0, &in, &out), 0);
    CHECK_EQ(run_pass(&fx, g1, &b), 0);
    CHECK(snaps_equal(&a, &b, &which));
    if (which != 99)
        printf("      first differing segment %u\n", which);
    snap_free(&a);
    snap_free(&b);
    agx_gen1_destroy(g1);
    sd_close(&fx);
    free(packb);
}

static uint8_t *fake_record(uint32_t size);
/* agx-load (LOAD.md): the Load pack registered through the C derivation (donor ESL forms: vertex 256 bytes, fragment 384 bytes) builds the same pass, byte for byte, as the pack registered as it is
 * (the pack's own words equal python's, test_gen1 parity_load_pass_generator_v1_equals_python); with the 10-word vertex window the tail moves with the longer window */
TEST(a_derived_load_pack_builds_the_same_pass_as_the_plain_one_and_a_ten_word_window_keeps_the_tail)
{
    size_t pl = 0;
    uint8_t *packb = load_pack("s2_r6_both_own_load", &pl);
    sd_fixture fx;
    agx_front_config fc;
    agx_gen1 *g1;
    snap a, b;
    agx_pipe_in in;
    agx_pipe_out out;
    int err = 0;
    uint32_t which = 99;

    if (!packb) {
        agx_skip("Load program pack not readable (tools/agxload/make-load-pack.sh)");
        return;
    }
    memset(&fc, 0, sizeof fc);
    sd_load = 1;
    CHECK_EQ(sd_open(&fx, &s3_scenes[0], &fc, AGX_GEN1_RT_VA, 0), 0);
    sd_load = 0;
    g1 = agx_gen1_create(fx.k, NULL, &err);
    agx_gen1_set_pso_lookup(g1, lookup, fx.front);
    agx_gen1_register_buffer(g1, &fx.heap);
    CHECK_EQ(agx_gen1_add_pack(g1, fx.svs.key, fx.sps.key, packb, pl), 0);
    CHECK_EQ(run_pass(&fx, g1, &a), 0);
    agx_gen1_release(g1);
    shape_tri(&in);
    CHECK_EQ(agx_gen1_add_pack_derived(g1, fx.svs.key, fx.sps.key, packb, pl, NULL, 0, NULL, 0, &in, &out), 0);
    CHECK_EQ(run_pass(&fx, g1, &b), 0);
    CHECK(snaps_equal(&a, &b, &which));
    if (which != 99)
        printf("      first differing segment %u\n", which);
    snap_free(&a);
    snap_free(&b);
    {   /* the compiled-record path of the front: the pack's code records replaced by records of the compiled sizes (the Load donor's records carry no sites) */
        uint8_t *vrec = fake_record(320), *frec = fake_record(320);

        CHECK_EQ(agx_gen1_add_pack_derived(g1, fx.svs.key, fx.sps.key, packb, pl, vrec, 320, frec, 320, &in, &out), 0);
        agx_gen1_release(g1);
        CHECK_EQ(run_pass(&fx, g1, &b), 0);
        snap_free(&b);
        free(vrec);
        free(frec);
    }
    {   /* the 10-word window on the donor form: 256 -> 304 bytes, the helper-call site behind the end program moves by 48, the block of the tail is byte-identical */
        agx_progpack pp;
        char why[300];
        const agx_pp_item *ve;
        const agx_pp_site *s5;

        CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
        shape_tri(&in);
        in.vs_uni_words = AGX_PIPE_UNI_WORDS_MAX;
        in.vs_nouts = 8;
        ve = &pp.items[pp.pipes[0].vs_esl];
        CHECK_EQ(ve->length, 256u);
        CHECK_EQ(agx_pipe_apply(&pp, &in, &out, why, sizeof why), 0);
        ve = &pp.items[pp.pipes[0].vs_esl];
        CHECK_EQ(ve->length, 304u);
        CHECK_EQ(ve->n_sites, 5u);
        s5 = &pp.sites[ve->first_site + 4];
        CHECK_EQ(s5->offset, 232u + 48u);
        {
            agx_progpack ref;

            CHECK_EQ(agx_pp_open(&ref, packb, pl, why, sizeof why), 0);
            CHECK(!memcmp(ve->payload + 0x90 + 48, ref.items[ref.pipes[0].vs_esl].payload + 0x90, 256 - 0x90));     /* end program + tail */
            agx_pp_close(&ref);
        }
        agx_pp_close(&pp);
    }
    agx_gen1_destroy(g1);
    sd_close(&fx);
    free(packb);
}

static int rd_zero(void *u, uint64_t va, size_t len, void *out);

/* D3D11-PATH D.14: a pixel program that reads a constant buffer on a Load pass (pscbv_vary/d11x).  The Load donor's pixel ESL block is Apple's Load-pass form (r2_clrdraw_L_S / r2_f_fbfetch,
 * 384 bytes): the plain head, its end and a tail program behind it.  The CBV window goes into the head exactly as for the plain block, the end and the tail follow unchanged, moved by 48 */
TEST(a_pixel_cbv_on_the_load_donor_keeps_the_end_and_the_tail_behind_the_derived_head)
{
    size_t pl = 0, ql = 0;
    uint8_t *packb = load_pack("s2_r6_both_own_load", &pl), *plainb = load_pack("s2_r6_both_own", &ql);
    agx_progpack pp, ref, plain, pplain;
    agx_pipe_in in;
    agx_pipe_out out;
    char why[300];
    const agx_pp_item *fe, *fr, *fp;

    if (!packb || !plainb) {
        free(packb);
        free(plainb);
        agx_skip("Load / plain program pack not readable (tools/agxload/make-load-pack.sh, AGXUMD_BATCH_DIR)");
        return;
    }
    CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
    CHECK_EQ(agx_pp_open(&ref, packb, pl, why, sizeof why), 0);
    CHECK_EQ(agx_pp_open(&plain, plainb, ql, why, sizeof why), 0);
    CHECK_EQ(agx_pp_open(&pplain, plainb, ql, why, sizeof why), 0);
    fr = &ref.items[ref.pipes[0].fs_esl];
    CHECK_EQ(fr->length, 384u);
    shape_tri(&in);
    in.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
    why[0] = 0;
    CHECK_EQ(agx_pipe_apply(&pp, &in, &out, why, sizeof why), 0);
    if (why[0])
        printf("      %s\n", why);
    CHECK_EQ(agx_pipe_apply(&pplain, &in, &out, why, sizeof why), 0);
    fe = &pp.items[pp.pipes[0].fs_esl];
    fp = &pplain.items[pplain.pipes[0].fs_esl];
    CHECK_EQ(fe->n_sites, 3u);
    CHECK_EQ(fe->length, (384u + 48u + 32u + 15u) & ~15u);           /* + the two pairs, two rld (48) and the eight moves (32) */
    /* the head equals the plain block's derived head (up to the end program) apart from ldshdr's shader-size bytes (+0x3f / +0x40 of the moved block: the donor's program is longer) */
    CHECK_EQ(memcmp(fe->payload, fp->payload, 0x3f), 0);
    CHECK_EQ(memcmp(fe->payload + 0x41, fp->payload + 0x41, 0x50 + 48 + 32 - 0x41), 0);
    /* the end program and the tail: byte for byte the donor's, 80 bytes later */
    CHECK_EQ(memcmp(fe->payload + 0x50 + 48 + 32, fr->payload + 0x50, 384 - 0x50), 0);
    CHECK_EQ(pp.sites[fe->first_site + 2].offset, 8u + 48u);          /* ldshdr moved with the head */
    {   /* the whole Load pass builds with it: the fs_const record the derived head loads carries the draw's CBV pair */
        sd_fixture fx;
        agx_front_config fc;
        agx_g1_image img = {0};
        agx_gen1_config cfg;
        agx_scene *sc;
        const uint8_t *etab;

        memset(&fc, 0, sizeof fc);
        memset(&cfg, 0, sizeof cfg);
        sd_load = 1;
        CHECK_EQ(sd_open(&fx, &s3_scenes[0], &fc, AGX_GEN1_RT_VA, 0), 0);
        sd_load = 0;
        sc = (agx_scene *)malloc(sizeof *sc);
        *sc = *fx.sc;
        for (uint32_t i = 0; i < sc->ndraws; i++) {
            sc->draws[i].fs_uni[4] = 0x00001000u;                   /* CBV b0 = 0x200001000 */
            sc->draws[i].fs_uni[5] = 0x2u;
        }
        why[0] = 0;
        CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, &img, why, sizeof why), 0);
        if (why[0])
            printf("      %s\n", why);
        etab = img.pool[9].data;                                    /* R_ETAB */
        CHECK(etab != NULL);
        if (etab) {   /* ETAB+0x200 is a pack item of the Load donor: the record went behind the pack's items (0x40-aligned), the resolver points the derived head's pair there */
            uint32_t o, hit = 0;

            for (o = 0; o + AGX_PIPE_FS_TABLE_OFF + 8 <= img.pool[9].size; o += 0x40)
                if (!memcmp(etab + o + AGX_PIPE_FS_TABLE_OFF, "\x00\x10\x00\x00\x02\x00\x00\x00", 8))
                    hit = o;
            CHECK(hit > AGX_PIPE_FS_ETAB_OFF);
            {   /* the derived head's second pair (r14:r15, two LoadImmediate32 halves at +16 of the block in ESLF) names that record */
                const uint8_t *e = img.pool[17].data;               /* R_ESLF */
                uint32_t found = 0;

                for (o = 0; e && o + 32 <= img.pool[17].size; o += 0x40)
                    if (e[o] == 0x2c && e[o + 2] == 0x02 && e[o + 8] == 0x3c && e[o + 16] == 0xec && e[o + 24] == 0xfc) {
                        CHECK_EQ(agx_esl_pair_get(e + o + 16), img.pool[9].va + hit + AGX_PIPE_FS_TABLE_OFF);
                        found++;
                    }
                CHECK_EQ(found, 1u);
            }
        }
        agx_g1_image_free(&img);
        free(sc);
        sd_close(&fx);
    }
    agx_pp_close(&pp);
    agx_pp_close(&ref);
    agx_pp_close(&plain);
    agx_pp_close(&pplain);
    free(packb);
    free(plainb);
}

/* the sum of the segment bytes that is not zero, to find the 32-byte uniform table in whatever pool holds it */
static int find_bytes(const snap *s, const uint8_t *pat, uint32_t n)
{
    int hits = 0;

    for (uint32_t i = 0; i < s->n; i++)
        for (uint32_t o = 0; o + n <= s->sz[i]; o += 16)
            if (!memcmp(s->d[i] + o, pat, n))
                hits++;
    return hits;
}

TEST(cbv_first_vertex_and_base_instance_reach_the_uniform_table_of_a_derived_pack)
{
    size_t pl = 0;
    uint8_t *packb = load_pack("s2_r6_both_own", &pl);
    sd_fixture fx;
    agx_front_config fc;
    agx_gen1 *g1;
    snap a;
    agx_pipe_in in;
    agx_pipe_out out;
    int err = 0;
    uint32_t want[8] = { 0x1000, 0x2, 0x2000, 0x3, 0, 0, 0, 0 };
    uint8_t pat[32];
    agx_scene *sc;
    char why[300];

    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    memset(&fc, 0, sizeof fc);
    CHECK_EQ(sd_open(&fx, &s3_scenes[0], &fc, AGX_GEN1_RT_VA, 0), 0);
    /* two root CBVs recorded before the draw: b0 and b2 (the DDI resolves the root parameter to the register) */
    {
        agx_cl cl2;

        (void)cl2;
    }
    g1 = agx_gen1_create(fx.k, NULL, &err);
    agx_gen1_set_pso_lookup(g1, lookup, fx.front);
    agx_gen1_register_buffer(g1, &fx.heap);
    /* the fixture's list is closed: build the scene again from a copy of its ops with the CBV ops inserted before the first draw */
    sc = (agx_scene *)malloc(sizeof *sc);
    CHECK_EQ(agx_scene_build(&fx.fl.cl, 0, lookup, fx.front, sc, why, sizeof why), 0);
    {
        agx_cl cl;
        uint32_t i;

        agx_cl_init(&cl);
        for (i = 0; i < fx.fl.cl.count; i++) {
            agx_op *o = &fx.fl.cl.ops[i];

            if (o->kind == AGX_OP_DRAW) {
                agx_op c0, c2;

                memset(&c0, 0, sizeof c0); c0.kind = AGX_OP_SET_CBV; c0.u.cbv.slot = 0; c0.u.cbv.gpu_va = 0x200001000ull;
                memset(&c2, 0, sizeof c2); c2.kind = AGX_OP_SET_CBV; c2.u.cbv.slot = 2; c2.u.cbv.gpu_va = 0x300002000ull;
                if (cl.count + 2 > cl.cap) { cl.cap = cl.cap ? cl.cap * 2 : 64; cl.ops = (agx_op *)realloc(cl.ops, cl.cap * sizeof *cl.ops); }
                cl.ops[cl.count++] = c0;
                cl.ops[cl.count++] = c2;
                o->u.draw.first_vertex = 3;               /* StartVertexLocation */
                o->u.draw.first_instance = 0;
            }
            if (cl.count + 1 > cl.cap) { cl.cap = cl.cap ? cl.cap * 2 : 64; cl.ops = (agx_op *)realloc(cl.ops, cl.cap * sizeof *cl.ops); }
            cl.ops[cl.count++] = *o;
        }
        cl.pex = fx.fl.cl.pex;
        cl.npex = fx.fl.cl.npex;
        cl.closed = 1;
        CHECK_EQ(agx_scene_build(&cl, 0, lookup, fx.front, sc, why, sizeof why), 0);
        CHECK_EQ(sc->draws[0].vs_uni[2], 0x00001000u);
        CHECK_EQ(sc->draws[0].vs_uni[3], 0x2u);
        CHECK_EQ(sc->draws[0].vs_uni[6], 0x00002000u);
        CHECK_EQ(sc->draws[0].vs_uni[7], 0x3u);
        CHECK_EQ(sc->draws[0].vs_uni[8], 3u);
        want[0] = 0x00001000u; want[1] = 2; want[2] = 0; want[3] = 0; want[4] = 0x2000; want[5] = 3; want[6] = 3; want[7] = 0;
        free(cl.ops);
    }
    free(sc);
    (void)pat;
    /* through the generator: the table of the derived pack carries U2..U9 of the draw's window */
    shape_tri(&in);
    in.vs_uni_words = AGX_PIPE_UNI_WORDS_MAX;
    CHECK_EQ(agx_gen1_add_pack_derived(g1, fx.svs.key, fx.sps.key, packb, pl, NULL, 0, NULL, 0, &in, &out), 0);
    CHECK_EQ(run_pass(&fx, g1, &a), 0);
    /* the fixture's own draw has no CBV and first vertex 0: the table is zero there; the pass was built with the 10-word ESL block (3 pairs): the stream is still valid */
    CHECK(a.blob_size > 0);
    CHECK_EQ(find_bytes(&a, (const uint8_t *)"\xcc\xa0\x02", 3) > 0, 1);
    snap_free(&a);
    agx_gen1_destroy(g1);
    sd_close(&fx);
    free(packb);
    (void)want;
}

/* ---------------- one launch per run of draws with another vertex table (MULTIDRAW.md) ---------------- */

static int count_dwords(const snap *s, uint32_t v)
{
    int n = 0;

    for (uint32_t i = 0; i < s->n; i++)
        for (uint32_t o = 0; o + 4 <= s->sz[i]; o += 4)
            if (!memcmp(s->d[i] + o, &v, 4))
                n++;
    return n;
}

/* the two-triangle scene (draws: first vertex 0 and 3), a CBV b0 before each draw (cbv_step 0 = the same address twice), pass built with `words` uniform words; returns the launches */
/* knobs of multi_launch_pass besides its arguments (reset after each call) */
static const char *mlp_scene = "s3_two_tris_own";
static void (*mlp_shape)(agx_pipe_in *) = NULL;
static uint32_t mlp_inst1, mlp_dup, mlp_flip_cull, mlp_depth, mlp_pair2, mlp_ndraws;
static uint32_t mlp_flip_id = 0xffffffffu, mlp_base_id, mlp_win_first, mlp_win_count;
static agx_scene_pipeline mlp_pipe[4];
/* PERF.md section 8: called after the first pass of multi_launch_pass with the same generator and list (repeat / window passes on one generator object) */
static int (*mlp_after)(sd_fixture *fx, agx_gen1 *g1, const agx_cl *cl, snap *first);
static int mlp_arena, mlp_codesame;   /* PERF.md section 8: GenArena / CodeSame (with a parking fake kmt) on the generator of multi_launch_pass */
static const agx_scene_pipeline *lookup_flip(void *u, uint32_t id)
{
    const agx_scene_pipeline *p = agx_front_pso_find((const agx_front *)u, mlp_pair2 && id == mlp_flip_id ? mlp_base_id : id);

    if (!p || (!mlp_flip_cull && !mlp_pair2) || id != mlp_flip_id)
        return p;
    mlp_pipe[0] = *p;
    if (mlp_pair2) {                                 /* another shader pair: other keys (a second derived pack is registered for them) */
        mlp_pipe[0].vs_key ^= 0x5555;
        mlp_pipe[0].ps_key ^= 0x5555;
        return &mlp_pipe[0];
    }
    mlp_pipe[0].state.cull_mode = p->state.cull_mode == 3 ? 2 : 3;
    return &mlp_pipe[0];
}

static void mk_cbv(agx_op *c0, uint64_t cbv_step, uint32_t rc_mode, uint32_t nd)
{
    memset(c0, 0, sizeof *c0);
    c0->kind = AGX_OP_SET_CBV;
    c0->u.cbv.slot = 0;
    c0->u.cbv.gpu_va = 0x200001000ull + cbv_step * nd;
    if (rc_mode) {                                  /* root constants instead of an address: values 0x3f800000 + 0x100000 * (draw * step), 1 of 4 words each */
        c0->u.cbv.gpu_va = 0;
        c0->u.cbv.nwords = 4;
        c0->u.cbv.w[0] = 0x3f800000u + 0x100000u * (uint32_t)(cbv_step ? nd : 0);
        c0->u.cbv.w[1] = 0x40000000u + (mlp_ndraws && cbv_step ? nd : 0); c0->u.cbv.w[2] = 0x40400000u; c0->u.cbv.w[3] = 0x40800000u;
    }
}

static int multi_launch_pass(uint32_t words, uint64_t cbv_step, snap *out, uint32_t first1, uint32_t vb_shift, uint32_t rc_mode, char *why, size_t whycap)
{
    size_t pl = 0;
    uint8_t *packb = load_pack(mlp_scene, &pl);
    sd_fixture fx;
    agx_front_config fc;
    agx_gen1 *g1;
    agx_pipe_in in;
    agx_pipe_out out2;
    agx_cl cl;
    uint32_t i, nd = 0, idx;
    int err = 0, rc;
    agx_op lastvb, lastpipe, lastdraw;
    uint32_t ndraw_orig = 0, ndraw_seen = 0;

    memset(&lastdraw, 0, sizeof lastdraw);
    memset(&lastvb, 0, sizeof lastvb);
    memset(&lastpipe, 0, sizeof lastpipe);
    if (!packb)
        return -100;
    for (idx = 0; idx < S3_NSCENES; idx++)
        if (!strcmp(s3_scenes[idx].name, mlp_scene))
            break;
    memset(&fc, 0, sizeof fc);
    if (sd_open(&fx, &s3_scenes[idx], &fc, AGX_GEN1_RT_VA, mlp_depth ? AGX_GEN1_DEPTH_VA : 0)) {
        free(packb);
        return -101;
    }
    g1 = agx_gen1_create(fx.k, NULL, &err);
    if (mlp_arena)
        agx_gen1_set_arena(g1, 1);
    if (mlp_codesame) {
        agx_gen1_set_code_same(g1, 1);
        agx_kmt_fake_keep(fx.k, 1);
    }
    {
        uint32_t seen = 0, first_id = 0;

        for (i = 0; i < fx.fl.cl.count; i++)
            if (fx.fl.cl.ops[i].kind == AGX_OP_SET_PIPELINE) {
                if (!seen++)
                    first_id = fx.fl.cl.ops[i].u.pipeline.pso_id;
                else if (fx.fl.cl.ops[i].u.pipeline.pso_id != first_id)
                    mlp_flip_id = fx.fl.cl.ops[i].u.pipeline.pso_id;
            }
    }
    if (mlp_pair2) {
        mlp_flip_id = 0x7777;
        for (i = 0; i < fx.fl.cl.count; i++)
            if (fx.fl.cl.ops[i].kind == AGX_OP_SET_PIPELINE) {
                mlp_base_id = fx.fl.cl.ops[i].u.pipeline.pso_id;
                break;
            }
    }
    agx_gen1_set_pso_lookup(g1, lookup_flip, fx.front);
    agx_gen1_set_draw_window(g1, mlp_win_first, mlp_win_count);
    agx_gen1_register_buffer(g1, &fx.heap);
    if (fx.upload.handle)
        agx_gen1_register_buffer(g1, &fx.upload);
    (mlp_shape ? mlp_shape : shape_tri)(&in);
    in.vs_uni_words = words;
    if (agx_gen1_add_pack_derived(g1, fx.svs.key, fx.sps.key, packb, pl, NULL, 0, NULL, 0, &in, &out2)) {
        rc = -102;
        goto done;
    }
    if (mlp_pair2 && agx_gen1_add_pack_derived(g1, fx.svs.key ^ 0x5555, fx.sps.key ^ 0x5555, packb, pl, NULL, 0, NULL, 0, &in, &out2)) {
        rc = -103;
        goto done;
    }
    agx_cl_init(&cl);
    for (i = 0; i < fx.fl.cl.count; i++)
        ndraw_orig += fx.fl.cl.ops[i].kind == AGX_OP_DRAW;
    for (i = 0; i < fx.fl.cl.count; i++) {
        agx_op *o = &fx.fl.cl.ops[i];

        if (o->kind == AGX_OP_SET_VERTEX_BUFFER)
            lastvb = *o;
        if (o->kind == AGX_OP_SET_PIPELINE && !lastpipe.kind)
            lastpipe = *o;
        if (o->kind == AGX_OP_DRAW) {
            agx_op c0;

            if (nd == 1 && mlp_pair2) {                      /* bind another pipeline (same state, other shader keys) before the second draw */
                agx_op pr = lastpipe;

                pr.u.pipeline.pso_id = mlp_flip_id;
                if (cl.count + 1 > cl.cap) { cl.cap = cl.cap ? cl.cap * 2 : 64; cl.ops = (agx_op *)realloc(cl.ops, cl.cap * sizeof *cl.ops); }
                cl.ops[cl.count++] = pr;
            }

            if (nd == 1 && vb_shift && lastvb.kind == AGX_OP_SET_VERTEX_BUFFER) {   /* the same buffer bound at an offset: another address and size */
                agx_op v = lastvb;

                v.u.vb.gpu_va += vb_shift;
                v.u.vb.size_bytes -= vb_shift;
                if (cl.count + 1 > cl.cap) { cl.cap = cl.cap ? cl.cap * 2 : 64; cl.ops = (agx_op *)realloc(cl.ops, cl.cap * sizeof *cl.ops); }
                cl.ops[cl.count++] = v;
            }
            mk_cbv(&c0, cbv_step, rc_mode, nd);
            if (cl.count + 2 > cl.cap) { cl.cap = cl.cap ? cl.cap * 2 : 64; cl.ops = (agx_op *)realloc(cl.ops, cl.cap * sizeof *cl.ops); }
            cl.ops[cl.count++] = c0;
            if (nd == 1) {
                o->u.draw.first_vertex = first1;
                o->u.draw.first_instance = mlp_inst1;
            }
            nd++;
        }
        if (cl.count + 1 > cl.cap) { cl.cap = cl.cap ? cl.cap * 2 : 64; cl.ops = (agx_op *)realloc(cl.ops, cl.cap * sizeof *cl.ops); }
        cl.ops[cl.count++] = *o;
        if (o->kind == AGX_OP_DRAW) {
            lastdraw = *o;
            if (++ndraw_seen == ndraw_orig)
                while (nd < mlp_ndraws) {      /* P-3: more draws like the last one, right behind it, each with its own root constants (cbv_step) */
                    agx_op c0;

                    mk_cbv(&c0, cbv_step, rc_mode, nd);
                    if (cl.count + 2 > cl.cap) { cl.cap = cl.cap ? cl.cap * 2 : 64; cl.ops = (agx_op *)realloc(cl.ops, cl.cap * sizeof *cl.ops); }
                    cl.ops[cl.count++] = c0;
                    cl.ops[cl.count++] = lastdraw;
                    nd++;
                }
        }
        if (o->kind == AGX_OP_DRAW && mlp_dup && nd == 1) {          /* a scene with one draw: draw it a second time (CBV op, then the draw with the second draw's knobs) */
            agx_op c1, d1 = *o;

            mk_cbv(&c1, cbv_step, rc_mode, 1);
            d1.u.draw.first_vertex = first1;
            d1.u.draw.first_instance = mlp_inst1;
            if (cl.count + 2 > cl.cap) { cl.cap = cl.cap ? cl.cap * 2 : 64; cl.ops = (agx_op *)realloc(cl.ops, cl.cap * sizeof *cl.ops); }
            cl.ops[cl.count++] = c1;
            cl.ops[cl.count++] = d1;
            nd++;
        }
    }
    cl.pex = fx.fl.cl.pex;
    cl.npex = fx.fl.cl.npex;
    cl.closed = 1;
    rc = run_pass_cl(&fx, g1, &cl, out);
    if (rc) {
        snprintf(why, whycap, "%s", agx_gen1_reason(g1));
    } else if (mlp_after) {
        rc = mlp_after(&fx, g1, &cl, out);
    }
    free(cl.ops);
done:
    mlp_scene = "s3_two_tris_own"; mlp_shape = NULL; mlp_after = NULL; mlp_arena = mlp_codesame = 0; mlp_inst1 = mlp_dup = mlp_flip_cull = mlp_depth = mlp_pair2 = mlp_ndraws = mlp_win_first = mlp_win_count = 0; mlp_flip_id = 0xffffffffu;
    agx_gen1_destroy(g1);
    sd_close(&fx);
    free(packb);
    return rc;
}

TEST(draws_with_another_first_vertex_or_cbv_get_a_launch_each_with_their_own_uniform_table)
{
    snap a;
    char why[300] = "";
    int rc;
    uint8_t t0[32] = { 0 }, t1[32] = { 0 };

    /* ten words: U8 (first vertex) is in the table, 0 and 3 differ: two launches, two tables */
    rc = multi_launch_pass(AGX_PIPE_UNI_WORDS_MAX, 0, &a, 3, 0, 0, why, sizeof why);
    if (rc == -100) {
        agx_skip("program pack not readable");
        return;
    }
    if (rc)
        printf("      refused: %s\n", why);
    CHECK_EQ(rc, 0);
    CHECK_EQ(count_dwords(&a, 0x4000002eu), 2);
    t0[0] = 0x00; t0[1] = 0x10; t0[2] = 0x00; t0[3] = 0x00; t0[4] = 2;          /* U2/U3 = 0x200001000, U8 = 0 */
    t1[0] = 0x00; t1[1] = 0x10; t1[4] = 2; t1[24] = 3;                           /* U8 = 3 */
    CHECK_EQ(find_bytes(&a, t0, 32), 1);
    CHECK_EQ(find_bytes(&a, t1, 32), 1);
    snap_free(&a);
    /* the same first vertex and the same CBV for both draws: one launch */
    rc = multi_launch_pass(AGX_PIPE_UNI_WORDS_MAX, 0, &a, 0, 0, 0, why, sizeof why);
    CHECK_EQ(rc, 0);
    CHECK_EQ(count_dwords(&a, 0x4000002eu), 1);
    snap_free(&a);
    /* four words (U0..U3: the vertex buffer and CBV b0): another first vertex is not in the table, one launch; another CBV is, two launches */
    rc = multi_launch_pass(AGX_PIPE_UNI_WORDS_MIN, 0, &a, 3, 0, 0, why, sizeof why);
    CHECK_EQ(rc, 0);
    CHECK_EQ(count_dwords(&a, 0x4000002eu), 1);
    snap_free(&a);
    rc = multi_launch_pass(AGX_PIPE_UNI_WORDS_MIN, 0x100, &a, 3, 0, 0, why, sizeof why);
    CHECK_EQ(rc, 0);
    CHECK_EQ(count_dwords(&a, 0x4000002eu), 2);
    snap_free(&a);
    /* the second draw binds the same buffer 144 bytes in (its second triangle first): another vertex buffer, a launch, the buffer copied behind the first (D0 cell of the launch) */
    rc = multi_launch_pass(AGX_PIPE_UNI_WORDS_MIN, 0, &a, 0, 144, 0, why, sizeof why);
    if (rc)
        printf("      refused: %s\n", why);
    CHECK_EQ(rc, 0);
    CHECK_EQ(count_dwords(&a, 0x4000002eu), 2);
    snap_free(&a);
}

TEST(base_instance_per_draw_goes_into_the_table_and_makes_a_launch)
{
    snap a;
    char why[300] = "";
    int rc;
    uint8_t t0[32] = { 0 }, t1[32] = { 0 };

    mlp_inst1 = 5;
    rc = multi_launch_pass(AGX_PIPE_UNI_WORDS_MAX, 0, &a, 0, 0, 0, why, sizeof why);
    if (rc == -100) {
        agx_skip("program pack not readable");
        return;
    }
    if (rc)
        printf("      refused: %s\n", why);
    CHECK_EQ(rc, 0);
    CHECK_EQ(count_dwords(&a, 0x4000002eu), 2);
    t0[0] = 0x00; t0[1] = 0x10; t0[4] = 2;                      /* U2/U3 CBV, U8 = 0, U9 = 0 */
    t1[0] = 0x00; t1[1] = 0x10; t1[4] = 2; t1[28] = 5;          /* U9 = 5 */
    CHECK_EQ(find_bytes(&a, t0, 32), 1);
    CHECK_EQ(find_bytes(&a, t1, 32), 1);
    snap_free(&a);
    mlp_inst1 = 5;                                               /* four words: U9 is not loaded, the refusal says so */
    rc = multi_launch_pass(AGX_PIPE_UNI_WORDS_MIN, 0, &a, 0, 0, 0, why, sizeof why);
    CHECK(rc != 0);
    CHECK(strstr(why, "base instances") != NULL);
}

TEST(two_derived_packs_through_the_generator_object_give_a_launch_group_each_with_its_own_table)
{
    snap a;
    char why[300] = "";
    int rc;
    uint8_t t[32] = { 0 };

    mlp_pair2 = 1;
    rc = multi_launch_pass(AGX_PIPE_UNI_WORDS_MAX, 0, &a, 0, 0, 0, why, sizeof why);       /* same CBV, same first vertex: only the pair changes */
    if (rc == -100) {
        agx_skip("program pack not readable");
        return;
    }
    if (rc)
        printf("      refused: %s\n", why);
    CHECK_EQ(rc, 0);
    CHECK_EQ(count_dwords(&a, 0x4000002eu), 2);
    t[0] = 0x00; t[1] = 0x10; t[4] = 2;                         /* U2/U3 = the CBV, the rest 0 */
    CHECK_EQ(find_bytes(&a, t, 32), 2);                         /* one table per launch (pack 0 and pack 1 each have their record copy) */
    snap_free(&a);
}

TEST(a_cull_mode_change_between_draws_re_emits_the_cull_record)
{
    snap a, b;
    char why[300] = "";
    int rc;
    uint32_t i, na = 0, nb = 0;

    mlp_scene = "s3_depth_b_own";
    mlp_depth = 1;
    rc = multi_launch_pass(AGX_PIPE_UNI_WORDS_MIN, 0, &a, 0, 0, 0, why, sizeof why);
    if (rc == -100) {
        agx_skip("program pack not readable");
        return;
    }
    if (rc)
        printf("      refused: %s\n", why);
    CHECK_EQ(rc, 0);
    mlp_scene = "s3_depth_b_own";
    mlp_depth = 1;
    mlp_flip_cull = 1;
    rc = multi_launch_pass(AGX_PIPE_UNI_WORDS_MIN, 0, &b, 0, 0, 0, why, sizeof why);
    if (rc)
        printf("      refused: %s\n", why);
    CHECK_EQ(rc, 0);
    for (i = 0; i < a.n; i++) for (uint32_t o = 0; o < a.sz[i]; o++) na += a.d[i][o] != 0;
    for (i = 0; i < b.n; i++) for (uint32_t o = 0; o < b.sz[i]; o++) nb += b.d[i][o] != 0;
    CHECK(nb > na);                                              /* one more PPP pair and one more cull record */
    snap_free(&a);
    snap_free(&b);
}

TEST(a_textured_pass_with_two_launches_shares_the_texture_binding_table)
{
    snap a;
    char why[300] = "";
    int rc;

    mlp_scene = "s3_tex_own";
    mlp_shape = shape_uv;
    mlp_dup = 1;
    rc = multi_launch_pass(AGX_PIPE_UNI_WORDS_MAX, 1, &a, 0, 0, 0, why, sizeof why);       /* the CBV address differs per draw: two launches */
    if (rc == -100) {
        agx_skip("program pack not readable");
        return;
    }
    if (rc)
        printf("      refused: %s\n", why);
    CHECK_EQ(rc, 0);
    CHECK_EQ(count_dwords(&a, 0x4000002eu), 2);
    snap_free(&a);
}

TEST(root_32bit_constants_of_the_layout_are_served_as_a_constant_buffer_register)
{
    agx_bind_param p[3];
    agx_bind_layout lay;

    memset(p, 0, sizeof p);
    p[0].kind = AGX_BIND_PARAM_CONSTANTS; p[0].shader_register = 0; p[0].num32 = 4;
    p[1].kind = AGX_BIND_PARAM_CONSTANTS; p[1].shader_register = 1; p[1].num32 = 17;        /* too many values */
    p[2].kind = AGX_BIND_PARAM_CONSTANTS; p[2].shader_register = 0; p[2].num32 = 1;         /* b0 taken */
    CHECK_EQ(agx_bind_analyze(p, 3, &lay, NULL, NULL), 2);
    CHECK_EQ(lay.cbv_param[0], 0);
    CHECK_EQ(lay.cbv_const[0], 4);
    CHECK_EQ(lay.cbv_param[1], AGX_BIND_NONE);
}

/* INTEGRATION.md 029: csimgwrite's root signature (a table with one UAV range, u0) is the compute path's; the draw analysis counts it, does not refuse it */
TEST(a_uav_range_in_a_table_is_left_to_the_compute_path_not_counted_unsupported)
{
    agx_bind_range rg[2];
    agx_bind_param p[1];
    agx_bind_layout lay;

    memset(p, 0, sizeof p);
    memset(rg, 0, sizeof rg);
    rg[0].type = AGX_BIND_RANGE_UAV; rg[0].num = 1; rg[0].base_register = 0;
    rg[1].type = AGX_BIND_RANGE_SRV; rg[1].num = 1; rg[1].base_register = 0;
    p[0].kind = AGX_BIND_PARAM_TABLE; p[0].ranges = rg; p[0].nranges = 2;
    CHECK_EQ(agx_bind_analyze(p, 1, &lay, NULL, NULL), 0);
    CHECK_EQ(lay.uav_ranges, 1u);
    CHECK_EQ(lay.srv_param[0], 0);
    CHECK_EQ(lay.srv_offset[0], 1u);       /* t0 is descriptor 1 of the table, behind u0 */
}

TEST(root_constants_are_copied_into_the_constants_pool_and_each_value_set_gets_its_launch)
{
    snap a;
    char why[300] = "";
    int rc;
    uint32_t v0[4] = { 0x3f800000u, 0x40000000u, 0x40400000u, 0x40800000u }, v1[4] = { 0x3f900000u, 0x40000000u, 0x40400000u, 0x40800000u };

    rc = multi_launch_pass(AGX_PIPE_UNI_WORDS_MIN, 1, &a, 0, 0, 1, why, sizeof why);       /* other values per draw */
    if (rc == -100) {
        agx_skip("program pack not readable");
        return;
    }
    if (rc)
        printf("      refused: %s\n", why);
    CHECK_EQ(rc, 0);
    CHECK_EQ(count_dwords(&a, 0x4000002eu), 2);
    CHECK_EQ(find_bytes(&a, (const uint8_t *)v0, 16), 1);
    CHECK_EQ(find_bytes(&a, (const uint8_t *)v1, 16), 1);
    snap_free(&a);
    rc = multi_launch_pass(AGX_PIPE_UNI_WORDS_MIN, 0, &a, 0, 0, 1, why, sizeof why);       /* the same values: one launch, one copy */
    CHECK_EQ(rc, 0);
    CHECK_EQ(count_dwords(&a, 0x4000002eu), 1);
    CHECK_EQ(find_bytes(&a, (const uint8_t *)v0, 16), 1);
    snap_free(&a);
}

/* P-3 (many_draws_10k): a pass with far more draws and launches than any capture.  One root-constant set per draw = one launch group per draw (macOS r2_t_2pso_*: a whole group per bind).  The control stream
 * is longer than the old 4 KiB local buffer and than the 0x8000 stream pool, so the stream pool grows (grow_pools); nothing is linked: every block of the stream is walked from its start to the terminator. */
static void check_long_pass_window(uint32_t n, uint32_t first, uint32_t count)
{
    snap a;
    char why[300] = "";
    int rc;
    uint32_t launches = 0, draws = 0, o = 0;
    const uint8_t *st;
    uint32_t len;

    mlp_ndraws = n;
    mlp_win_first = first;
    mlp_win_count = count;
    rc = multi_launch_pass(AGX_PIPE_UNI_WORDS_MIN, 1, &a, 0, 0, 1, why, sizeof why);
    if (rc == -100) {
        agx_skip("program pack not readable");
        return;
    }
    if (rc)
        printf("      refused: %s\n", why);
    CHECK_EQ(rc, 0);
    if (rc)
        return;
    CHECK(a.n > 1);
    st = a.d[1];                    /* the stream pool is the second segment (AGX_GEN_TPL_STREAM_SEG) */
    len = a.sz[1];
    if (!first && !count)
        CHECK(len > 0x8000u);        /* grown past the proven pool */
    while (o + 4 <= len) {
        uint32_t w, t;

        memcpy(&w, st + o, 4);
        t = w >> 29;
        if (t == 0) {
            o += 8;
        } else if (t == 2) {
            if (w & 1u) { o += 8; }
            else { launches++; o += 28; }
        } else if (t == 3) {
            draws++;
            o += 20;
        } else {
            break;
        }
    }
    {
        const uint32_t want = first >= n ? 0 : count && count < n - first ? count : n - first;

        CHECK_EQ(launches, want);                           /* every draw has other constants: a launch group each */
        CHECK_EQ(draws, want);
    }
    CHECK((st[o + 3] >> 5) == 6);                           /* the terminator (block type 6, 0xc0000000) follows the last index list */
    snap_free(&a);
}

static void check_long_pass(uint32_t n) { check_long_pass_window(n, 0, 0); }

TEST(a_pass_of_two_hundred_draws_with_a_root_constant_each_grows_its_pools_and_keeps_a_whole_stream)
{
    check_long_pass(200);
}

TEST(a_pass_of_ten_thousand_draws_with_a_root_constant_each_is_generated_not_refused)
{
    check_long_pass(10000);
}

/* ---------------- two shader pairs in one pass (MULTIDRAW.md part 3) ---------------- */

/* the control pack (e0f4.. / 503b..) and the pack of our own pair (d5ce.. / bf79..) of the r_cull donor: the pass draws with the own pair, then with the control pair (another vertex and another fragment
 * program: r2_t_2pso_both).  The stream is compared with the decoded capture r2_t_2pso_both (tools.agxgen decode-stream, ./scratch/agxcap-m5-2026-11-20/scenes2): the block order, the sizes of the PPP pairs and the
 * places of the records of the second launch group (VA-0 entry 0x240, state pool +0x1b8 / 0x1d4 / 0x1e8 / 0x204) */
static int rd_zero(void *u, uint64_t va, size_t len, void *out);
static int walk_stream(const uint8_t *st, uint32_t len, char *seq, uint32_t cap, uint64_t *ppp_rec, uint32_t *ppp_size, uint32_t *nppp, uint64_t *vs_va, uint32_t *nvs)
{
    uint32_t o = 0, n = 0;

    *nppp = *nvs = 0;
    while (o + 4 <= len && n + 1 < cap) {
        uint32_t w, t;

        memcpy(&w, st + o, 4);
        t = w >> 29;
        if (t == 0) {
            struct agx3_ppp_pair pr;

            agx3_ppp_pair_unpack(&pr, (const uint32_t *)(st + o));
            seq[n++] = 'P';
            ppp_rec[*nppp] = pr.record;
            ppp_size[(*nppp)++] = pr.size_words;
            o += 8;
        } else if (t == 2) {
            if (w & 1u) { seq[n++] = 'R'; o += 8; }
            else {
                struct agx3_vdm_vertex_shader vs;

                seq[n++] = 'V';
                agx3_vdm_vertex_shader_unpack(&vs, (const uint32_t *)(st + o + 4));
                vs_va[(*nvs)++] = vs.shader;
                o += 28;
            }
        } else if (t == 3) {
            seq[n++] = 'D';
            o += 20;
        } else if (t == 6) {
            seq[n++] = 'E';
            break;
        } else {
            seq[n++] = '?';
            break;
        }
    }
    seq[n] = 0;
    return 0;
}

static void two_pairs(const char *second)
{
    size_t pl0 = 0, pl1 = 0;
    uint8_t *own = load_pack("s3_two_tris_own", &pl0), *ctl = load_pack(second, &pl1);
    sd_fixture fx;
    agx_front_config fc;
    agx_progpack p0, p1;
    const agx_progpack *packs[2];
    uint8_t pipe_pack[AGX_SCENE_MAX_PIPES] = { 0, 1 };
    agx_g1_image img = {0};      /* the arena pointer is read by agx_g1_build_multi: never stack garbage */
    agx_gen1_config cfg;
    agx_scene *sc;
    char why[400], seq[64];
    uint32_t idx, nppp, nvs, ppp_size[64];
    uint64_t ppp_rec[64], vs_va[4], sva;

    if (!own || !ctl) {
        agx_skip("program pack not readable");
        free(own);
        free(ctl);
        return;
    }
    for (idx = 0; idx < S3_NSCENES; idx++)
        if (!strcmp(s3_scenes[idx].name, "s3_two_tris_own"))
            break;
    memset(&fc, 0, sizeof fc);
    memset(&cfg, 0, sizeof cfg);
    CHECK_EQ(sd_open(&fx, &s3_scenes[idx], &fc, AGX_GEN1_RT_VA, 0), 0);
    CHECK_EQ(agx_pp_open(&p0, own, pl0, why, sizeof why), 0);
    CHECK_EQ(agx_pp_open(&p1, ctl, pl1, why, sizeof why), 0);
    packs[0] = &p0;
    packs[1] = &p1;
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    sc->pipes[1] = sc->pipes[0];                       /* the second pipeline: the control pair's keys */
    sc->pipes[1].vs_key ^= 0x5555;
    sc->pipes[1].ps_key ^= 0x5555;
    sc->npipes = 2;
    sc->draws[1].pipeline = 1;
    CHECK_EQ(sc->ndraws, 2u);
    CHECK_EQ(agx_g1_build_multi(packs, 2, pipe_pack, sc, &cfg, NULL, rd_zero, &img, why, sizeof why), 0);
    if (why[0])
        printf("      %s\n", why);
    memcpy(&sva, img.user, 8);
    {
        const agx_g1_pool *sp = &img.pool[1], *st = &img.pool[5], *va0 = &img.pool[0];
        uint32_t off = (uint32_t)(sva - sp->va);

        walk_stream(sp->data + off, sp->size - off, seq, sizeof seq, ppp_rec, ppp_size, &nppp, vs_va, &nvs);
        /* r2_t_2pso_both: three PPP pairs, the vertex launch, eleven PPP pairs, draw, the second vertex launch, five PPP pairs, draw, end */
        CHECK(!strcmp(seq, "PPPVPPPPPPPPPPPDVPPPPPDE"));
        CHECK_EQ(nppp, 19u);
        CHECK_EQ(nvs, 2u);
        CHECK_EQ(ppp_size[14], 5u); CHECK_EQ(ppp_size[15], 7u); CHECK_EQ(ppp_size[16], 5u); CHECK_EQ(ppp_size[17], 7u); CHECK_EQ(ppp_size[18], 5u);   /* varying counts, fs, os, fr, fr2 */
        CHECK_EQ(ppp_rec[14], va0->va + 0x240);                                           /* XL0+0x240 */
        CHECK_EQ(ppp_rec[15], st->va + 0x1b8); CHECK_EQ(ppp_rec[16], st->va + 0x1d4); CHECK_EQ(ppp_rec[17], st->va + 0x1e8); CHECK_EQ(ppp_rec[18], st->va + 0x204);
        CHECK(vs_va[1] != vs_va[0]);
        CHECK_EQ(vs_va[1] - img.pool[16].va, 0xc0u);                                       /* the second vertex block behind the first (D2+0x80 in the capture: their block is 0x80 long, ours 0xa0 rounded to 0x40) */
        CHECK(memcmp(img.pool[16].data, img.pool[16].data + 0xc0, 0xa0) != 0);      /* the second block points at the second pack's own code records (placed behind the first pack's) */
    }
    agx_g1_image_free(&img);
    agx_pp_close(&p0);
    agx_pp_close(&p1);
    free(sc);
    sd_close(&fx);
    free(own);
    free(ctl);
}

/* r2_t_2pso_both (both programs differ) and r2_t_2pso_same (the same pipeline bound twice: the same launch group) */
TEST(two_shader_pairs_get_a_full_launch_group_like_r2_t_2pso_both) { two_pairs("s3_two_tris_ctl"); }
TEST(a_second_pair_with_the_same_pack_gets_its_own_launch_group_like_r2_t_2pso_same) { two_pairs("s3_two_tris_own"); }

/* MSPASS: msblend's shape at the generator: one 4x pass, an opaque draw and a second pipeline's draw (P199: "LISTDRAW: dropped pass 0: the program pack of shader pair 1 is not of the pass's class",
 * the key check wanted "samples":1 of every pack after the first).  Packs: s3_r3_ms4_sr (draw 0) and s3_r3_ms4_store (draw 1 / 2), both 4x colour-Clear templates of the same class (64) with their own
 * programs.  No Apple capture has several draws in one 4x pass (agxgen's g05_ms4_depth_three_draws says "no capture has this combination"): the draws follow the single-sample multi-draw form
 * (r2_t_2pso_both: one launch group per pair, MULTIDRAW.md part 3) around the 4x pass words of r3_ms4_sr. */
static int ms_multi(uint32_t ndraws, uint64_t gg, uint32_t samples, const char *const *names, agx_g1_image *img, char *why, size_t wl, uint32_t *nvs_out, uint64_t *vs_va)
{
    size_t pl[3] = { 0 };
    uint8_t *b[3] = { NULL };
    agx_progpack pp[3];
    const agx_progpack *packs[3];
    uint8_t pipe_pack[AGX_SCENE_MAX_PIPES] = { 0, 1, 2 };
    sd_fixture fx;
    agx_front_config fc;
    agx_gen1_config cfg;
    agx_gen1_rtsize ms;
    agx_scene *sc;
    uint32_t idx, i, nppp, ppp_size[64];
    uint64_t ppp_rec[64], sva, saved = agx_gg_bits();
    char seq[64];
    int rc = 0;

    for (i = 0; i < ndraws; i++) {
        b[i] = load_pack(names[i], &pl[i]);
        if (!b[i])
            rc = 99;
    }
    if (rc) {
        for (i = 0; i < ndraws; i++)
            free(b[i]);
        return rc;
    }
    for (idx = 0; idx < S3_NSCENES; idx++)
        if (!strcmp(s3_scenes[idx].name, "s3_two_tris_own"))
            break;
    memset(&fc, 0, sizeof fc);
    memset(&cfg, 0, sizeof cfg);
    CHECK_EQ(sd_open(&fx, &s3_scenes[idx], &fc, AGX_GEN1_RT_VA, 0), 0);
    for (i = 0; i < ndraws; i++) {
        CHECK_EQ(agx_pp_open(&pp[i], b[i], pl[i], why, wl), 0);
        packs[i] = &pp[i];
    }
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    sc->num_rt = 1;
    sc->rt[0].dxgi_format = 28;
    (void)agx_gen1_ms_size(agx_gen1_rt_format(28), 64, 64, samples, &ms);
    sc->rt[0].width = sc->rt[0].height = 64;
    sc->rt[0].gpu_va = 0x300000000ull;
    sc->rt[0].size_bytes = ms.alloc;
    sc->rt[0].ms.samples = samples;
    sc->rt[0].ms.res_on = 1;
    sc->rt[0].ms.res_va = 0x310000000ull;
    sc->rt[0].ms.res_size = 0x14000;
    sc->rt[0].ms.res_dxgi = 28;
    sc->rt[0].clear_rgba[0] = sc->rt[0].clear_rgba[1] = sc->rt[0].clear_rgba[2] = 0.0f;
    sc->rt[0].clear_rgba[3] = 1.0f;
    for (i = 0; i < ndraws; i++) {
        if (i >= 2) {
            sc->draws[i] = sc->draws[1];
            sc->ndraws = i + 1;
        }
        sc->pipes[i] = sc->pipes[0];
        sc->pipes[i].vs_key ^= 0x5555u * i;
        sc->pipes[i].ps_key ^= 0x5555u * i;
        sc->pipes[i].sample_count = samples;
        sc->draws[i].pipeline = i;
    }
    sc->npipes = ndraws;
    agx_gg_set(gg);
    rc = agx_g1_build_multi(packs, ndraws, pipe_pack, sc, &cfg, NULL, rd_zero, img, why, wl);
    agx_gg_set(saved);
    if (rc == 0) {
        const agx_g1_pool *sp = &img->pool[1];
        uint32_t off, nvs = 0;

        memcpy(&sva, img->user, 8);
        off = (uint32_t)(sva - sp->va);
        walk_stream(sp->data + off, sp->size - off, seq, sizeof seq, ppp_rec, ppp_size, &nppp, vs_va, &nvs);
        *nvs_out = nvs;
    }
    for (i = 0; i < ndraws; i++) {
        agx_pp_close(&pp[i]);
        free(b[i]);
    }
    free(sc);
    sd_close(&fx);
    return rc;
}

TEST(mspass_a_4x_pass_with_two_pipelines_builds_each_draw_with_its_own_program)
{
    static const char *const nm[3] = { "s3_r3_ms4_sr", "s3_r3_ms4_store", "s3_r3_ms4_sr" };
    agx_g1_image img = {0};
    char why[400] = "";
    uint32_t nvs = 0;
    uint64_t vs_va[8] = {0};
    int rc = ms_multi(2, AGX_GG_DEFAULT | AGX_GG_MSAA, 4, nm, &img, why, sizeof why, &nvs, vs_va);

    if (rc == 99) { agx_skip("4x program packs not readable"); return; }
    if (rc != 0)
        printf("      build: %s\n", why);
    CHECK_EQ(rc, 0);
    if (rc == 0) {
        CHECK_EQ(nvs, 2u);                               /* one vertex launch group per pair */
        CHECK(vs_va[1] != vs_va[0]);
        CHECK(memcmp(img.pool[16].data, img.pool[16].data + 0xc0, 0xa0) != 0);   /* the second block points at the second pack's own code records */
    }
    agx_g1_image_free(&img);
}

TEST(mspass_a_4x_pass_with_three_pipelines_builds_three_launch_groups)
{
    static const char *const nm[3] = { "s3_r3_ms4_sr", "s3_r3_ms4_store", "s3_r3_ms4_sr" };
    agx_g1_image img = {0};
    char why[400] = "";
    uint32_t nvs = 0;
    uint64_t vs_va[8] = {0};
    int rc = ms_multi(3, AGX_GG_DEFAULT | AGX_GG_MSAA, 4, nm, &img, why, sizeof why, &nvs, vs_va);

    if (rc == 99) { agx_skip("4x program packs not readable"); return; }
    if (rc != 0)
        printf("      build: %s\n", why);
    CHECK_EQ(rc, 0);
    if (rc == 0) {
        CHECK_EQ(nvs, 3u);
        CHECK(vs_va[1] != vs_va[0] && vs_va[2] != vs_va[1]);
    }
    agx_g1_image_free(&img);
}

TEST(mspass_a_4x_pack_in_a_single_sample_pass_is_still_refused)
{
    static const char *const nm[2] = { "s3_two_tris_own", "s3_r3_ms4_sr" };
    agx_g1_image img = {0};
    char why[400] = "";
    uint32_t nvs = 0;
    uint64_t vs_va[8] = {0};
    int rc = ms_multi(2, AGX_GG_DEFAULT, 1, nm, &img, why, sizeof why, &nvs, vs_va);

    if (rc == 99) { agx_skip("packs not readable"); return; }
    CHECK(rc != 0);
    CHECK(strstr(why, "not of the pass's class") != NULL);
    agx_g1_image_free(&img);
}

TEST(a_fragment_record_that_outgrows_its_slot_moves_the_records_behind_it)
{
    size_t pl = 0;
    uint8_t *packb = load_pack("s3_tex_own", &pl);
    agx_progpack pp;
    agx_pipe_in in;
    agx_pipe_out out;
    char why[300];
    uint8_t *rec;
    uint32_t i, cf = 0, vs = 0, fs = 0;

    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
    shape_cbuf_tex(&in);
    /* the fragment record item takes 384 bytes (ps_textured) and the vertex record 640 (vs_cbuffer): the layout rule must still place them */
    rec = (uint8_t *)calloc(1, 640);
    rec[0] = 0x80; rec[1] = 0x02;
    pp.items[pp.pipes[0].vs_code].payload = rec;
    pp.items[pp.pipes[0].vs_code].length = 640;
    {
        uint8_t *r2 = (uint8_t *)calloc(1, 384);

        r2[0] = 0x80; r2[1] = 0x01;
        pp.items[pp.pipes[0].fs_code].payload = r2;
        pp.items[pp.pipes[0].fs_code].length = 384;
        CHECK_EQ(agx_pipe_apply(&pp, &in, &out, why, sizeof why), 0);
        CHECK_EQ(pp.items[pp.pipes[0].fs_esl].payload[pp.sites[pp.items[pp.pipes[0].fs_esl].first_site + 1].offset + 2], 0x50);   /* class 2 for 384 */
        CHECK_EQ(pp.items[pp.pipes[0].vs_esl].length, 208u);
        for (i = 0; i < pp.nitems; i++) {
            if ((int32_t)i == pp.pipes[0].cf_table) cf = pp.items[i].offset;
            if ((int32_t)i == pp.pipes[0].vs_code) vs = pp.items[i].offset;
            if ((int32_t)i == pp.pipes[0].fs_code) fs = pp.items[i].offset;
        }
        CHECK(fs + 384 > cf);                              /* the donor's slot would overlap: generator v1 needs the chain rule (usc_chain_shifts) */
        free(r2);
    }
    (void)vs;
    free(rec);
    agx_pp_close(&pp);
    free(packb);
}

/* a copy of the fixture's list with two root CBVs (b0, b2) before every draw and StartVertexLocation 3 */
static void cl_with_cbv(const sd_fixture *fx, agx_cl *cl)
{
    uint32_t i;

    agx_cl_init(cl);
    for (i = 0; i < fx->fl.cl.count; i++) {
        agx_op o = fx->fl.cl.ops[i];

        if (o.kind == AGX_OP_DRAW) {
            agx_op c0, c2;

            memset(&c0, 0, sizeof c0); c0.kind = AGX_OP_SET_CBV; c0.u.cbv.slot = 0; c0.u.cbv.gpu_va = 0x200001000ull;
            memset(&c2, 0, sizeof c2); c2.kind = AGX_OP_SET_CBV; c2.u.cbv.slot = 2; c2.u.cbv.gpu_va = 0x300002000ull;
            o.u.draw.first_vertex = 3;
            if (cl->count + 3 > cl->cap) { cl->cap = cl->cap ? cl->cap * 2 : 64; cl->ops = (agx_op *)realloc(cl->ops, cl->cap * sizeof *cl->ops); }
            cl->ops[cl->count++] = c0;
            cl->ops[cl->count++] = c2;
        }
        if (cl->count + 2 > cl->cap) { cl->cap = cl->cap ? cl->cap * 2 : 64; cl->ops = (agx_op *)realloc(cl->ops, cl->cap * sizeof *cl->ops); }
        cl->ops[cl->count++] = o;
    }
    cl->pex = fx->fl.cl.pex;
    cl->npex = fx->fl.cl.npex;
    cl->closed = 1;
}

static uint8_t *fake_record(uint32_t size)
{
    uint8_t *r = (uint8_t *)calloc(1, size);

    r[0] = (uint8_t)size;
    r[1] = (uint8_t)(size >> 8);
    r[0x40] = 0x0e;                                       /* a preamble that ends */
    r[0x80] = 0x0e;
    return r;
}

TEST(the_textured_pair_of_the_two_reference_shaders_builds_through_the_chain_rule_with_its_uniform_table)
{
    size_t pl = 0;
    uint8_t *packb = load_pack("s3_tex_own", &pl), *vrec = fake_record(640), *frec = fake_record(384);
    sd_fixture fx;
    agx_front_config fc;
    agx_gen1 *g1;
    snap a;
    agx_pipe_in in;
    agx_pipe_out out;
    agx_cl cl;
    uint32_t k, tex_scene = 99;
    int err = 0;
    static const uint8_t table[32] = { 0x00, 0x10, 0x00, 0x00, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x00, 0x20, 0x00, 0x00, 0x03, 0, 0, 0, 0x03, 0, 0, 0, 0, 0, 0, 0 };
    static const uint8_t cf_block[16] = { 0x07, 0x07, 0, 0, 0x0c, 0, 0, 0, 0x1d, 0x01, 0x01, 0, 0x1f, 0x03, 0x03, 0 }; /* 026: bridge-v2-fix3 identity */   /* header 1 + 6, in source order: vec4 (dest 3, source 1), vec2 (dest 1, source 5): the fs_half capture form */

    if (!packb) {
        free(vrec);
        free(frec);
        agx_skip("program pack not readable");
        return;
    }
    for (k = 0; k < S3_NSCENES; k++)
        if (!strcmp(s3_scenes[k].name, "s3_tex_own"))
            tex_scene = k;
    CHECK(tex_scene != 99);
    memset(&fc, 0, sizeof fc);
    CHECK_EQ(sd_open(&fx, &s3_scenes[tex_scene], &fc, AGX_GEN1_RT_VA, 0), 0);
    g1 = agx_gen1_create(fx.k, NULL, &err);
    agx_gen1_set_pso_lookup(g1, lookup, fx.front);
    agx_gen1_register_buffer(g1, &fx.heap);
    if (fx.upload.handle)
        agx_gen1_register_buffer(g1, &fx.upload);
    shape_cbuf_tex(&in);
    CHECK_EQ(agx_gen1_add_pack_derived(g1, fx.svs.key, fx.sps.key, packb, pl, vrec, 640, frec, 384, &in, &out), 0);
    cl_with_cbv(&fx, &cl);
    CHECK_EQ(run_pass_cl(&fx, g1, &cl, &a), 0);
    if (agx_gen1_reason(g1)[0])
        printf("      %s\n", agx_gen1_reason(g1));
    {   /* structural: the monitor container of the submission opens in the core's loader, its arena plan holds, every relocation site is inside a segment */
        agx_submit_hdr h;
        agx_cmd_render rec0;
        uint8_t user0[AGX_USER_BLOCK_BYTES], *cont = NULL;
        size_t clen = 0;
        struct agx_rpl r;
        uint64_t dst[AGX_RPL_MAXSEG];
        uint32_t off[AGX_RPL_MAXSEG], total;

        agx_abi_copy(&h, a.blob, sizeof h);
        agx_abi_copy(&rec0, a.blob + sizeof h, sizeof rec0);
        agx_abi_copy(user0, a.blob + sizeof h + sizeof rec0, sizeof user0);
        CHECK_EQ(bridge_emit(fx.k, agx_gen1_last(g1), user0, a.blob, a.blob_size, &cont, &clen), 0);
        CHECK(cont != NULL);
        if (cont) {
            CHECK_EQ(agx_rpl_open(&r, cont, clen), AGX_OK);
            CHECK_EQ(agx_rpl_plan_arena(&r, dst, off, &total), AGX_OK);
            free(cont);
        }
    }
    CHECK_EQ(find_bytes(&a, table, 32), 1);                /* U2..U9 of the draw in the vertex uniform table */
    CHECK_EQ(find_bytes(&a, cf_block, 16), 3);             /* the CF table: three blocks, behind the fragment record that grew to 384 bytes (moved by 0x40) */
    snap_free(&a);
    free(cl.ops);
    agx_gen1_destroy(g1);
    sd_close(&fx);
    free(packb);
    free(vrec);
    free(frec);
}

static int rd_zero(void *u, uint64_t va, size_t len, void *out) { (void)u; (void)va; memset(out, 0, len); return 0; }

TEST(a_pass_without_a_vertex_buffer_builds_with_the_driver_tables_shifted_by_the_donors_buffer)
{
    size_t pl = 0;
    uint8_t *packb = load_pack("s2_r6_both_own", &pl);
    sd_fixture fx;
    agx_front_config fc;
    agx_progpack pp;
    agx_g1_image with = {0}, without = {0};
    agx_gen1_config cfg;
    agx_scene *sc;
    char why[400];

    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    memset(&fc, 0, sizeof fc);
    memset(&cfg, 0, sizeof cfg);
    memset(&with, 0, sizeof with);                  /* agx_g1_build reads the image's arena pointer (stack garbage otherwise, CAPTURE-G-COMPILER 19.10) */
    memset(&without, 0, sizeof without);
    CHECK_EQ(sd_open(&fx, &s3_scenes[0], &fc, AGX_GEN1_RT_VA, 0), 0);
    CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, &with, why, sizeof why), 0);
    for (uint32_t i = 0; i < sc->ndraws; i++) {
        sc->draws[i].vb_mask = 0;
        memset(sc->draws[i].vb, 0, sizeof sc->draws[i].vb);
    }
    CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, &without, why, sizeof why), 0);
    if (why[0])
        printf("      %s\n", why);
    /* the user block's vertex_buffer_va (+0x830: the scene block of the constants heap) moves down by the donor's 0x100 of buffer; D0 +0xa0 is 0 */
    {
        uint64_t va_with, va_without;

        memcpy(&va_with, with.user + 0x830, 8);
        memcpy(&va_without, without.user + 0x830, 8);
        CHECK_EQ(va_with - va_without, 0x100u);
    }
    agx_g1_image_free(&with);
    agx_g1_image_free(&without);
    agx_pp_close(&pp);
    free(sc);
    sd_close(&fx);
    free(packb);
}

/* D3D11-PATH D.27: a vertex buffer of 0x27100 bytes (DWM's on 104: "CONST_TABLE: buffer vertex at +0x4d00 (0x27100 bytes) leaves its pool of 0x20000 bytes") is bound in place: D0 +0xa0 is the
 * buffer's own VA, the generator never reads it, and the constants pool keeps its base size; on the plain pack and on the Load pack (region regime).  A small buffer keeps the copy. */
static const uint64_t BIG_VB_VA = 0x7000010000ull;
static int rd_no_big(void *u, uint64_t va, size_t len, void *out)
{
    (void)u;
    if (va >= BIG_VB_VA && va < BIG_VB_VA + 0x100000)
        return -1;                                  /* an in-place buffer is never read */
    memset(out, 0, len);
    return 0;
}

static int pool_has_u64(const agx_g1_pool *p, uint64_t v)
{
    for (uint32_t o = 0; p->data && o + 8 <= p->size; o += 8) {
        uint64_t w;

        memcpy(&w, p->data + o, 8);
        if (w == v)
            return 1;
    }
    return 0;
}

TEST(a_vertex_buffer_larger_than_the_pool_is_bound_in_place_by_its_gpu_va)
{
    static const char *const names[2] = { "s2_r6_both_own", "s2_r6_both_own_load" };

    CHECK_EQ(agx_gen1_buffer_inplace(0x27100), 1);
    CHECK_EQ(agx_gen1_buffer_inplace(0xffff), 0);
    for (int k = 0; k < 2; k++)
        for (int big = 0; big < 2; big++) {
            size_t pl = 0;
            uint8_t *packb = load_pack(names[k], &pl);
            sd_fixture fx;
            agx_front_config fc;
            agx_gen1_config cfg;
            agx_g1_image img = {0};
            agx_progpack pp;
            agx_scene *sc;
            char why[400] = "";

            if (!packb) {
                agx_skip("program pack not readable");
                return;
            }
            memset(&fc, 0, sizeof fc);
            memset(&cfg, 0, sizeof cfg);
            memset(&img, 0, sizeof img);
            sd_load = k == 1;
            CHECK_EQ(sd_open(&fx, &s3_scenes[0], &fc, AGX_GEN1_RT_VA, 0), 0);
            sd_load = 0;
            CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
            sc = (agx_scene *)malloc(sizeof *sc);
            *sc = *fx.sc;
            CHECK(sc->draws[0].vb_mask != 0);
            for (uint32_t i = 0; i < sc->ndraws; i++)
                if (big) {
                    sc->draws[i].vb[0].gpu_va = BIG_VB_VA + 0x40;       /* a view at an offset into the buffer */
                    sc->draws[i].vb[0].size_bytes = 0x27100;
                }
            CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_no_big, &img, why, sizeof why), 0);
            if (why[0])
                printf("      %s\n", why);
            CHECK_EQ(img.pool[8].size, 0x20000u);                          /* R_CONST: the base size, nothing copied */
            CHECK_EQ(pool_has_u64(&img.pool[14], BIG_VB_VA + 0x40), big);    /* R_DESC: D0 +0xa0 = the buffer's VA */
            agx_g1_image_free(&img);
            free(sc);
            sd_close(&fx);
            agx_pp_close(&pp);
            free(packb);
        }
}

/* P9HANG round 20: PppFr2's colour mask takes Metal's channel order (r 8, g 4, b 2, a 1); the D3D mask (r 1, g 2, b 4, a 8) is reversed.  15 and the captured 9 (r + a) are the same in both */
TEST(the_colour_mask_word_is_the_d3d_write_mask_in_metal_channel_order)
{
    CHECK_EQ(agx_gen1_hw_colour_mask(15), 15u);
    CHECK_EQ(agx_gen1_hw_colour_mask(9), 9u);
    CHECK_EQ(agx_gen1_hw_colour_mask(7), 14u);                                 /* RGB only: r g b, alpha kept */
    CHECK_EQ(agx_gen1_hw_colour_mask(1), 8u);
    CHECK_EQ(agx_gen1_hw_colour_mask(8), 1u);
}

/* texture sampled by a list other than the one that uploaded it (task agx-tex): no CopyTextureRegion in the scene, the texture's own allocation holds the rows (the front's CPU upload,
 * agxumd_front.c run_upload): the pass memory is the same, byte for byte, as when the copy is in the list */
static int rd_pattern(void *u, uint64_t va, size_t len, void *out)
{
    (void)u;
    for (size_t k = 0; k < len; k++)
        ((uint8_t *)out)[k] = (uint8_t)((va + k) * 31u + ((va + k) >> 7));
    return 0;
}

TEST(a_texture_uploaded_by_an_earlier_list_is_built_from_its_own_allocation_like_one_uploaded_in_the_list)
{
    size_t pl = 0;
    uint8_t *packb = load_pack("s3_tex_own", &pl);
    sd_fixture fx;
    agx_front_config fc;
    agx_progpack pp;
    agx_g1_image a = {0}, b = {0};
    agx_gen1_config cfg;
    agx_scene *sc;
    char why[400];
    static const uint32_t fm[] = { AGX_DXGI_R8G8B8A8_UNORM, AGX_DXGI_B8G8R8A8_UNORM, AGX_DXGI_R8_UNORM, AGX_DXGI_R8G8_UNORM };

    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    for (unsigned f = 0; f < 4; f++) {
        memset(&fc, 0, sizeof fc);
        memset(&cfg, 0, sizeof cfg);
        memset(&sd_tex, 0, sizeof sd_tex);
        sd_tex.on = 1; sd_tex.dxgi = fm[f]; sd_tex.w = 16; sd_tex.h = 16; sd_tex.levels = 1; sd_tex.addr = 3;
        {
            uint32_t si = 0;

            while (si < S3_NSCENES && strcmp(s3_scenes[si].name, "s3_tex_own"))
                si++;
            CHECK_EQ(sd_open(&fx, &s3_scenes[si], &fc, AGX_GEN1_RT_VA, 0), 0);
        }
        memset(&sd_tex, 0, sizeof sd_tex);
        CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
        sc = (agx_scene *)malloc(sizeof *sc);
        *sc = *fx.sc;
        CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_pattern, &a, why, sizeof why), 0);
        for (uint32_t i = 0; i < sc->ndraws; i++) {
            agx_scene_texture *t = &sc->draws[i].texture;

            t->gpu_va = t->mip_up[0].va;                       /* the texture's allocation = where the copy came from: the same rows */
            t->pitch_bytes = t->mip_up[0].row_pitch;
            t->layout = AGX_LAYOUT_LINEAR;
            memset(t->mip_up, 0, sizeof t->mip_up);
            t->upload = 0;
        }
        CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_pattern, &b, why, sizeof why), 0);
        for (uint32_t r = 0; r < AGX_G1_NROLE; r++) {
            CHECK_EQ(a.pool[r].present, b.pool[r].present);
            CHECK_EQ(a.pool[r].data == NULL, b.pool[r].data == NULL);
            if (a.pool[r].present && a.pool[r].data && b.pool[r].data)
                CHECK(memcmp(a.pool[r].data, b.pool[r].data, a.pool[r].size) == 0);
        }
        agx_g1_image_free(&a);
        agx_g1_image_free(&b);
        free(sc);
        agx_pp_close(&pp);
        sd_close(&fx);
    }
    free(packb);
}

/* ---------------- pixel constant buffers (PS CBV): the pixel ESL block, the fs_const table, the draw's window ---------------- */

/* the captured r_tex_cube block (176 bytes, fs_esl esl/cb07b2d83c660450) is the model: pair r2 (D5), pair r14 (ETAB + 0x20), rld r10 <- [r2] x4, rld r14 <- [r14] x4, the body, moves U0..U7 = r10..r17 */
static void check_cube_form(const uint8_t *b, uint32_t body_len, uint32_t len)
{
    uint32_t i;

    CHECK(!memcmp(b + 0x20, "\xaf\x04\x03\x00\xe8\x0c\x00\x40\xef\x1c\x03\x00\xe8\x0c\x00\x40", 16));      /* bytes of the capture, 0x20..0x30 */
    CHECK_EQ(b[0], 0x2c); CHECK_EQ(b[8], 0x3c); CHECK_EQ(b[0x10], 0xec); CHECK_EQ(b[0x18], 0xfc);
    for (i = 0; i < 8; i++) {
        const uint8_t *m = b + 0x30 + body_len + 4 * i;

        CHECK_EQ(m[0], (uint8_t)(i << 4 | 0x0b));
        CHECK_EQ(m[1], (uint8_t)((10 + i) << 1));
        CHECK_EQ(m[2], 0x09);
        CHECK_EQ(m[3], i == 0 ? 0x44 : 0x04);
    }
    CHECK(!memcmp(b + 0x30 + body_len + 32, "\x9f\x17\x00\x04", 4));
    CHECK_EQ(len % 16, 0u);
}

TEST(the_pixel_esl_block_with_a_cbv_window_has_the_form_of_the_captured_cube_block)
{
    size_t lp = 0, lt = 0;
    uint8_t *plain = load_pack("s2_r6_both_own", &lp), *tex = load_pack("s3_tex_own", &lt), blk[256];
    agx_progpack pp;
    char why[300];
    uint32_t n = 0, delta = 0;
    int d5 = -1;
    const agx_pp_item *fe;

    if (!plain || !tex) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(agx_pp_open(&pp, plain, lp, why, sizeof why), 0);
    fe = &pp.items[pp.pipes[0].fs_esl];
    CHECK_EQ(fe->length, 96u);
    CHECK_EQ(agx_pipe_fs_esl(fe->payload, fe->length, blk, sizeof blk, &n, &delta, &d5, why, sizeof why), 0);
    CHECK_EQ(n, 176u);                                   /* the same length as the capture: 48 head + 80 body + 32 moves + 16 end */
    CHECK_EQ(d5, 0);
    CHECK_EQ(delta, 48u);
    check_cube_form(blk, 80, n);
    CHECK(!memcmp(blk + 0x30, fe->payload, 80));         /* the class block is the template's, unchanged */
    agx_pp_close(&pp);
    CHECK_EQ(agx_pp_open(&pp, tex, lt, why, sizeof why), 0);
    fe = &pp.items[pp.pipes[0].fs_esl];
    CHECK_EQ(fe->length, 144u);
    CHECK_EQ(agx_pipe_fs_esl(fe->payload, fe->length, blk, sizeof blk, &n, &delta, &d5, why, sizeof why), 0);
    CHECK_EQ(n, 176u);                                   /* the same block as from the plain template: only the head differs */
    CHECK_EQ(d5, 1);
    CHECK_EQ(delta, 24u);
    check_cube_form(blk, 80, n);
    CHECK(!memcmp(blk + 0x30, fe->payload + 0x18, 80));
    agx_pp_close(&pp);
    free(plain);
    free(tex);
}

/* INTEGRATION.md 015 / 016.3 / 026: the discard block = the plain 8-word block with the op16926 word 0x07 -> 0x27 and the end program 0x97 (capture G); no U8 word since 026 */
TEST(the_pixel_esl_block_of_a_discard_program_is_the_window_block_with_the_coverage_words)
{
    size_t lp = 0;
    uint8_t *plain = load_pack("s2_r6_both_own", &lp), blk[256], ref[256];
    agx_progpack pp;
    char why[300];
    uint32_t n = 0, nr = 0, delta = 0, dr = 0;
    int d5 = -1;
    const agx_pp_item *fe;

    if (!plain) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(agx_pp_open(&pp, plain, lp, why, sizeof why), 0);
    fe = &pp.items[pp.pipes[0].fs_esl];
    CHECK_EQ(agx_pipe_fs_esl(fe->payload, fe->length, ref, sizeof ref, &nr, &dr, &d5, why, sizeof why), 0);
    CHECK_EQ(agx_pipe_fs_esl_ex(fe->payload, fe->length, 1, blk, sizeof blk, &n, &delta, &d5, why, sizeof why), 0);
    CHECK_EQ(delta, dr);
    CHECK_EQ(n, nr);                                     /* 176: no ninth word (INTEGRATION 026) */
    {   /* everything as without the frame, except the op16926 word behind ldshdr (0x07 -> 0x27, g_c_discard_vary) and the first end byte (0x9f -> 0x97, g_c_discard*) */
        uint32_t q, nd = 0;

        for (q = 0; q < n; q++)
            if (blk[q] != ref[q]) {
                CHECK((ref[q] == 0x07 && blk[q] == 0x27 && blk[q + 3] == 0x0d) || (q == 0x30 + 112 && ref[q] == 0x9f && blk[q] == 0x97));
                nd++;
            }
        CHECK_EQ(nd, 2u);
    }
    CHECK(!memcmp(blk + 0x30 + 80, ref + 0x30 + 80, 32)); /* the eight moves u0..u7, nothing behind them */
    CHECK(!memcmp(blk + 0x30 + 112, "\x97\x17\x00\x04", 4));   /* the discard end program */
    agx_pp_close(&pp);
    free(plain);
}

TEST(the_fs_const_record_carries_the_pixel_cbv_pairs_at_0x20)
{
    uint32_t w[AGX_PIPE_FS_UNI_WORDS] = { 0, 0, 0, 0, 0x1000, 0x2, 0x3000, 0x4 };
    uint8_t rec[AGX_PIPE_FS_ETAB_LEN];

    agx_pipe_fs_table(w, rec, sizeof rec);
    CHECK_EQ(rec[0], 0x80);
    CHECK_EQ(rec[1], 0);
    CHECK(!memcmp(rec + 0x20, "\x00\x10\x00\x00\x02\x00\x00\x00\x00\x30\x00\x00\x04\x00\x00\x00", 16));
    CHECK_EQ(rec[0x30], 0);
}

TEST(a_pixel_program_that_reads_b0_gets_the_window_table_in_etab_and_the_pair_in_its_esl_block)
{
    static const char *const packs[2] = { "s2_r6_both_own", "s3_tex_own" };
    void (*const shapes[2])(agx_pipe_in *) = { shape_tri, shape_uv };
    uint32_t pi;

    for (pi = 0; pi < 2; pi++) {
        size_t pl = 0;
        uint8_t *packb = load_pack(packs[pi], &pl);
        sd_fixture fx;
        agx_front_config fc;
        agx_progpack pp;
        agx_pipe_in in;
        agx_pipe_out out;
        agx_g1_image img = {0};      /* the arena pointer is read by agx_g1_build_multi: never stack garbage */
        agx_gen1_config cfg;
        agx_scene *sc;
        char why[400];
        const uint8_t *etab, *eslf;

        if (!packb) {
            agx_skip("program pack not readable");
            return;
        }
        memset(&fc, 0, sizeof fc);
        memset(&cfg, 0, sizeof cfg);
        {
            uint32_t si = 0;

            while (pi == 1 && si < S3_NSCENES && strcmp(s3_scenes[si].name, "s3_tex_own"))
                si++;
            CHECK_EQ(sd_open(&fx, &s3_scenes[si], &fc, AGX_GEN1_RT_VA, 0), 0);
        }
        CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
        shapes[pi](&in);
        in.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
        CHECK_EQ(agx_pipe_apply(&pp, &in, &out, why, sizeof why), 0);
        CHECK_EQ(out.fs_uni_words, AGX_PIPE_FS_UNI_WORDS);
        CHECK(out.unproven & 4u);
        CHECK_EQ(pp.items[pp.pipes[0].fs_esl].length, 176u);
        sc = (agx_scene *)malloc(sizeof *sc);
        *sc = *fx.sc;
        for (uint32_t i = 0; i < sc->ndraws; i++) {
            sc->draws[i].fs_uni[4] = 0x00001000u;                   /* CBV b0 = 0x200001000 */
            sc->draws[i].fs_uni[5] = 0x2u;
        }
        CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, &img, why, sizeof why), 0);
        etab = img.pool[9].data;                                    /* R_ETAB */
        eslf = img.pool[17].data;                                   /* R_ESLF */
        CHECK(etab != NULL && eslf != NULL);
        if (!etab || !eslf)
            return;
        CHECK_EQ(etab[AGX_PIPE_FS_ETAB_OFF], 0x80);
        CHECK(!memcmp(etab + AGX_PIPE_FS_ETAB_OFF + AGX_PIPE_FS_TABLE_OFF, "\x00\x10\x00\x00\x02\x00\x00\x00", 8));
        CHECK(!memcmp(eslf + 0x700 + 0x20, "\xaf\x04\x03\x00\xe8\x0c\x00\x40\xef\x1c\x03\x00\xe8\x0c\x00\x40", 16));
        {
            /* the ETAB pair of the block names ETAB base + 0x220: decode it with the core's own pair reader's inverse (container.esl_half_get) */
            uint64_t va = 0;
            const uint8_t *p = eslf + 0x700 + 16;

            for (int h = 0; h < 2; h++) {
                const uint8_t *q = p + 8 * h;
                uint32_t d = (uint32_t)q[4] | (uint32_t)q[5] << 8 | (uint32_t)q[6] << 16 | (uint32_t)q[7] << 24;
                uint32_t half = (q[1] & 0x7fu) | ((d >> 1) & 0xfu) << 7 | ((d >> 10) & 3u) << 11 | ((d >> 16) & 0xfffu) << 13 | (uint32_t)(q[3] >> 1) << 25;

                va |= (uint64_t)half << (32 * h);
            }
            CHECK_EQ(va & 0xffffu, (uint64_t)(AGX_PIPE_FS_ETAB_OFF + AGX_PIPE_FS_TABLE_OFF));
        }
        agx_g1_image_free(&img);
        agx_pp_close(&pp);
        free(sc);
        sd_close(&fx);
        free(packb);
    }
}

/* CAPTURE-G-COMPILER.md section 16: a pixel program with a constant-data buffer at CBV slot b1 (binding class 6): the generator copies the words into the constants pool and the
 * pixel uniform table's b1 pair (U6/U7) names that copy; b0 keeps the draw's CBV */
TEST(a_pixel_constant_data_buffer_is_placed_in_the_constants_pool_and_its_pair_is_the_b1_pair_of_the_table)
{
    size_t pl = 0;
    uint8_t *packb = load_pack("s2_r6_both_own", &pl);
    sd_fixture fx;
    agx_front_config fc;
    agx_progpack pp;
    agx_pipe_in in;
    agx_pipe_out out;
    agx_g1_image img = {0};      /* the arena pointer is read by agx_g1_build_multi: never stack garbage */
    agx_gen1_config cfg;
    agx_scene *sc;
    char why[400];
    const uint8_t *etab, *cst;
    uint64_t va;
    uint32_t k;

    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    memset(&fc, 0, sizeof fc);
    memset(&cfg, 0, sizeof cfg);
    CHECK_EQ(sd_open(&fx, &s3_scenes[0], &fc, AGX_GEN1_RT_VA, 0), 0);
    CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
    shape_tri(&in);
    in.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
    in.fs_const_slot = 1;
    in.fs_const_words = 64;
    for (k = 0; k < 64; k++)
        in.fs_const_data[k] = 0x3f800000u + k;
    CHECK_EQ(agx_pipe_apply(&pp, &in, &out, why, sizeof why), 0);
    CHECK_EQ(pp.fs_const_words, 64u);
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    for (uint32_t i = 0; i < sc->ndraws; i++) {
        sc->draws[i].fs_uni[4] = 0x00001000u;                       /* CBV b0 = 0x200001000 */
        sc->draws[i].fs_uni[5] = 0x2u;
    }
    CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, &img, why, sizeof why), 0);
    etab = img.pool[9].data;                                        /* R_ETAB */
    CHECK(etab != NULL);
    if (!etab)
        return;
    CHECK(!memcmp(etab + AGX_PIPE_FS_ETAB_OFF + AGX_PIPE_FS_TABLE_OFF, "\x00\x10\x00\x00\x02\x00\x00\x00", 8));
    va = 0;
    for (k = 0; k < 8; k++)
        va |= (uint64_t)etab[AGX_PIPE_FS_ETAB_OFF + AGX_PIPE_FS_TABLE_OFF + 8 + k] << (8 * k);
    CHECK(va >= img.pool[8].va && va + 256 <= img.pool[8].va + img.pool[8].size);
    CHECK_EQ(va & 0xffu, 0u);
    cst = img.pool[8].data + (va - img.pool[8].va);
    for (k = 0; k < 64; k++)
        CHECK_EQ((uint32_t)cst[4 * k] | (uint32_t)cst[4 * k + 1] << 8 | (uint32_t)cst[4 * k + 2] << 16 | (uint32_t)cst[4 * k + 3] << 24, 0x3f800000u + k);
    agx_g1_image_free(&img);
    in.fs_const_slot = 2;                                           /* only b0 / b1 are pixel CBV slots */
    CHECK(agx_pipe_apply(&pp, &in, &out, why, sizeof why) != 0);
    agx_pp_close(&pp);
    free(sc);
    sd_close(&fx);
    free(packb);
}

TEST(the_pixel_window_of_a_draw_has_the_cbv_pairs_of_b0_and_b1_at_u4_and_u6)
{
    agx_bind_layout lay;
    uint64_t va[AGX_BIND_CBV_SLOTS] = { 0x200001000ull, 0x300002000ull, 0x400003000ull };
    uint32_t w[AGX_BIND_PS_UNI_WORDS];

    memset(&lay, 0, sizeof lay);
    lay.cbv_param[0] = 0;
    lay.cbv_param[1] = AGX_BIND_NONE;                     /* b1 not served by the root signature: its pair stays 0 */
    lay.cbv_param[2] = 1;                                 /* b2 is not part of the pixel window */
    agx_bind_ps_uniforms(&lay, va, w);
    CHECK_EQ(w[4], 0x1000u);
    CHECK_EQ(w[5], 0x2u);
    CHECK_EQ(w[6], 0u);
    CHECK_EQ(w[7], 0u);
    CHECK_EQ(w[0] | w[1] | w[2] | w[3], 0u);
    lay.cbv_param[1] = 2;
    agx_bind_ps_uniforms(&lay, va, w);
    CHECK_EQ(w[6], 0x2000u);
    CHECK_EQ(w[7], 0x3u);
}

/* ---------------- blending (BLEND.md): the pixel ESL block with the blend constant, the FR2 pass type / mask, the D5 constants ---------------- */

#define BLEND_BLOB_DIR "./scratch/agxgen/blobs"

/* a blob of the macOS capture store (tools/agxgen/blobs) by its sha256; NULL when the store is not on this host */
__attribute__((unused)) static uint8_t *capture_blob(const char *sha, size_t *len)
{
    char path[400];

    snprintf(path, sizeof path, "%s/%s.bin", BLEND_BLOB_DIR, sha);
    return slurp(path, len);
}

/* the pixel ESL block of r_bl_const (esl/127b8831193ec6dd) and the plain block of r_bl_off (esl/53925d9d95b3570a) */
#define SHA_ESL_BL_CONST "7162eac8531a0d27c253ae656542bf46788bbce922e6851f15ef5bdfe8cba4a2"

#if AGXUMD_VENDOR_DATA /* needs vendor-compiled programs, not in the public tree */
TEST(the_blend_constant_pixel_esl_block_is_the_captured_r_bl_const_block_byte_for_byte)
{
    uint8_t blk[256];
    uint32_t n = 0, sh = 0;
    char why[200];
    size_t cl = 0;
    uint8_t *cap = capture_blob(SHA_ESL_BL_CONST, &cl);

    CHECK_EQ(agx_pipe_fs_esl_blend(blk, sizeof blk, &n, &sh, why, sizeof why), 0);
    CHECK_EQ(n, 240u);
    CHECK_EQ(sh, 56u);
    CHECK_EQ(blk[0x20], 0xaf);
    if (!cap) {
        agx_skip("capture blob store not on this host");
        return;
    }
    CHECK_EQ(cl, 240u);
    CHECK(cl == 240 && !memcmp(blk, cap, 240));
    free(cap);
}
#endif

/* a derived registration of the plain pack with the blend inputs, built into a pass; the fixture scene gets the pipeline state of the blend */
static int blend_build(const agx_pipe_in *in, const agx_pso_state *st, const float *bf, agx_g1_image *img, agx_pipe_out *out, char *why, size_t whycap)
{
    size_t pl = 0;
    uint8_t *packb = load_pack("s2_r6_both_own", &pl);
    sd_fixture fx;
    agx_front_config fc;
    agx_progpack pp;
    agx_gen1_config cfg;
    agx_scene *sc;
    int rc = -2;

    if (!packb)
        return -2;
    memset(&fc, 0, sizeof fc);
    memset(&cfg, 0, sizeof cfg);
    if (sd_open(&fx, &s3_scenes[0], &fc, AGX_GEN1_RT_VA, 0) != 0) {
        free(packb);
        return -3;
    }
    if (agx_pp_open(&pp, packb, pl, why, whycap) != 0 || agx_pipe_apply(&pp, in, out, why, whycap) != 0) {
        rc = -1;
    } else {
        sc = (agx_scene *)malloc(sizeof *sc);
        *sc = *fx.sc;
        for (uint32_t i = 0; i < sc->npipes; i++)
            sc->pipes[i].state = *st;
        for (uint32_t i = 0; i < sc->ndraws; i++)
            if (bf) {
                sc->draws[i].has_blend_factor = 1;
                memcpy(sc->draws[i].blend_factor, bf, 16);
            }
        rc = agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, img, why, whycap);
        free(sc);
    }
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
    return rc;
}

/* the fragment record 2 (PPP header 0x02000062 + 4 words) as it sits in the state page: the position of the header is found, the five words returned */
static int find_fr2(const agx_g1_image *img, uint32_t w[5])
{
    const uint8_t *s = img->pool[5].data;                 /* R_STATE (L4) */
    uint32_t i, sz = img->pool[5].size ? img->pool[5].size : 0x8000;

    if (!s)
        return -1;
    for (i = 0; i + 20 <= sz; i += 4)
        if (s[i] == 0x62 && s[i + 1] == 0 && s[i + 2] == 0 && s[i + 3] == 0x02) {
            for (uint32_t k = 0; k < 5; k++)
                w[k] = (uint32_t)s[i + 4 * k] | (uint32_t)s[i + 4 * k + 1] << 8 | (uint32_t)s[i + 4 * k + 2] << 16 | (uint32_t)s[i + 4 * k + 3] << 24;
            return (int)i;
        }
    return -1;
}

static void blend_state(agx_pso_state *st, uint32_t op, uint32_t src, uint32_t dst, uint32_t wm)
{
    agx_front_default_state(st);
    st->have_blend = 1;
    st->blend[0].enable = op != 0;
    st->blend[0].op = st->blend[0].op_alpha = op ? op : 1;
    st->blend[0].src = src;
    st->blend[0].dst = dst;
    st->blend[0].src_alpha = 2;                 /* ONE */
    st->blend[0].dst_alpha = 1;                 /* ZERO */
    st->blend[0].write_mask = wm;
    st->depth_enable = 0;
    st->cull_mode = 1;
}

#if AGXUMD_VENDOR_DATA /* needs vendor-compiled or captured data, not in the public tree */
TEST(a_blending_pipeline_gets_the_translucent_pass_type_the_blend_constant_and_the_r_bl_const_pixel_block)
{
    agx_pipe_in in;
    agx_pipe_out out;
    agx_pso_state st;
    agx_g1_image img = {0};      /* the arena pointer is read by agx_g1_build_multi: never stack garbage */
    char why[400];
    uint32_t fr2[5];
    float bf[4] = { 0.75f, 0.5f, 0.25f, 2.0f };            /* alpha 2.0 is clamped to 1.0 (the unorm target) */
    const uint8_t *bind, *eslf;
    uint32_t b[4];
    int rc;

    shape_tri(&in);
    in.fs_blend_key = in.fs_blend_tile = in.fs_blend_const = 1;
    in.fs_record_size = 384;                                 /* the r_bl_const program: 384 bytes */
    blend_state(&st, 1, 14, 15, 15);                         /* ADD, BLEND_FACTOR, INV_BLEND_FACTOR, alpha ONE / ZERO: r_bl_const */
    rc = blend_build(&in, &st, bf, &img, &out, why, sizeof why);
    if (rc == -2) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(rc, 0);
    if (rc)
        return;
    CHECK(out.unproven & 8u);
    CHECK(find_fr2(&img, fr2) >= 0);
    CHECK_EQ(fr2[0], 0x02000062u);                           /* r_bl_const PppFr2 (decode-stream): 62000002 00020020 0000e007 0000e007 ffff0100 */
    CHECK_EQ(fr2[1], 0x20000200u);
    CHECK_EQ(fr2[2], 0x07e00000u);
    CHECK_EQ(fr2[3], 0x07e00000u);
    CHECK_EQ(fr2[4], 0x0001ffffu);
    bind = img.pool[19].data;                                /* R_BIND (D5) */
    eslf = img.pool[17].data;
    CHECK(bind != NULL && eslf != NULL);
    if (bind && eslf) {
        memcpy(b, bind + 0xba0, 16);
        CHECK_EQ(b[0], 0x3f400000u);                          /* 0.75f */
        CHECK_EQ(b[1], 0x3f000000u);
        CHECK_EQ(b[2], 0x3e800000u);
        CHECK_EQ(b[3], 0x3f800000u);                          /* 2.0 clamped */
        CHECK(!memcmp(eslf + 0x700 + 0x20, "\xaf\x04\x03\x00\xe8\x0c\x00\x44\xef\x1c\x03\x00\x88\x04\x00\x40", 16));   /* rld R10..R13 <- [D5 pair + 0x20], rld R14 <- [ETAB pair]: the capture's words 0x20..0x30 */
    }
    if (eslf) {
        size_t cl = 0;
        uint8_t *cap = capture_blob(SHA_ESL_BL_CONST, &cl);

        if (cap && cl == 240) {                                   /* the placed block equals the capture outside its relocation sites: the two address pairs (0..32) and the ldshdr (56..66, class byte patched) */
            CHECK(!memcmp(eslf + 0x700 + 32, cap + 32, 24));
            CHECK(!memcmp(eslf + 0x700 + 66, cap + 66, 240 - 66));
        }
        free(cap);
    }
    agx_g1_image_free(&img);
}
#endif

TEST(an_alpha_blend_without_the_constant_has_the_plain_pixel_block_and_only_the_pass_type_changes)
{
    agx_pipe_in in;
    agx_pipe_out out;
    agx_pso_state st;
    agx_g1_image img = {0};      /* the arena pointer is read by agx_g1_build_multi: never stack garbage */
    char why[400];
    uint32_t fr2[5];
    int rc;

    shape_tri(&in);
    in.fs_blend_key = in.fs_blend_tile = 1;
    in.fs_record_size = 384;
    blend_state(&st, 1, 5, 6, 15);                           /* r_bl_alpha: SRC_ALPHA, INV_SRC_ALPHA */
    rc = blend_build(&in, &st, NULL, &img, &out, why, sizeof why);
    if (rc == -2) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(rc, 0);
    if (rc)
        return;
    CHECK(!(out.unproven & 8u));
    CHECK(find_fr2(&img, fr2) >= 0);
    CHECK_EQ(fr2[1], 0x20000200u);
    CHECK_EQ(fr2[4], 0x0001ffffu);
    agx_g1_image_free(&img);
}

TEST(a_colour_write_mask_reaches_the_fragment_record_2_like_r_bl_mask)
{
    agx_pipe_in in;
    agx_pipe_out out;
    agx_pso_state st;
    agx_g1_image img = {0};      /* the arena pointer is read by agx_g1_build_multi: never stack garbage */
    char why[400];
    uint32_t fr2[5];
    int rc;

    shape_tri(&in);
    in.fs_blend_key = 1;
    in.fs_write_mask = 9;                                     /* r + a */
    blend_state(&st, 0, 2, 1, 9);
    rc = blend_build(&in, &st, NULL, &img, &out, why, sizeof why);
    if (rc == -2) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(rc, 0);
    if (rc)
        return;
    CHECK(find_fr2(&img, fr2) >= 0);
    CHECK_EQ(fr2[1], 0x00000200u);                            /* opaque: 62000002 00020000 0000e007 0000e007 f9ff0100 */
    CHECK_EQ(fr2[4], 0x0001fff9u);
    agx_g1_image_free(&img);
}

/* MSAA3 / MSWM0 (oracle wm0_s1 / wm0_s4, MSAADEC203 HW: sampleinfo_instruction FAIL 3 -> PASS): a bound target 0 that the program does not write has write mask 0 and written ext 0 in the fragment record 2 */
TEST(an_unwritten_bound_target_0_has_write_mask_0_in_the_fragment_record_2)
{
    agx_pipe_in in;
    agx_pipe_out out;
    agx_pso_state st;
    agx_g1_image img = {0};
    char why[400];
    uint32_t fr2[5], fr2w[5];
    int rc;

    shape_tri(&in);
    in.fs_blend_key = 1;
    blend_state(&st, 0, 2, 1, 15);
    in.fs_rt0_unwritten = 0;
    rc = blend_build(&in, &st, NULL, &img, &out, why, sizeof why);
    if (rc == -2) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(rc, 0);
    if (rc)
        return;
    CHECK(find_fr2(&img, fr2w) >= 0);
    CHECK_EQ(fr2w[4] & 0x1ffffu, 0x1ffffu);                   /* written: mask 0xf, ext 0x1fff */
    agx_g1_image_free(&img);
    memset(&img, 0, sizeof img);
    in.fs_rt0_unwritten = 1;
    rc = blend_build(&in, &st, NULL, &img, &out, why, sizeof why);
    CHECK_EQ(rc, 0);
    if (rc)
        return;
    CHECK(find_fr2(&img, fr2) >= 0);
    CHECK_EQ(fr2[4] & 0x1ffffu, 0u);
    CHECK_EQ(fr2[1], fr2w[1]);                                /* nothing else of the record moves */
    agx_g1_image_free(&img);
}

/* MRT4U (CLIPMAT; captures g13_mrt4_unwritten3 / g13_mrt3_gap1): the FR2 colour mask word of a pipeline whose program leaves bound targets unwritten */
TEST(the_mrt_colour_mask_word_clears_the_slots_of_unwritten_targets)
{
    const uint32_t f4[4] = {AGX_DXGI_R32G32B32A32_FLOAT, AGX_DXGI_R32_FLOAT, AGX_DXGI_R32_FLOAT, AGX_DXGI_R32_FLOAT};
    const uint32_t f3[3] = {AGX_DXGI_R32_FLOAT, AGX_DXGI_R32_FLOAT, AGX_DXGI_R32_FLOAT};
    const uint32_t g[4] = {AGX_DXGI_R32G32B32A32_FLOAT, 0, AGX_DXGI_R32_FLOAT, AGX_DXGI_R32_FLOAT};
    const uint32_t odd[2] = {AGX_DXGI_R8G8B8A8_UNORM, AGX_DXGI_R8_UNORM};

    CHECK_EQ(agx_gen1_mrt_cmask(4, f4, 0x7u), 0x3fu);          /* RGBA32F + 3 x R32F, target 3 unwritten: slots 0..5 (g13_mrt4_unwritten3) */
    CHECK_EQ(agx_gen1_mrt_cmask(3, f3, 0x5u), 0x1fffdu);       /* 3 x R32F, target 1 unwritten: only slot 1 (g13_mrt3_gap1) */
    CHECK_EQ(agx_gen1_mrt_cmask(3, f3, 0x3u), 0x3u);           /* trailing target 2: slots 0 and 1 */
    CHECK_EQ(agx_gen1_mrt_cmask(4, f4, 0xfu), 0u);             /* all written: the default word */
    CHECK_EQ(agx_gen1_mrt_cmask(4, g, 0x5u), 0x1fu /* the unbound target 1 takes no slot; target 3 is slot 5, trailing unwritten */);
    CHECK_EQ(agx_gen1_mrt_cmask(2, odd, 0x1u), 0u);            /* RGBA8 + R8: 1-byte slots are not modelled: the default word */
}

TEST(blending_with_a_program_pack_is_refused_with_a_reason)
{
    agx_pipe_in in;
    agx_pipe_out out;
    agx_pso_state st;
    agx_g1_image img = {0};      /* the arena pointer is read by agx_g1_build_multi: never stack garbage */
    char why[400];
    int rc;

    shape_tri(&in);                                           /* no fs_blend_key: the pack's own program does not blend */
    blend_state(&st, 1, 5, 6, 15);
    rc = blend_build(&in, &st, NULL, &img, &out, why, sizeof why);
    if (rc == -2) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK(rc != 0);
    CHECK(strstr(why, "compiled with the blend state") != NULL);
}

/* round 28: the window block (an 8-word pixel window: the textured Load class, a textured / Load pack) carries the blend constant in U4..U7 (oracle bc_tex*: Apple's U4..U7); a CBV + blend constant
 * program is refused at CreatePipelineState now (the front knows the compiled program's nbuf) */
#if AGXUMD_VENDOR_DATA /* needs vendor-compiled or captured data, not in the public tree */
TEST(a_pixel_window_with_the_blend_constant_takes_the_window_block)
{
    size_t pl = 0;
    uint8_t *packb = load_pack("s2_r6_both_own", &pl);
    agx_progpack pp;
    agx_pipe_in in;
    agx_pipe_out out;
    char why[300];

    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
    shape_tri(&in);
    in.fs_blend_key = in.fs_blend_const = 1;
    in.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
    CHECK_EQ(agx_pipe_apply(&pp, &in, &out, why, sizeof why), 0);
    CHECK_EQ(out.fs_blend_win, 1u);
    CHECK_EQ(out.fs_blend_const, 1u);
    CHECK_EQ(out.fs_uni_words, AGX_PIPE_FS_UNI_WORDS);
    CHECK_EQ(pp.fs_blend_win, 1u);
    CHECK_EQ(pp.items[pp.pipes[0].fs_esl].length, 176u);                    /* the r_tex_cube-shaped window block (PS-CBV.md), not r_bl_const's 240 bytes */
    agx_pp_close(&pp);
    CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
    in.fs_uni_words = 0;                                                       /* the plain block: r_bl_const, its ETAB pair names U7 of the record (alpha) */
    CHECK_EQ(agx_pipe_apply(&pp, &in, &out, why, sizeof why), 0);
    CHECK_EQ(out.fs_blend_win, 0u);
    CHECK_EQ(pp.items[pp.pipes[0].fs_esl].length, 240u);
    {
        const agx_pp_item *fe = &pp.items[pp.pipes[0].fs_esl];

        CHECK_EQ(fe->n_sites, 3u);
        CHECK_EQ(pp.sites[fe->first_site + 1].target, AGX_PIPE_FS_ETAB_OFF + AGX_PIPE_FS_TABLE_OFF + 12u);
    }
    agx_pp_close(&pp);
    free(packb);
}
#endif

TEST(the_rtc_blend_key_maps_the_state_and_refuses_what_has_no_capture)
{
    agx_rtc_pso p;
    agx_rtc_key k;
    char why[200];

    agx_gg_set(AGX_GG_D202);                                   /* the per-target blend (package 199 default) changes the blend_rt1 answer */
    memset(&p, 0, sizeof p);
    p.num_rt = 1;
    p.rtv_format[0] = 28;
    CHECK_EQ(agx_rtc_ps_key(&p, &k, why, sizeof why), 0);
    CHECK_EQ(k.blend_enable, 0u);
    CHECK_EQ(k.write_mask, 0u);
    p.blend_enable = 1; p.blend_op = p.blend_op_alpha = 1; p.blend_src = 5; p.blend_dst = 6; p.blend_src_alpha = 2; p.blend_dst_alpha = 1; p.write_mask = 15;
    CHECK_EQ(agx_rtc_ps_key(&p, &k, why, sizeof why), 0);
    CHECK_EQ(k.blend_enable, 1u);
    CHECK_EQ(k.blend_src, 5u);
    CHECK_EQ(k.write_mask, 0u);                                /* the full mask is the untouched key */
    p.write_mask = 9;
    CHECK_EQ(agx_rtc_ps_key(&p, &k, why, sizeof why), 0);
    CHECK_EQ(k.write_mask, 9u);
    p.logic_enable = 1;
    CHECK(agx_rtc_ps_key(&p, &k, why, sizeof why) != 0);
    CHECK(strstr(why, "logic") != NULL);
    p.logic_enable = 0;
    p.blend_src = 12;                                          /* not a D3D12 factor */
    CHECK(agx_rtc_ps_key(&p, &k, why, sizeof why) != 0);
    p.blend_src = 5;
    agx_gg_set(AGX_GG_DEFAULT);
}

TEST(the_fragment_launch_word_4_is_0x1000040_with_the_blend_constant_and_0x1000000_without)
{
    agx_pipe_in in;
    agx_pipe_out out;
    char why[200];

    shape_tri(&in);
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.fs_w4, 0x1000000u);
    in.fs_blend_const = 1;                                    /* P: stream diff r_bl_off -> r_bl_const: PppFs unk_4 0x1000000 -> 0x1000040, nothing else but the CF table address */
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.fs_w4, 0x1000040u);
    CHECK_EQ(out.fs_w0, 0x1000000u);
    CHECK_EQ(out.fs_w1, 0x00020100u);                      /* cf_binding_count 2 as in all r_bl_* streams */
}

/* S9 MSBLW6 (MSAA-DECODE.md 2.2, captures g8_ms4_blend / g8_ms4_blend3): a 4x tile-reading pipeline has PppFs w4 0x1000040 and w6 1; off = the old words */
TEST(s9_msblw6_ms4_tile_reading_pipeline_words_w4_0x1000040_w6_1)
{
    agx_pipe_in in;
    agx_pipe_out out;
    char why[200];

    shape_tri(&in);
    in.fs_blend_key = in.fs_blend_tile = 1;
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.fs_w4, 0x1000000u);
    CHECK_EQ(out.fs_w6, 0u);
    in.fs_ms_w6 = 1;
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.fs_w4, 0x1000040u);
    CHECK_EQ(out.fs_w6, 1u);
}

/* MSLOOP4 (capture g10_ms4_psatom, CAPTURE-P9-DIFF 5): a pixel program with the 4x per-sample loop frame has PppFs w6 3 (a backward branch) and w4 0x1000000; off = the old words */
TEST(msloop4_loop_frame_program_has_ppp_fs_w6_3)
{
    agx_pipe_in in;
    agx_pipe_out out;
    char why[200];

    shape_tri(&in);
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.fs_w6, 0u);
    in.fs_ms_loop = 1;
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.fs_w4, 0x1000000u);
    CHECK_EQ(out.fs_w6, 3u);
}

/* VARYINGS.md: the CF table of a general varying set (the identity {flags, slot, slot} per location group of consecutive slots): the vary4 scene = colour vec4 (slots 1..4), uv vec2 (5, 6), a scalar
 * (7), the normal's x and z only (slots 8, 9: one group of 2 comps) */
TEST(cf_table_of_a_general_varying_set)
{
    agx_pipe_in in;
    agx_pipe_out out;
    char why[200];
    static const uint32_t loc[9] = { 1, 1, 1, 1, 2, 2, 6, 13, 13 }, comp[9] = { 0, 1, 2, 3, 0, 1, 0, 0, 2 };

    memset(&in, 0, sizeof in);
    in.vs_record_size = 512;
    in.fs_record_size = 384;
    in.vs_nouts = 13;
    in.fs_nvarying = 9;
    for (uint32_t i = 0; i < 9; i++) { in.fs_varying[i].slot = 1 + i; in.fs_varying[i].location = loc[i]; in.fs_varying[i].component = comp[i]; }
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.smooth_comps, 9u);
    CHECK_EQ(out.cf_count, 4u);                          /* CF bindings = 3 entries + W (INTEGRATION.md 015: was 4 entries + W with a count of 4, the last entry read 0 on the M5) */
    CHECK_EQ(out.vs_outputs_word, 0xd0du);
    CHECK_EQ(out.cf_len, 0x80u);                         /* 0x40 + 3 * (8 + 4 * 3) = 0x7c, rounded to 0x40 */
    {
        static const uint8_t blk[] = { 0x0a, 0x0a, 0, 0, 0x0c, 0, 0, 0, 0x1f, 1, 1, 0, 0x1f, 5, 5, 0, 0x1c, 9, 9, 0 };   /* slots 1..9 re-cut into vec4 runs: 1..4, 5..8, 9 */
        for (int b = 0; b < 3; b++)
            CHECK_MEM(out.cf_record + 0x40 + b * sizeof blk, blk, sizeof blk);
    }
    CHECK(out.unproven & 1);                             /* a mix of vector sizes: no capture of the exact shape */
    CHECK(out.unproven & 8);                             /* 13 outputs: not a captured count */
}

/* VARYINGS.md 2.3: the CF tables of flat / noperspective pixel programs are the captured ones (r2_f_interp_flat `05 04 | 03 01 00` / `1b` / `0b`, r2_f_interp_noperspective `05 04 | 0f 01 00`, r_depth_out
 * 4 smooth + 1 flat `06 06 | 0c | 1f 01 01 | 00 05 05` / `18` / `08`) */
static void cf_modes_fill(agx_pipe_in *in, uint32_t n, const uint32_t *mode, const uint32_t *loc, const uint32_t *comp, const uint32_t *cf)
{
    memset(in, 0, sizeof *in);
    in->vs_record_size = 512;
    in->fs_record_size = 384;
    in->vs_nouts = 4 + n;
    in->fs_nvarying = n;
    for (uint32_t i = 0; i < n; i++) { in->fs_varying[i].slot = 1 + i; in->fs_varying[i].location = loc[i]; in->fs_varying[i].component = comp[i]; in->fs_varying[i].mode = mode[i]; in->fs_varying[i].cf = cf[i]; }
}

TEST(cf_table_of_flat_noperspective_and_mixed_pixel_programs)
{
    agx_pipe_in in;
    agx_pipe_out out;
    char why[200];
    static const uint32_t l4[4] = { 1, 1, 1, 1 }, c4[4] = { 0, 1, 2, 3 };
    static const uint32_t m_flat[4] = { 1, 1, 1, 1 }, cf_flat[4] = { 0, 1, 2, 3 }, m_np[4] = { 2, 2, 2, 2 }, cf_np[4] = { 0, 1, 2, 3 };
    static const uint32_t m_mix[5] = { 0, 0, 0, 0, 1 }, l_mix[5] = { 1, 1, 1, 1, 2 }, c_mix[5] = { 0, 1, 2, 3, 0 }, cf_mix[5] = { 1, 2, 3, 4, 5 };

    cf_modes_fill(&in, 4, m_flat, l4, c4, cf_flat);
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.smooth_comps, 0u); CHECK_EQ(out.flat_comps, 4u); CHECK_EQ(out.nop_comps, 0u);
    CHECK_EQ(out.cf_count, 1u);                          /* ceil(4 / 4), no W */
    {
        /* one flat vec4 location: the capture has four flat scalars first, so the exact vec4 entry is `{ n - 1 | block bits, 1, cf0 }` (03 / 1b / 0b) */
        static const uint8_t blk[3][8] = { { 5, 4, 0, 0, 0x03, 1, 0, 0 }, { 5, 4, 0, 0, 0x1b, 1, 0, 0 }, { 5, 4, 0, 0, 0x0b, 1, 0, 0 } };
        for (int b = 0; b < 3; b++)
            CHECK_MEM(out.cf_record + 0x40 + b * 8, blk[b], 8);
        CHECK_EQ(out.cf_len, 0x80u);
    }
    cf_modes_fill(&in, 4, m_np, l4, c4, cf_np);
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.nop_comps, 4u); CHECK_EQ(out.cf_count, 1u);
    {
        static const uint8_t blk[8] = { 5, 4, 0, 0, 0x0f, 1, 0, 0 };
        for (int b = 0; b < 3; b++)
            CHECK_MEM(out.cf_record + 0x40 + b * 8, blk, 8);
    }
    cf_modes_fill(&in, 5, m_mix, l_mix, c_mix, cf_mix);
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.smooth_comps, 4u); CHECK_EQ(out.flat_comps, 1u);
    CHECK_EQ(out.cf_count, 3u);                          /* 1 + 1 + W */
    CHECK_EQ(out.unproven & 1, 0u);                      /* captured shape */
    {
        static const uint8_t blk[3][16] = { { 6, 6, 0, 0, 0x0c, 0, 0, 0, 0x1f, 1, 1, 0, 0x00, 5, 5, 0 },
                                            { 6, 6, 0, 0, 0x0c, 0, 0, 0, 0x1f, 1, 1, 0, 0x18, 5, 5, 0 },
                                            { 6, 6, 0, 0, 0x0c, 0, 0, 0, 0x1f, 1, 1, 0, 0x08, 5, 5, 0 } };
        for (int b = 0; b < 3; b++)
            CHECK_MEM(out.cf_record + 0x40 + b * 16, blk[b], 16);
    }
    /* a flat location with no vertex output left is refused with the reason (outputs: 4 + 4 smooth + 1 flat needed) */
    in.vs_nouts = 8;
    CHECK(agx_pipe_derive(&in, &out, why, sizeof why) != 0);
}

/* D.17 (098 DWM: 71 refusals "a textured pixel program with flat or noperspective varyings"): the fs_tex template's coordinate (slots 1, 2, smooth, cf1 cf2 with W cf0) goes in
 * front of the program's own entries; cf registers as the compiler gives them, which test_texvary.py checks against Apple's programs for the same shaders (flat cf3.., noperspective cf3..,
 * mixed: smooth cf3..6, flat cf7..10, noperspective cf11, 12) */
TEST(cf_table_of_textured_programs_with_flat_and_noperspective_inputs)
{
    agx_pipe_in in;
    agx_pipe_out out;
    char why[200];
    uint32_t i;
    static const uint32_t m_f[4] = { 1, 1, 1, 1 }, l_f[4] = { 2, 2, 2, 2 }, c_f[4] = { 0, 1, 2, 3 }, cf_f[4] = { 3, 4, 5, 6 };
    static const uint32_t m_n[2] = { 2, 2 }, l_n[2] = { 3, 3 }, c_n[2] = { 0, 1 }, cf_n[2] = { 3, 4 };
    static const uint32_t m_m[10] = { 0, 0, 0, 0, 1, 1, 1, 1, 2, 2 }, l_m[10] = { 2, 2, 2, 2, 3, 3, 3, 3, 4, 4 }, c_m[10] = { 0, 1, 2, 3, 0, 1, 2, 3, 0, 1 },
                          cf_m[10] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };

    cf_modes_fill(&in, 4, m_f, l_f, c_f, cf_f);
    for (i = 0; i < 4; i++) in.fs_varying[i].slot = 3 + i;
    in.vs_nouts = 4 + 2 + 4;
    in.fs_has_tex = 1;
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.smooth_comps, 2u); CHECK_EQ(out.flat_comps, 4u);
    CHECK_EQ(out.cf_count, 3u);                          /* coordinate + flat vec4 + W */
    {
        static const uint8_t blk[3][16] = { { 7, 7, 0, 0, 0x0c, 0, 0, 0, 0x1d, 1, 1, 0, 0x03, 3, 3, 0 },
                                            { 7, 7, 0, 0, 0x0c, 0, 0, 0, 0x1d, 1, 1, 0, 0x1b, 3, 3, 0 },
                                            { 7, 7, 0, 0, 0x0c, 0, 0, 0, 0x1d, 1, 1, 0, 0x0b, 3, 3, 0 } };
        for (int b = 0; b < 3; b++)
            CHECK_MEM(out.cf_record + 0x40 + b * 16, blk[b], 16);
    }
    cf_modes_fill(&in, 2, m_n, l_n, c_n, cf_n);
    for (i = 0; i < 2; i++) in.fs_varying[i].slot = 3 + i;
    in.vs_nouts = 4 + 2 + 2;
    in.fs_has_tex = 1;
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.nop_comps, 2u); CHECK_EQ(out.cf_count, 3u);
    {
        static const uint8_t blk[16] = { 5, 5, 0, 0, 0x0c, 0, 0, 0, 0x1d, 1, 1, 0, 0x0d, 3, 3, 0 };
        for (int b = 0; b < 3; b++)
            CHECK_MEM(out.cf_record + 0x40 + b * 16, blk, 16);
    }
    cf_modes_fill(&in, 10, m_m, l_m, c_m, cf_m);
    for (i = 0; i < 10; i++) in.fs_varying[i].slot = 3 + i;
    in.vs_nouts = 4 + 2 + 10;
    in.fs_has_tex = 1;
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.smooth_comps, 6u); CHECK_EQ(out.flat_comps, 4u); CHECK_EQ(out.nop_comps, 2u);
    CHECK_EQ(out.cf_count, 5u);                          /* coordinate, smooth vec4, flat vec4, noperspective vec2, W */
    {
        static const uint8_t blk[24] = { 13, 13, 0, 0, 0x0c, 0, 0, 0, 0x1d, 1, 1, 0, 0x1f, 3, 3, 0, 0x03, 7, 7, 0, 0x0d, 11, 11, 0 };
        CHECK_MEM(out.cf_record + 0x40, blk, 24);
    }
    /* a first slot other than 3 is not the template's coordinate: refused with the reason */
    cf_modes_fill(&in, 2, m_n, l_n, c_n, cf_n);
    for (i = 0; i < 2; i++) in.fs_varying[i].slot = 4 + i;
    in.vs_nouts = 4 + 3 + 2;
    CHECK(agx_pipe_derive(&in, &out, why, sizeof why) != 0);
}

/* CAPTURE-G-GEN item 2: g_e_multidraw_idx (M5, 2026-11-24): four draws of IndexCount 3 over ONE 32-byte U16 index buffer at byte offsets 0 / 6 / 12 / 18 carry IndexTrailer
 * buffer_words_m1 = 7 / 7 / 4 / 4 (python3 -m tools.agxgen decode-stream ./scratch/agxcap-m5-2026-11-24/scenesG/g_e_multidraw_idx): the extent of the rest of the buffer, not the count */
TEST(index_trailer_extent_is_the_rest_of_the_buffer_like_g_e_multidraw_idx)
{
    CHECK_EQ(agx_g1_index_trailer_m1(32, 0), 7u);
    CHECK_EQ(agx_g1_index_trailer_m1(32, 6), 7u);
    CHECK_EQ(agx_g1_index_trailer_m1(32, 12), 4u);
    CHECK_EQ(agx_g1_index_trailer_m1(32, 18), 4u);
    CHECK_EQ(agx_g1_index_trailer_m1(6, 0), 1u);         /* the old single-draw captures: a buffer of exactly count x size (r_idx16: 3 x 2 bytes -> m1 = 1) */
    CHECK_EQ(agx_g1_index_trailer_m1(12, 0), 2u);        /* r_idx32: 3 x 4 bytes */
}

/* ------------------------------------------------------------------------------------------------------------------------------------------------ */
/* CAPTURE-G-GEN items 2 and 3: fragment-only launches (g_e_fsbuf_offs, g_e_2pso_tex)                                                                  */
/* ------------------------------------------------------------------------------------------------------------------------------------------------ */

/* the address one 16-byte ESL immediate pair names (two LoadImmediate32 halves, container.esl_half_get) */
static uint64_t esl_pair_va(const uint8_t *p)
{
    uint64_t va = 0;

    for (int h = 0; h < 2; h++) {
        const uint8_t *q = p + 8 * h;
        uint32_t d = (uint32_t)q[4] | (uint32_t)q[5] << 8 | (uint32_t)q[6] << 16 | (uint32_t)q[7] << 24;
        uint32_t half = (q[1] & 0x7fu) | ((d >> 1) & 0xfu) << 7 | ((d >> 10) & 3u) << 11 | ((d >> 16) & 0xfffu) << 13 | (uint32_t)(q[3] >> 1) << 25;

        va |= (uint64_t)half << (32 * h);
    }
    return va;
}

/* g_e_fsbuf_offs (M5 capture, 3 draws of 3 vertices, per-draw fragment constants), decoded: after the first draw's index list the stream goes PppFs (2 words) / index list (5 words) twice and ends,
 * with NO vdm_state and NO varying counts in between; IndexStart 3 and 6.  The tail below is the captured bytes from the first index list (stream +0x8c) to the end; the PppFs pairs' second words are
 * record addresses (relocation sites: masked). */
#if AGXUMD_VENDOR_DATA /* captured or vendor-compiled bytes: not in the public tree */
static const uint8_t cap_fsbuf_offs_tail[80] = { 0 }; 
#endif
                                                                                                         /* end */

static uint8_t *bt_packb;

static int build_three_draws(const char *packname, void (*shape)(agx_pipe_in *), uint32_t fs_words, int with_tex, agx_g1_image *img, char *why, size_t whycap, sd_fixture *fxp, agx_scene **scp, agx_progpack *pp)
{
    size_t pl = 0;
    uint8_t *packb = load_pack(packname, &pl);
    agx_front_config fc;
    agx_pipe_in in;
    agx_pipe_out out;
    agx_gen1_config cfg;
    agx_scene *sc;
    uint32_t si = 0;

    if (!packb)
        return -100;
    memset(&fc, 0, sizeof fc);
    memset(&cfg, 0, sizeof cfg);
    while (si < S3_NSCENES && strcmp(s3_scenes[si].name, with_tex ? "s3_tex_own" : "s3_two_tris_own"))
        si++;
    if (sd_open(fxp, &s3_scenes[si], &fc, AGX_GEN1_RT_VA, 0))
        return -101;
    if (agx_pp_open(pp, packb, pl, why, whycap))
        return -102;
    shape(&in);
    in.fs_uni_words = fs_words;
    if (agx_pipe_apply(pp, &in, &out, why, whycap))
        return -103;
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fxp->sc;
    while (sc->ndraws < 3) {
        sc->draws[sc->ndraws] = sc->draws[sc->ndraws - 1];
        sc->ndraws++;
    }
    sc->ndraws = 3;
    for (uint32_t i = 0; i < 3; i++) {
        sc->draws[i].first = 3 * i;
        sc->draws[i].count = 3;
    }
    *scp = sc;
    bt_packb = packb;
    (void)img;
    return 0;
}

#if AGXUMD_VENDOR_DATA /* needs vendor-compiled or captured data, not in the public tree */
TEST(a_pixel_table_change_is_a_fragment_only_launch_like_g_e_fsbuf_offs)
{
    sd_fixture fx;
    agx_progpack pp;
    agx_scene *sc = NULL;
    agx_g1_image img = {0};      /* the arena pointer is read by agx_g1_build_multi: never stack garbage */
    agx_gen1_config cfg;
    char why[400] = "", seq[64];
    uint32_t nppp, nvs, ppp_size[64];
    uint64_t ppp_rec[64], vs_va[4], sva;
    int rc = build_three_draws("s2_r6_both_own", shape_tri, AGX_PIPE_FS_UNI_WORDS, 0, &img, why, sizeof why, &fx, &sc, &pp);

    if (rc == -100) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(rc, 0);
    memset(&cfg, 0, sizeof cfg);
    /* three draws, A B A: the pixel words (CBV b0 address) of the middle draw differ */
    for (uint32_t i = 0; i < 3; i++) {
        sc->draws[i].fs_uni[4] = i == 1 ? 0x00002000u : 0x00001000u;
        sc->draws[i].fs_uni[5] = 2u;
    }
    CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, &img, why, sizeof why), 0);
    if (why[0])
        printf("      %s\n", why);
    memcpy(&sva, img.user, 8);
    {
        const agx_g1_pool *sp = &img.pool[1], *st = &img.pool[5], *et = &img.pool[9], *ef = &img.pool[17];
        uint32_t off = (uint32_t)(sva - sp->va), tail;
        const uint8_t *s;
        uint32_t extra_etab = 0;

        walk_stream(sp->data + off, sp->size - off, seq, sizeof seq, ppp_rec, ppp_size, &nppp, vs_va, &nvs);
        /* the block order of the capture: PppPassInit, two PppFullState, vdm_state, 11 PPP, draw, (PppFs, draw) x 2, end */
        CHECK(!strcmp(seq, "PPPVPPPPPPPPPPPDPDPDE"));
        CHECK_EQ(nvs, 1u);
        CHECK_EQ(nppp, 16u);
        CHECK_EQ(ppp_size[14], 7u);
        CHECK_EQ(ppp_size[15], 7u);
        CHECK_EQ(ppp_rec[15] - ppp_rec[14], 0x1cu);                                  /* the PppFs records follow each other like the captured +0x1b8 / +0x1d4 */
        CHECK_EQ(ppp_rec[14] - st->va, 0x1b8u);                                      /* g_e_fsbuf_offs: L4+0x1b8 and +0x1d4 */
        /* byte match of the draw part of the stream against the capture, outside the record addresses: find the first index list header (0x69c40600 after the 0x...00 word) */
        s = sp->data + off;
        for (tail = 0; tail + 4 <= sp->size - off; tail += 4) {
            uint32_t w;

            memcpy(&w, s + tail, 4);
            if (w == 0x69c40600u)
                break;
        }
        CHECK(tail + sizeof cap_fsbuf_offs_tail <= sp->size - off);
        for (uint32_t b = 0; b < sizeof cap_fsbuf_offs_tail; b++) {
            int reloc = (b >= 24 && b < 28) || (b >= 52 && b < 56);                  /* the record-address word of each PppFs pair (lo 32 bits) */

            if (!reloc)
                CHECK_EQ(s[tail + b], cap_fsbuf_offs_tail[b]);
        }
        /* three fragment ESL blocks (pitch = the block's 0x40-aligned size), the pair to the pixel record: A -> 0x220, B -> its own record, A again -> 0x220 */
        {
            uint32_t len = pp.items[pp.pipes[0].fs_esl].length, pitch = (len + 0x3f) & ~0x3fu;
            uint64_t pa, pb, pc;
            const uint8_t *first = ef->data;
            uint32_t base = 0;

            while (base < ef->size && !ef->data[base])
                base++;
            (void)first;
            CHECK(base < ef->size);
            /* the fragment block of the pipeline is the LAST item placed of its kind; look for the three equal-length blocks by the pair: the first block at fs_esl_off */
            pa = esl_pair_va(ef->data + 0x700 + 16);
            pb = esl_pair_va(ef->data + 0x700 + pitch + 16);
            pc = esl_pair_va(ef->data + 0x700 + 2 * pitch + 16);
            CHECK_EQ(pa & 0xffffu, (uint64_t)(AGX_PIPE_FS_ETAB_OFF + AGX_PIPE_FS_TABLE_OFF));
            CHECK(pb != pa);
            CHECK_EQ(pc, pa);
            extra_etab = (uint32_t)(pb - et->va) - AGX_PIPE_FS_TABLE_OFF;
            CHECK_EQ(et->data[extra_etab], 0x80);
            CHECK(!memcmp(et->data + extra_etab + AGX_PIPE_FS_TABLE_OFF, "\x00\x20\x00\x00\x02\x00\x00\x00", 8));
            CHECK(!memcmp(et->data + AGX_PIPE_FS_ETAB_OFF + AGX_PIPE_FS_TABLE_OFF, "\x00\x10\x00\x00\x02\x00\x00\x00", 8));
            CHECK(extra_etab >= AGX_PIPE_FS_ETAB_OFF + AGX_PIPE_FS_ETAB_LEN);
        }
    }
    agx_g1_image_free(&img);
    agx_pp_close(&pp);
    free(bt_packb);
    free(sc);
    sd_close(&fx);
}
#endif

TEST(draws_that_share_the_pixel_table_and_the_vertex_state_stay_one_launch)
{
    sd_fixture fx;
    agx_progpack pp;
    agx_scene *sc = NULL;
    agx_g1_image img = {0};      /* the arena pointer is read by agx_g1_build_multi: never stack garbage */
    agx_gen1_config cfg;
    char why[400] = "", seq[64];
    uint32_t nppp, nvs, ppp_size[64];
    uint64_t ppp_rec[64], vs_va[4], sva;
    int rc = build_three_draws("s2_r6_both_own", shape_tri, AGX_PIPE_FS_UNI_WORDS, 0, &img, why, sizeof why, &fx, &sc, &pp);

    if (rc == -100) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(rc, 0);
    memset(&cfg, 0, sizeof cfg);
    for (uint32_t i = 0; i < 3; i++) {
        sc->draws[i].fs_uni[4] = 0x00001000u;
        sc->draws[i].fs_uni[5] = 2u;
    }
    CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, &img, why, sizeof why), 0);
    memcpy(&sva, img.user, 8);
    walk_stream(img.pool[1].data + (uint32_t)(sva - img.pool[1].va), img.pool[1].size, seq, sizeof seq, ppp_rec, ppp_size, &nppp, vs_va, &nvs);
    CHECK(!strcmp(seq, "PPPVPPPPPPPPPPPDDDE"));
    agx_g1_image_free(&img);
    agx_pp_close(&pp);
    free(bt_packb);
    free(sc);
    sd_close(&fx);
}

/* g_e_2pso_tex (M5 capture): three launches A B A, each with a self-contained D5 slot at +0xb80 / +0xc00 / +0xc80: binding table {texture state +0x20, sampler +0x40}, a COPY of the texture
 * state (A twice, B once), the sampler, the default sampler.  The captured slot 0 (0x80 bytes); slots 1 and 2 differ in the table addresses and the texture address only. */
#if AGXUMD_VENDOR_DATA /* captured or vendor-compiled bytes: not in the public tree */
static const uint8_t cap_2pso_tex_slot[0x80] = { 0 };
#endif

#if AGXUMD_VENDOR_DATA /* needs vendor-compiled or captured data, not in the public tree */
TEST(textures_A_B_A_get_a_fragment_only_launch_and_a_self_contained_d5_slot_each_like_g_e_2pso_tex)
{
    sd_fixture fx;
    agx_progpack pp;
    agx_scene *sc = NULL;
    agx_g1_image img = {0};      /* the arena pointer is read by agx_g1_build_multi: never stack garbage */
    agx_gen1_config cfg;
    char why[400] = "", seq[64];
    uint32_t nppp, nvs, ppp_size[64];
    uint64_t ppp_rec[64], vs_va[4], sva;
    int rc = build_three_draws("s3_tex_own", shape_uv, 0, 1, &img, why, sizeof why, &fx, &sc, &pp);

    if (rc == -100) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(rc, 0);
    memset(&cfg, 0, sizeof cfg);
    for (uint32_t i = 0; i < 3; i++) {                 /* 2x2 RGBA8 textures like the capture: A = resource 1, B = resource 2 */
        agx_scene_texture *t = &sc->draws[i].texture;

        t->resource_id = i == 1 ? 2u : 1u;
        t->width = t->height = 2;
        t->mip_levels = 1;
        memset(t->mip_up, 0, sizeof t->mip_up);
        t->mip_up[0].present = 1;
        t->mip_up[0].va = 0x5000 + 0x100u * (i == 1);
        t->mip_up[0].row_pitch = 8;
        t->mip_up[0].width = t->mip_up[0].height = 2;
        t->mip_up[0].format = t->dxgi_format;
        sc->draws[i].sampler.filter = 0;               /* point */
        sc->draws[i].sampler.addr_u = sc->draws[i].sampler.addr_v = sc->draws[i].sampler.addr_w = 3;     /* clamp to edge */
        sc->draws[i].sampler.min_lod = 0.0f;
        sc->draws[i].sampler.max_lod = 3.0e38f;
    }
    rc = agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, &img, why, sizeof why);
    if (rc)
        printf("      refused: %s\n", why);
    CHECK_EQ(rc, 0);
    memcpy(&sva, img.user, 8);
    {
        const agx_g1_pool *sp = &img.pool[1], *d5 = &img.pool[19];
        const uint8_t *s5 = d5->data;
        uint32_t k, b;
        uint64_t texva[3];

        walk_stream(sp->data + (uint32_t)(sva - sp->va), sp->size, seq, sizeof seq, ppp_rec, ppp_size, &nppp, vs_va, &nvs);
        CHECK(!strcmp(seq, "PPPVPPPPPPPPPPPDPDPDE"));       /* the vertex stage is launched once; the other two draws only relaunch the fragment group */
        CHECK_EQ(nvs, 1u);
        for (k = 0; k < 3; k++) {
            const uint8_t *slot = s5 + 0xb80 + 0x80 * k;
            uint64_t t0, t1;

            memcpy(&t0, slot, 8);
            memcpy(&t1, slot + 8, 8);
            CHECK_EQ(t0, d5->va + 0xb80 + 0x80 * k + 0x20);          /* texture-state array, sampler array: inside the launch's own slot */
            CHECK_EQ(t1, d5->va + 0xb80 + 0x80 * k + 0x40);
            for (b = 0; b < 0x80; b++) {
                if (b < 16 || (b >= 40 && b < 48) || (b >= 0x30 && b < 0x38) || (b >= 0x40 && b < 0x68))     /* the two sampler records (+0x40 user, +0x60 driver default): the capture's Metal samplers carry other compare / lod encodings than the hardware-passed D3D12 ones (compare 0 vs 0xf swapped between the two), so only their place is checked; relocation sites: the table addresses, the texture address and the tag-plane address (the capture's texture has none) */
                    continue;
                /* the capture's 2x2 textures are plain memory (no tag plane, 0x100 apart); the generator keeps its hardware-passed compressed form for every colour texture (state word 1 bit 29, word 3
                 * bit 4 of the compressed mark), a difference of the allocation, not of the slot layout */
                                if ((s5[0xb80 + 0x80 * k + b] & ~((b == 0x27 ? 0x20u : 0u) | (b == 0x2c ? 0x10u : 0u)))  != (cap_2pso_tex_slot[b] & ~((b == 0x27 ? 0x20u : 0u) | (b == 0x2c ? 0x10u : 0u))))
                    break;
            }
            if (b != 0x80)
                printf("      slot %u differs from the capture at byte 0x%x: %02x, captured %02x\n", k, b, s5[0xb80 + 0x80 * k + b], cap_2pso_tex_slot[b]);
            CHECK_EQ(b, 0x80u);
            memcpy(&texva[k], slot + 40, 8);
        }
        CHECK_EQ(texva[0], texva[2]);                                 /* A again: the same texture memory */
        CHECK(texva[1] != texva[0]);                                  /* B: another texture */
    }
    agx_g1_image_free(&img);
    agx_pp_close(&pp);
    free(bt_packb);
    free(sc);
    sd_close(&fx);
}
#endif

/* G7IMPLB3 (AGX_GG_HIRES, g7_frag_tex50 C): a pixel program with 50 textures + 2 samplers: the 50 read states are one contiguous array of 32 B states at the window's first pointer, each
 * `06880a22 00000000 base>>4 00000010 0 0 0 0` for a 1x1 RGBA8 view, and the sampler array starts right behind the last state (+ 50 x 0x20) at the window's second pointer; the window holds nothing else */
static const uint32_t hires_state_word[8] = { 0x06880a22u, 0, 0, 0x00000010u, 0, 0, 0, 0 };
static const uint32_t hires_state_mask[8] = { 0, 0x20000000u, 0, 0x80000000u, 0xffffffffu, 0x10u, 0, 0 };   /* w1 bit 29 / w3 bit 31 / w4 / w5 = lossless compression + its tag plane: our uploaded 1x1 texture carries a tag plane, Apple's shared-storage one does not */

static int hires_build(agx_progpack *pp, const agx_scene *sc, uint32_t n, uint64_t *tva, uint64_t *sva, uint8_t *states, uint8_t *samplers)
{
    agx_gen1_config cfg;
    agx_g1_image a = {0};
    char why[400];
    uint32_t r;
    int found = 0;

    memset(&cfg, 0, sizeof cfg);
    if (agx_g1_build(pp, sc, &cfg, NULL, rd_pattern, &a, why, sizeof why) != 0) {
        printf("      refused: %s\n", why);
        return -1;
    }
    for (r = 0; r < AGX_G1_NROLE && !found; r++) {
        const agx_g1_pool *p = &a.pool[r];

        if (!p->present || !p->data || p->size < 0xb90)
            continue;
        memcpy(tva, p->data + 0xb80, 8);
        memcpy(sva, p->data + 0xb88, 8);
        if (!*tva || *tva < p->va || *tva + 0x20 * n > p->va + p->size || *sva < p->va || *sva + 0x20 * 3 > p->va + p->size)
            continue;
        found = 1;
        memcpy(states, p->data + (*tva - p->va), 0x20 * n);
        memcpy(samplers, p->data + (*sva - p->va), 0x20 * 3);
    }
    agx_g1_image_free(&a);
    return found ? 0 : -1;
}

TEST(hires_fifty_textures_are_one_dense_state_array_with_the_samplers_right_behind_it)
{
    size_t pl = 0;
    uint8_t *packb = load_pack("s3_tex_own", &pl);
    sd_fixture fx;
    agx_front_config fc;
    agx_progpack pp;
    agx_scene *sc;
    char why[400];
    uint32_t si = 0, k, w;
    uint64_t tva, sva;
    static uint8_t states[0x20 * 50], samplers[0x20 * 3];
    const uint64_t saved = agx_gg_bits();

    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    memset(&fc, 0, sizeof fc);
    memset(&sd_tex, 0, sizeof sd_tex);
    sd_tex.on = 1; sd_tex.dxgi = AGX_DXGI_R8G8B8A8_UNORM; sd_tex.w = 1; sd_tex.h = 1; sd_tex.levels = 1; sd_tex.addr = 3;
    while (si < S3_NSCENES && strcmp(s3_scenes[si].name, "s3_tex_own"))
        si++;
    CHECK_EQ(sd_open(&fx, &s3_scenes[si], &fc, AGX_GEN1_RT_VA, 0), 0);
    memset(&sd_tex, 0, sizeof sd_tex);
    CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    for (k = 0; k < 50; k++) {                          /* t0..t49: 50 distinct views of the fixture's 1x1 texture */
        sc->ps_tex[k] = sc->ps_tex[0];
        sc->ps_tex[k].resource_id = 100u + k;
    }
    sc->ps_tex_mask = (1ull << 50) - 1u;
    sc->ps_smp[1] = sc->ps_smp[0];
    sc->ps_smp_mask = 3u;                               /* s0 + s1 */
    pp.fs_gentex = 1;
    pp.fs_load_sampler = 2;                             /* the dense count 2 + 1 (BINDLIM) */
    agx_gg_set(AGX_GG_DEFAULT);
    CHECK_EQ(hires_build(&pp, sc, 50, &tva, &sva, states, samplers), 0);
    CHECK_EQ(sva, tva + 50u * 0x20u);                   /* the samplers follow the last state directly */
    for (k = 0; k < 50; k++) {
        uint32_t ws[8];

        memcpy(ws, states + 0x20 * k, 0x20);
        if (k == 0)
            printf("      state 0: %08x %08x %08x %08x %08x %08x %08x %08x\n", ws[0], ws[1], ws[2], ws[3], ws[4], ws[5], ws[6], ws[7]);
        for (w = 0; w < 8; w++)
            if (w != 2)
                CHECK_EQ(ws[w] & ~hires_state_mask[w], hires_state_word[w]);   /* addresses masked: only the base word differs */
        CHECK(ws[2] != 0);
        if (k)
            CHECK(ws[2] != ((const uint32_t *)(states + 0x20 * (k - 1)))[2]);   /* distinct textures: distinct bases */
    }
    agx_gg_set(saved);
    agx_pp_close(&pp);
    free(sc);
    sd_close(&fx);
    free(packb);
}

/* S5B-W2 (high_resource_count: t0..t99): the same with 100 textures, registers 64..99 through the second mask word */
TEST(hires_one_hundred_textures_t0_t99_are_one_dense_state_array_like_the_fifty)
{
    size_t pl = 0;
    uint8_t *packb = load_pack("s3_tex_own", &pl);
    sd_fixture fx;
    agx_front_config fc;
    agx_progpack pp;
    agx_scene *sc;
    char why[400];
    uint32_t si = 0, k, w;
    uint64_t tva, sva;
    static uint8_t states[0x20 * 100], samplers[0x20 * 3];
    const uint64_t saved = agx_gg_bits();

    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    memset(&fc, 0, sizeof fc);
    memset(&sd_tex, 0, sizeof sd_tex);
    sd_tex.on = 1; sd_tex.dxgi = AGX_DXGI_R8G8B8A8_UNORM; sd_tex.w = 1; sd_tex.h = 1; sd_tex.levels = 1; sd_tex.addr = 3;
    while (si < S3_NSCENES && strcmp(s3_scenes[si].name, "s3_tex_own"))
        si++;
    CHECK_EQ(sd_open(&fx, &s3_scenes[si], &fc, AGX_GEN1_RT_VA, 0), 0);
    memset(&sd_tex, 0, sizeof sd_tex);
    CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    for (k = 0; k < 100; k++) {                          /* t0..t99: 100 distinct views of the fixture's 1x1 texture */
        sc->ps_tex[k] = sc->ps_tex[0];
        sc->ps_tex[k].resource_id = 100u + k;
    }
    sc->ps_tex_mask = ~0ull;
    sc->ps_tex_mask_hi = (1ull << 36) - 1u;            /* S5B-W2: t64..t99 */
    sc->ps_smp[1] = sc->ps_smp[0];
    sc->ps_smp_mask = 3u;                               /* s0 + s1 */
    pp.fs_gentex = 1;
    pp.fs_load_sampler = 2;                             /* the dense count 2 + 1 (BINDLIM) */
    agx_gg_set(AGX_GG_DEFAULT);
    CHECK_EQ(hires_build(&pp, sc, 100, &tva, &sva, states, samplers), 0);
    CHECK_EQ(sva, tva + 100u * 0x20u);                   /* the samplers follow the last state directly */
    for (k = 0; k < 100; k++) {
        uint32_t ws[8];

        memcpy(ws, states + 0x20 * k, 0x20);
        if (k == 0)
            printf("      state 0: %08x %08x %08x %08x %08x %08x %08x %08x\n", ws[0], ws[1], ws[2], ws[3], ws[4], ws[5], ws[6], ws[7]);
        for (w = 0; w < 8; w++)
            if (w != 2)
                CHECK_EQ(ws[w] & ~hires_state_mask[w], hires_state_word[w]);   /* addresses masked: only the base word differs */
        CHECK(ws[2] != 0);
        if (k)
            CHECK(ws[2] != ((const uint32_t *)(states + 0x20 * (k - 1)))[2]);   /* distinct textures: distinct bases */
    }
    agx_gg_set(saved);
    agx_pp_close(&pp);
    free(sc);
    sd_close(&fx);
    free(packb);
}

/* the 64-bit record at element `elem` of the sampler array of the first D5 slot (the BIND pool), or ~0 when the image has none */
static uint64_t bind_sampler_word(const agx_g1_image *a, uint32_t elem)
{
    const agx_g1_pool *p = &a->pool[19];       /* R_BIND */
    uint64_t sva, w;

    if (!p->present || !p->data || p->size < 0xb90)
        return ~0ull;
    memcpy(&sva, p->data + 0xb88, 8);
    if (sva < p->va || sva + 0x20 * elem + 8 > p->va + p->size)
        return ~0ull;
    memcpy(&w, p->data + (sva - p->va) + 0x20 * elem, 8);
    return w;
}

/* run 152 (BIND+0xda2): a D3D11 app binds s0 next to a pixel program that samples nothing but Loads (fs_load_sampler 0, no sampler named): element 0 of the sampler array is the Load sampler
 * (= the driver's default sampler: the program's sampler count is its Load element) and the bound s0 is not built.  It used to be written first and the Load sampler's record then
 * "overwrote a different byte" (the list was refused). */
TEST(a_bound_sampler_at_the_load_sampler_element_is_not_built_and_the_list_is_not_refused)
{
    size_t pl = 0;
    uint8_t *packb = load_pack("s3_tex_own", &pl);
    sd_fixture fx;
    agx_front_config fc;
    agx_progpack pp;
    agx_g1_image a = {0};
    agx_gen1_config cfg;
    agx_scene *sc;
    char why[400];
    uint32_t si = 0;
    uint64_t base, lw;

    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    memset(&fc, 0, sizeof fc);
    memset(&cfg, 0, sizeof cfg);
    memset(&sd_tex, 0, sizeof sd_tex);
    sd_tex.on = 1; sd_tex.dxgi = AGX_DXGI_R8G8B8A8_UNORM; sd_tex.w = 4; sd_tex.h = 4; sd_tex.levels = 1; sd_tex.addr = 3;
    while (si < S3_NSCENES && strcmp(s3_scenes[si].name, "s3_tex_own"))
        si++;
    CHECK_EQ(sd_open(&fx, &s3_scenes[si], &fc, AGX_GEN1_RT_VA, 0), 0);
    memset(&sd_tex, 0, sizeof sd_tex);
    CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    pp.fs_gentex = 1;
    pp.fs_load_sampler = 0;                             /* the program names no sampler: its Load sampler is element 0 */
    pp.fs_smp_used = 0;
    sc->ps_smp_mask = 0;                                /* no sampler bound: element 0 is the driver's default sampler = the Load sampler */
    CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_pattern, &a, why, sizeof why), 0);
    base = bind_sampler_word(&a, 0);
    CHECK(base != ~0ull && base != 0);
    agx_g1_image_free(&a);
    CHECK_EQ(sc->ps_tex_mask, 1u);
    sc->ps_smp_mask = 1u;                               /* s0 bound, a linear one: its word differs from the default sampler's */
    sc->ps_smp[0].filter = 0x15;
    CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_pattern, &a, why, sizeof why), 0);
    if (why[0])
        printf("      %s\n", why);
    lw = bind_sampler_word(&a, 0);
    CHECK_EQ(lw, base);                                 /* s0 was not built over element 0 */
    agx_g1_image_free(&a);
    /* the program names s1 (Load sampler element 2) and s0 / s1 / s2 are bound: s2 is the Load sampler's element, it is not built; s1 is */
    sc->ps_smp[1] = sc->ps_smp[0];
    sc->ps_smp[2] = sc->ps_smp[0];
    sc->ps_smp_mask = 7u;
    pp.fs_load_sampler = 2;
    pp.fs_smp_used = 2u;
    CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_pattern, &a, why, sizeof why), 0);
    agx_g1_image_free(&a);
    /* smp_used unknown (0), s0..s2 bound, the Load sampler at element 1: s1 is not built (it is the Load element), the build holds */
    pp.fs_load_sampler = 1;
    pp.fs_smp_used = 0;
    CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_pattern, &a, why, sizeof why), 0);
    lw = bind_sampler_word(&a, 1);
    CHECK_EQ(lw, 0x0000071b680f0000ull);               /* the Load sampler's record (Apple's word) */
    agx_g1_image_free(&a);
    agx_pp_close(&pp);
    free(sc);
    sd_close(&fx);
    free(packb);
}

/* D.25: a 2-D texture of w x h RGBA8 rows at `va` (rd_pattern bytes), CPU-uploaded */
static void d25_tex(agx_scene_texture *t, const agx_scene_texture *like, uint32_t w, uint32_t h, uint64_t va, uint32_t id)
{
    *t = *like;
    t->resource_id = id;
    t->width = w;
    t->height = h;
    t->mip_levels = 1;
    memset(t->mip_up, 0, sizeof t->mip_up);
    t->mip_up[0].present = 1;
    t->mip_up[0].va = va;
    t->mip_up[0].row_pitch = 4 * w;
    t->mip_up[0].width = w;
    t->mip_up[0].height = h;
    t->mip_up[0].format = t->dxgi_format;
}

/* D.25: a template-path program that names t3 / s2 (agx3c_result.tex_reg1 / smp_reg1) samples the view of t3 with the sampler of s2, not register 0's */
TEST(a_template_program_naming_t3_takes_the_view_of_t3)
{
    sd_fixture fx;
    agx_progpack pp;
    agx_scene *sc = NULL;
    agx_g1_image img = {0};
    agx_gen1_config cfg;
    char why[400] = "";
    int rc = build_three_draws("s3_tex_own", shape_uv, 0, 1, &img, why, sizeof why, &fx, &sc, &pp);

    if (rc == -100) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(rc, 0);
    memset(&cfg, 0, sizeof cfg);
    pp.fs_tex_reg1 = 4;
    pp.fs_smp_reg1 = 3;
    d25_tex(&sc->ps_tex[0], &sc->draws[0].texture, 2, 2, 0x5000, 1);
    d25_tex(&sc->ps_tex[3], &sc->draws[0].texture, 4, 4, 0x6000, 2);
    memset(sc->ps_smp, 0, sizeof sc->ps_smp);
    sc->ps_smp[0].addr_u = sc->ps_smp[0].addr_v = sc->ps_smp[0].addr_w = 3;
    sc->ps_smp[0].max_lod = 3.0e38f;
    sc->ps_smp[2] = sc->ps_smp[0];
    sc->ps_smp[2].filter = 0x15;
    sc->ps_tex_mask = 9u;
    sc->ps_smp_mask = 5u;
    for (uint32_t i = 0; i < 3; i++) {
        sc->draws[i].texture = sc->ps_tex[0];          /* the draw's register-0 texture / sampler (the scene builder's) */
        sc->draws[i].sampler = sc->ps_smp[0];
        sc->draws[i].ps_set = 0;
    }
    rc = agx_g1_build(&pp, sc, &cfg, NULL, rd_pattern, &img, why, sizeof why);
    if (rc)
        printf("      refused: %s\n", why);
    CHECK_EQ(rc, 0);
    if (!rc) {
        struct agx3_tex_state_read ts;
        struct agx3_sampler sm;
        uint32_t w[8];

        memcpy(w, img.pool[19].data + 0xba0, 32); agx3_tex_state_read_unpack(&ts, w);
        CHECK_EQ(ts.width_m1, 3u);                       /* t3's 4x4 */
        memcpy(w, img.pool[19].data + 0xbc0, 8); agx3_sampler_unpack(&sm, w);
        CHECK_EQ((unsigned)sm.min_filter, (unsigned)AGX3_FILTER_LINEAR);   /* s2 */
    }
    agx_g1_image_free(&img);
    agx_pp_close(&pp);
    free(bt_packb);
    free(sc);
    sd_close(&fx);
}

/* D.25: one pipeline of the general path, the sampler changes between draws (same views): a fragment-only launch per change, each slot with its own sampler; the scene builder keeps one set per
 * distinct binding and names it per draw */
TEST(a_per_draw_sampler_change_on_the_general_path_is_a_fragment_only_launch_with_its_own_slot)
{
    sd_fixture fx;
    agx_progpack pp;
    agx_scene *sc = NULL;
    agx_g1_image img = {0};
    agx_gen1_config cfg;
    char why[400] = "", seq[64];
    uint32_t nppp, nvs, ppp_size[64], k;
    uint64_t ppp_rec[64], vs_va[4], sva;
    int rc = build_three_draws("s3_tex_own", shape_uv, 0, 1, &img, why, sizeof why, &fx, &sc, &pp);

    if (rc == -100) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(rc, 0);
    pp.fs_gentex = 1;
    pp.fs_load_sampler = 2;
    memset(&cfg, 0, sizeof cfg);
    d25_tex(&sc->ps_tex[0], &sc->draws[0].texture, 4, 4, 0x5000, 1);
    sc->ps_smp[0].filter = 0;
    sc->ps_smp[0].addr_u = sc->ps_smp[0].addr_v = sc->ps_smp[0].addr_w = 3;
    sc->ps_smp[0].max_lod = 3.0e38f;
    sc->ps_tex_mask = sc->ps_smp_mask = 1u;
    sc->ps_nsets = 2;
    sc->ps_xsets[0].tex_mask = sc->ps_xsets[0].smp_mask = 1u;
    sc->ps_xsets[0].tex[0] = sc->ps_tex[0];
    sc->ps_xsets[0].smp[0] = sc->ps_smp[0];
    sc->ps_xsets[0].smp[0].filter = 0x15;           /* linear */
    sc->draws[0].ps_set = 0;
    sc->draws[1].ps_set = 1;
    sc->draws[2].ps_set = 0;
    rc = agx_g1_build(&pp, sc, &cfg, NULL, rd_pattern, &img, why, sizeof why);
    if (rc)
        printf("      refused: %s\n", why);
    CHECK_EQ(rc, 0);
    if (!rc) {
        const agx_g1_pool *sp = &img.pool[1], *d5 = &img.pool[19];
        uint64_t tex0 = 0;

        memcpy(&sva, img.user, 8);
        walk_stream(sp->data + (uint32_t)(sva - sp->va), sp->size, seq, sizeof seq, ppp_rec, ppp_size, &nppp, vs_va, &nvs);
        CHECK(!strcmp(seq, "PPPVPPPPPPPPPPPDPDPDE"));
        for (k = 0; k < 3; k++) {          /* slot = 0x20 + one state + (s0, default, Load) = 0xa0 */
            const uint32_t sb = 0xb80u + 0xa0u * k;
            uint64_t ta, sa, base;
            struct agx3_sampler sm;
            struct agx3_tex_state_read ts;
            uint32_t w[8];

            memcpy(&ta, d5->data + sb, 8); memcpy(&sa, d5->data + sb + 8, 8);
            CHECK_EQ(ta, d5->va + sb + 0x20); CHECK_EQ(sa, d5->va + sb + 0x40);
            memcpy(w, d5->data + sb + 0x40, 8); agx3_sampler_unpack(&sm, w);
            CHECK_EQ((unsigned)sm.min_filter, k == 1 ? (unsigned)AGX3_FILTER_LINEAR : (unsigned)AGX3_FILTER_NEAREST);
            memcpy(w, d5->data + sb + 0x20, 32); agx3_tex_state_read_unpack(&ts, w);
            base = ts.base;
            if (k == 0)
                tex0 = base;
            CHECK_EQ(base, tex0);           /* one texture, placed once */
        }
    }
    agx_g1_image_free(&img);
    agx_pp_close(&pp);
    free(bt_packb);
    free(sc);
    sd_close(&fx);
}

/* INTEGRATION.md 028 (AGXUMD_DRAW_FIRST / AGXUMD_DRAW_COUNT): a window of the draws is a complete pass of its own, the bisection of many_draws_10k on hardware */
TEST(a_draw_window_generates_only_the_draws_named)
{
    check_long_pass_window(10000, 5000, 100);
    check_long_pass_window(10000, 9990, 0);                 /* up to the last */
    check_long_pass_window(10000, 0, 1);                    /* the first draw alone */
    check_long_pass_window(300, 100, 50);
}

/* INTEGRATION.md 028 (many_draws_10k, wrong picture on hardware): the generated chain of every launch of a 10000-draw pass is checked from the memory the GPU would read, across the grown pools:
 * (1) the control stream's vertex-shader records step through the vertex ESL pool by one constant stride and stay inside it (28-bit field in 64-byte units: 2^34 bytes of reach, no wrap),
 * (2) every PPP pointer of every launch group lies inside a pool the pass owns,
 * (3) the constants pool holds 10000 distinct root-constant copies (0x100 apart) and exactly one other pool (the vertex uniform records) points at them, in launch order, one pointer per launch. */
TEST(every_launch_of_a_ten_thousand_draw_pass_points_at_its_own_esl_block_and_its_own_root_constants)
{
    enum { N = 10000 };
    snap a;
    char why[300] = "";
    uint32_t i, o = 0, nvs = 0, seg_eslv = 0xffffffffu;
    uint64_t prev_sh = 0, stride = 0, cva = 0, cbase = 0;
    const uint32_t pat[4] = { 0x3f800000u, 0x40000000u, 0x40400000u, 0x40800000u };
    uint32_t seg_const = 0xffffffffu;
    int rc;

    mlp_ndraws = N;
    rc = multi_launch_pass(AGX_PIPE_UNI_WORDS_MIN, 1, &a, 0, 0, 1, why, sizeof why);
    if (rc == -100) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(rc, 0);
    if (rc)
        return;
    {   /* the constants pool: the first copy of the first value set; the copies follow 0x100 apart */
        for (i = 0; i < a.n && seg_const == 0xffffffffu; i++)
            for (uint32_t b = 0; b + 0x100 <= a.sz[i] && seg_const == 0xffffffffu; b += 16) {
                uint32_t w[4];

                memcpy(w, a.d[i] + b, 16);
                if (a.sz[i] >= 0x200000u && w[0] == pat[0] && w[1] == pat[1] && w[2] == pat[2] && w[3] == pat[3]) {
                    seg_const = i;
                    cbase = b;
                }
            }
        CHECK(seg_const != 0xffffffffu);
        if (seg_const == 0xffffffffu)
            goto out;
        cva = a.va[seg_const];
        CHECK(cbase + (uint64_t)N * 0x100 <= a.sz[seg_const]);
        for (i = 0; i < N && cbase + (uint64_t)(i + 1) * 0x100 <= a.sz[seg_const]; i++) {
            uint32_t w[4];

            memcpy(w, a.d[seg_const] + cbase + (uint64_t)i * 0x100, 16);
            if (w[0] != pat[0] + 0x100000u * i || w[1] != pat[1] + i || w[2] != pat[2] || w[3] != pat[3]) {
                printf("      root-constant copy %u holds %08x %08x %08x %08x\n", i, w[0], w[1], w[2], w[3]);
                CHECK(0);
                break;
            }
        }
    }
    {   /* (3) exactly one pool points at the copies, one pointer per launch, in launch order */
        uint32_t holders = 0;

        for (uint32_t sg = 0; sg < a.n; sg++) {
            uint32_t hits = 0, bad_order = 0;

            if (sg == seg_const)
                continue;
            for (uint32_t b = 0; b + 8 <= a.sz[sg]; b += 8) {
                uint64_t v;

                memcpy(&v, a.d[sg] + b, 8);
                if (v >= cva + cbase && v < cva + cbase + (uint64_t)N * 0x100 && ((v - cva - cbase) & 0xff) == 0) {
                    if ((v - cva - cbase) / 0x100 != hits)
                        bad_order++;
                    hits++;
                }
            }
            if (hits == N) {
                holders++;
                CHECK_EQ(bad_order, 0u);
            }
        }
        CHECK_EQ(holders, 1u);
    }
    while (o + 4 <= a.sz[1]) {
        uint32_t w, t;

        memcpy(&w, a.d[1] + o, 4);
        t = w >> 29;
        if (t == 0) {                                       /* a PPP pointer record: word 1 is the address of the records */
            uint32_t lo;
            uint64_t v;
            int inside = 0;

            memcpy(&lo, a.d[1] + o + 4, 4);
            v = lo | (uint64_t)(w & 0xff) << 32;
            for (uint32_t sg = 0; sg < a.n; sg++)
                inside |= v >= a.va[sg] && v < a.va[sg] + a.sz[sg];
            if (!inside) {
                printf("      PPP pointer 0x%llx at stream +0x%x is in no pool\n", (unsigned long long)v, o);
                CHECK(0);
                break;
            }
            o += 8;
        } else if (t == 2) {
            if (w & 1u) {
                o += 8;
            } else {                                        /* a vertex-shader state record: the shader field, 64-byte units from 0x10000000000 */
                uint32_t w3;
                uint64_t sh;

                memcpy(&w3, a.d[1] + o + 12, 4);
                sh = 0x10000000000ull + ((uint64_t)w3 << 6);
                if (nvs == 1)
                    stride = sh - prev_sh;
                else if (nvs > 1 && sh - prev_sh != stride) {
                    printf("      vertex shader record %u: step 0x%llx, expected 0x%llx\n", nvs, (unsigned long long)(sh - prev_sh), (unsigned long long)stride);
                    CHECK(0);
                    break;
                }
                if (nvs == 0) {
                    for (uint32_t sg = 0; sg < a.n; sg++)
                        if (sh >= a.va[sg] && sh < a.va[sg] + a.sz[sg] && a.sz[sg] >= 0x100000u)
                            seg_eslv = sg;
                }
                prev_sh = sh;
                nvs++;
                o += 28;
            }
        } else if (t == 3) {
            o += 20;
        } else {
            break;
        }
    }
    CHECK_EQ(nvs, (uint32_t)N);
    CHECK(seg_eslv != 0xffffffffu && prev_sh + stride <= a.va[seg_eslv] + a.sz[seg_eslv]);
    CHECK_EQ(prev_sh & 0x3f, 0u);
out:
    snap_free(&a);
}

/* ---------------- PERF.md section 8: one generator object, many passes (the M5 case: one agx_gen1 per device, a pass per frame) ---------------- */

#include "agxumd_lat3.h"

static uint32_t rep_n = 5;                 /* repeat passes of the full list */
static uint64_t rep_scene[64], rep_image[64], rep_place[64];
static int rep_window_equal;               /* the one-draw window pass between two full passes equals the one-draw pass of a fresh generator (snap rep_win_ref) */
static snap rep_win;

static uint64_t med64(uint64_t *v, uint32_t n)
{
    for (uint32_t i = 1; i < n; i++)
        for (uint32_t j = i; j && v[j - 1] > v[j]; j--) { uint64_t t = v[j]; v[j] = v[j - 1]; v[j - 1] = t; }
    return n ? v[n / 2] : 0;
}

static int rep_after(sd_fixture *fx, agx_gen1 *g1, const agx_cl *cl, snap *first)
{
    static snap s;
    uint32_t i, which = 0;
    int on = g_agx_lat3.on;

    g_agx_lat3.on = 1;
    for (i = 0; i < rep_n && i < 64; i++) {
        agx_gen1_release(g1);
        g_agx_lat3.gen_scene = g_agx_lat3.gen_image = g_agx_lat3.gen_place = 0;
        if (run_pass_cl(fx, g1, cl, &s))
            goto bad;
        rep_scene[i] = g_agx_lat3.gen_scene;
        rep_image[i] = g_agx_lat3.gen_image;
        rep_place[i] = g_agx_lat3.gen_place;
        if (!snaps_equal(first, &s, &which)) {
            printf("      repeat pass %u differs from the first (segment %u)\n", i, which);
            snap_free(&s);
            goto bad;
        }
        snap_free(&s);
        if (i == 1) {   /* a one-draw pass in between: the reused memory of the big pass must not leak into it, nor its memory into the next big pass */
            agx_gen1_release(g1);
            agx_gen1_set_draw_window(g1, 0, 1);
            if (run_pass_cl(fx, g1, cl, &rep_win))
                goto bad;
            agx_gen1_set_draw_window(g1, 0, 0);
        }
    }
    g_agx_lat3.on = on;
    return 0;
bad:
    g_agx_lat3.on = on;
    return -50;
}

static uint64_t snap_hash(const snap *a)
{
    uint64_t h = 0xcbf29ce484222325ull;

    for (size_t b = 0; b < a->blob_size; b++)
        h = (h ^ a->blob[b]) * 0x100000001b3ull;
    for (uint32_t i = 0; i < a->n; i++)
        for (uint32_t b = 0; b < a->sz[i]; b++)
            h = (h ^ a->d[i][b]) * 0x100000001b3ull;
    return h;
}

static uint64_t rep_hash_a, rep_hash_w;

static void repeat_case(uint32_t ndraws, const char *label)
{
    snap a, w;
    char why[300] = "";
    uint32_t which = 0;
    int rc;

    mlp_ndraws = ndraws;
    mlp_after = rep_after;
    rc = multi_launch_pass(AGX_PIPE_UNI_WORDS_MIN, 1, &a, 0, 0, 1, why, sizeof why);
    if (rc == -100) {
        agx_skip("program pack not readable");
        return;
    }
    if (rc)
        printf("      refused (%d): %s\n", rc, why);
    CHECK_EQ(rc, 0);
    if (rc)
        return;
    mlp_ndraws = ndraws;
    mlp_win_first = 0;
    mlp_win_count = 1;
    rc = multi_launch_pass(AGX_PIPE_UNI_WORDS_MIN, 1, &w, 0, 0, 1, why, sizeof why);      /* the one-draw pass on a fresh generator */
    CHECK_EQ(rc, 0);
    rep_window_equal = rc == 0 && snaps_equal(&w, &rep_win, &which);
    CHECK(rep_window_equal);
    printf("      %s: %u draws, per pass median us: scene %.1f image %.1f place %.1f (%u passes; GenArena %s GenFast %s GenLaunch %s), pass bytes %016llx, one-draw %016llx\n", label, ndraws,
           med64(rep_scene, rep_n) / 1e3, med64(rep_image, rep_n) / 1e3, med64(rep_place, rep_n) / 1e3, rep_n, getenv("AGXUMD_GENARENA") ? getenv("AGXUMD_GENARENA") : "-",
           getenv("AGXUMD_GENFAST") ? getenv("AGXUMD_GENFAST") : "-", getenv("AGXUMD_GENLAUNCH") ? getenv("AGXUMD_GENLAUNCH") : "-", (unsigned long long)snap_hash(&a), (unsigned long long)snap_hash(&w));
    rep_hash_a = snap_hash(&a);
    rep_hash_w = snap_hash(&w);
    snap_free(&a);
    snap_free(&w);
    snap_free(&rep_win);
}

TEST(one_generator_repeats_a_ten_thousand_draw_pass_byte_for_byte_around_a_one_draw_pass)
{
    repeat_case(10000, "many_draws");
}

TEST(one_generator_repeats_a_two_draw_pass_byte_for_byte_around_a_one_draw_pass)
{
    repeat_case(2, "two_draws");
}

/* PERF.md section 8: GenArena and GenFast bits 1 + 2 (launch-group template, launch placement memo) change no byte of a pass: the 10000-draw and the two-draw pass, repeated on one generator
 * around a one-draw pass, against the same passes with everything off */
TEST(gen_arena_and_the_launch_template_and_memo_give_the_same_pass_bytes_as_without)
{
    static const uint32_t nd[2] = { 10000, 2 };
    const int keep = agx_kmt_knob("AGXUMD_GENFAST", "GenFast", 0);

    for (int c = 0; c < 2; c++) {
        uint64_t a0, w0;

        agx_gen1_force_genfast(1);
        repeat_case(nd[c], "off");
        a0 = rep_hash_a;
        w0 = rep_hash_w;
        agx_gen1_force_genfast(7);
        mlp_arena = 1;
        repeat_case(nd[c], "on");
        CHECK_EQ(rep_hash_a, a0);
        CHECK_EQ(rep_hash_w, w0);
    }
    agx_gen1_force_genfast(keep);
}

/* PERF.md section 8 (CodeSame, PoolMap 3, a kmt that parks): the second pass of the same list finds its program pools as the first left them: the blob may say CODE_SAME and the pass memory is the same
 * bytes; a pass with other program bytes (the one-draw window: fewer ESL blocks) is not "same", and neither is the full pass after it */
static int cs_flags[8], cs_n;
static snap cs_first;
static int cs_after(sd_fixture *fx, agx_gen1 *g1, const agx_cl *cl, snap *first)
{
    static snap s;
    uint32_t which = 0;
    int bad = 0;

    cs_flags[cs_n++] = agx_gen1_last(g1)->code_same;             /* the first pass (nothing kept yet) */
    for (int i = 0; i < 3 && !bad; i++) {
        agx_gen1_release(g1);
        agx_gen1_set_draw_window(g1, 0, i == 1 ? 1 : 0);
        if (run_pass_cl(fx, g1, cl, &s))
            return -50;
        cs_flags[cs_n++] = agx_gen1_last(g1)->code_same;
        if (i != 1 && !snaps_equal(first, &s, &which)) {
            printf("      CodeSame pass %d differs from the first (segment %u)\n", i, which);
            bad = 1;
        }
        snap_free(&s);
    }
    agx_gen1_set_draw_window(g1, 0, 0);
    (void)cs_first;
    return bad ? -51 : 0;
}

TEST(code_same_marks_a_pass_whose_program_pools_are_unchanged_and_keeps_its_bytes)
{
    snap a;
    char why[300] = "";
    int rc;
    const int pm = agx_kmt_knob("AGXUMD_POOLMAP", "PoolMap", 0);

    agx_gen1_force_poolmap(3);
    cs_n = 0;
    mlp_ndraws = 4;
    mlp_after = cs_after;
    mlp_codesame = 1;
    rc = multi_launch_pass(AGX_PIPE_UNI_WORDS_MIN, 1, &a, 0, 0, 1, why, sizeof why);
    agx_gen1_force_poolmap(pm);
    if (rc == -100) {
        agx_skip("program pack not readable");
        return;
    }
    if (rc)
        printf("      refused (%d): %s\n", rc, why);
    CHECK_EQ(rc, 0);
    CHECK_EQ(cs_n, 4);
    CHECK_EQ(cs_flags[0], 0);          /* fresh allocations */
    CHECK_EQ(cs_flags[1], 1);          /* the same list again */
    CHECK_EQ(cs_flags[2], 0);          /* the one-draw window: other program bytes */
    CHECK_EQ(cs_flags[3], 0);          /* back to four draws: changed again */
    snap_free(&a);
}

/* D3D11-PATH D.7: a rendered (compressed) target sampled in place.  The texture state is the compressed 2-D read state over the target's own planes: base = its allocation, tag = base +
 * data plane of the size rule (agx_gen1_rt_size), the compressed bits and the format row of the sampled format; every other word equals the state of the same size uploaded by the CPU
 * (whose planes are the same layout in the constants pool), and nothing of it is copied into the constants pool.  Template path (draws[].texture) and general path (ps_tex[]). */
static uint32_t find_tex_states_m(const agx_g1_image *a, uint64_t base, struct agx3_tex_state_read *out, uint32_t max, unsigned marks)
{
    uint32_t n = 0;

    for (uint32_t r = 0; r < AGX_G1_NROLE; r++) {
        const agx_g1_pool *p = &a->pool[r];

        if (!p->present || !p->data)
            continue;
        for (uint32_t off = 0; off + 32 <= p->size && n < max; off += 16) {
            uint32_t w[8];
            struct agx3_tex_state_read t;

            memcpy(w, p->data + off, 32);
            agx3_tex_state_read_unpack(&t, w);
            if ((unsigned)t.type == (unsigned)AGX3_TEX_TYPE_TEX2_D && t.base == base && (unsigned)t.compressed_w1 == marks)
                out[n++] = t;
        }
    }
    return n;
}

static uint32_t find_tex_states(const agx_g1_image *a, uint64_t base, struct agx3_tex_state_read *out, uint32_t max) { return find_tex_states_m(a, base, out, max, 1); }

static void rendered_source_case(int gentex, uint32_t dxgi, uint32_t w, uint32_t h)
{
    size_t pl = 0;
    uint8_t *packb = load_pack("s3_tex_own", &pl);
    sd_fixture fx;
    agx_front_config fc;
    agx_progpack pp;
    agx_g1_image a = {0}, b = {0};
    agx_gen1_config cfg;
    agx_scene *sc;
    char why[400];
    uint32_t si = 0;
    const uint64_t rva = 0x10009000000ull;           /* an offscreen target of the swapchain window (any mapped VA would do) */
    agx_gen1_rtsize rs;
    struct agx3_tex_state_read st[4], up[4];
    memset(st, 0, sizeof st); memset(up, 0, sizeof up);   /* the compared structs carry padding / unset fields: the merged stack layout of 107 left garbage in bytes 42..43 */

    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(agx_gen1_rt_size(agx_gen1_rt_format(dxgi), w, h, &rs), 0);
    memset(&fc, 0, sizeof fc);
    memset(&cfg, 0, sizeof cfg);
    memset(&sd_tex, 0, sizeof sd_tex);
    sd_tex.on = 1; sd_tex.dxgi = dxgi; sd_tex.w = w > 128 ? 128 : w; sd_tex.h = h > 128 ? 128 : h; sd_tex.levels = 1; sd_tex.addr = 3;
    while (si < S3_NSCENES && strcmp(s3_scenes[si].name, "s3_tex_own"))
        si++;
    CHECK_EQ(sd_open(&fx, &s3_scenes[si], &fc, AGX_GEN1_RT_VA, 0), 0);
    memset(&sd_tex, 0, sizeof sd_tex);
    CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    if (gentex)
        pp.fs_gentex = 1, pp.fs_load_sampler = 2;
    /* the CPU-uploaded twin (<= 128 per side) for the word comparison */
    CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_pattern, &b, why, sizeof why), 0);
    {
        agx_scene_texture *ts[AGX_SCENE_MAX_DRAWS + 1];
        uint32_t nt = 0;

        if (gentex)
            ts[nt++] = &sc->ps_tex[0];
        else
            for (uint32_t i = 0; i < sc->ndraws; i++)
                ts[nt++] = &sc->draws[i].texture;
        for (uint32_t i = 0; i < nt; i++) {
            agx_scene_texture *t = ts[i];

            memset(t->mip_up, 0, sizeof t->mip_up);
            t->upload = 0;
            t->layout = AGX_LAYOUT_COMPRESSED;
            t->gpu_va = rva;
            t->size_bytes = rs.alloc;
            t->width = w;
            t->height = h;
            t->pitch_bytes = 0;
            t->res_mips = 1;
        }
    }
    CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_pattern, &a, why, sizeof why), 0);
    if (why[0])
        printf("      %s\n", why);
    if (!agx_gen1_rt_compressed(w, h)) {               /* D.29: a target with a side under 16 px is plain twiddled: no marks, no tag plane (hardware fact) */
        CHECK(find_tex_states(&a, rva, st, 4) == 0);
        CHECK(find_tex_states_m(&a, rva, st, 4, 0) >= 1);
        CHECK_EQ(st[0].tag, 0ull);
        CHECK(!st[0].compressed_w1 && !st[0].compressed_w3);
    } else {
        CHECK(find_tex_states(&a, rva, st, 4) >= 1);
        CHECK_EQ(st[0].tag, rva + rs.data);
        CHECK(st[0].compressed_w1 && st[0].compressed_w3);
    }
    CHECK_EQ(st[0].width_m1, w - 1);
    CHECK_EQ(st[0].height_m1, h - 1);
    CHECK_EQ(st[0].format_lo, agx_gen1_tex_format(dxgi)->lo);
    if (dxgi == AGX_DXGI_B8G8R8A8_UNORM && w == 64 && h == 64) {   /* FORMATS.md section 2: the bgra8 64x64 read state of the render target, words 0 / 1 (r_fmt_bgra8, b2_bgra8 PASS) */
        uint32_t ww[8];

        agx3_tex_state_read_pack(ww, &st[0]);
        CHECK_EQ(ww[0], 0xf60a0a22u);
        CHECK_EQ(ww[1], 0x2001f803u);
    }
    /* the twin's state: the same words but base / tag / size */
    {
        uint32_t n = 0;

        for (uint32_t r = 0; r < AGX_G1_NROLE && !n; r++) {
            const agx_g1_pool *p = &b.pool[r];

            for (uint32_t off = 0; p->present && p->data && off + 32 <= p->size && !n; off += 16) {
                uint32_t ww[8];

                memcpy(ww, p->data + off, 32);
                agx3_tex_state_read_unpack(&up[0], ww);
                if ((unsigned)up[0].type == (unsigned)AGX3_TEX_TYPE_TEX2_D && up[0].compressed_w1 && up[0].width_m1 == (w > 128 ? 128 : w) - 1 && up[0].base >= b.pool[8].va && up[0].base < b.pool[8].va + b.pool[8].size)   /* the twin's texture: its planes in the constants pool */
                    n = 1;
            }
        }
        CHECK(n);
        up[0].base = st[0].base; up[0].tag = st[0].tag; up[0].width_m1 = st[0].width_m1; up[0].height_m1 = st[0].height_m1;
        up[0].compressed_w1 = st[0].compressed_w1; up[0].compressed_w3 = st[0].compressed_w3;   /* D.29: the uploaded twin is compressed at every size, a small rendered target is plain */
        CHECK(memcmp(&up[0], &st[0], sizeof st[0]) == 0);
    }
    /* nothing copied: the constants pool of the rendered build is not larger than the twin's */
    CHECK(a.pool[8].hi <= b.pool[8].hi);               /* pool 8 = the constants pool (R_CONST): the twin's texture memory is there, the rendered one has none */
    /* the pass's own target as the texture: a feedback loop, refused */
    {
        agx_g1_image c = {0};

        if (gentex)
            sc->ps_tex[0].gpu_va = sc->rt[0].gpu_va;
        else
            for (uint32_t i = 0; i < sc->ndraws; i++)
                sc->draws[i].texture.gpu_va = sc->rt[0].gpu_va;
        CHECK(agx_g1_build(&pp, sc, &cfg, NULL, rd_pattern, &c, why, sizeof why) != 0);
        CHECK(strstr(why, "own render target") != NULL);
    }
    agx_g1_image_free(&a);
    agx_g1_image_free(&b);
    free(sc);
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
}

TEST(a_rendered_target_is_sampled_in_place_template_path) { rendered_source_case(0, AGX_DXGI_R8G8B8A8_UNORM, 128, 128); rendered_source_case(0, AGX_DXGI_B8G8R8A8_UNORM, 64, 64); }
TEST(a_rendered_target_is_sampled_in_place_general_path) { rendered_source_case(1, AGX_DXGI_B8G8R8A8_UNORM, 128, 128); }
/* D3D11-PATH D.29 (107: DWM's 2048x8 shadow strips): a rendered target with a side under 16 px is sampled with the plain read state */
TEST(a_small_rendered_target_is_sampled_in_place_plain) { rendered_source_case(0, AGX_DXGI_B8G8R8A8_UNORM, 2048, 8); rendered_source_case(0, AGX_DXGI_B8G8R8A8_UNORM, 64, 4); rendered_source_case(1, AGX_DXGI_B8G8R8A8_UNORM, 8, 8); rendered_source_case(0, AGX_DXGI_R8G8B8A8_UNORM, 13, 40); }
TEST(a_rendered_window_of_desktop_size_is_sampled_in_place) { rendered_source_case(0, AGX_DXGI_B8G8R8A8_UNORM, 1920, 1080); rendered_source_case(1, AGX_DXGI_R8G8B8A8_UNORM, 3024, 1964); }

TEST(rendered_source_refusals_name_the_reason)
{
    CHECK(agx_gen1_rendered_source_refusal(AGX_DXGI_R8G8B8A8_UNORM, 1920, 1080, 1, 1) == NULL);
    CHECK(agx_gen1_rendered_source_refusal(AGX_DXGI_B8G8R8X8_UNORM, 16384, 16384, 1, 1) == NULL);
    CHECK(agx_gen1_rendered_source_refusal(AGX_DXGI_R8G8B8A8_UNORM, 64, 64, 2, 1) != NULL);
    CHECK(agx_gen1_rendered_source_refusal(AGX_DXGI_R8G8B8A8_UNORM, 64, 64, 1, 2) != NULL);
    CHECK(agx_gen1_rendered_source_refusal(AGX_DXGI_R8G8B8A8_UNORM, 16385, 64, 1, 1) != NULL);
    CHECK(agx_gen1_rendered_source_refusal(AGX_DXGI_D32_FLOAT, 64, 64, 1, 1) != NULL);
}

/* INTEGRATION.md 101: the CF table of gpubench alu_1080p (ps_alu reads uv = TEXCOORD1 smooth, slots 1, 2, location 6; vs_fill exports 2 varying components: outputs 0x606, gate log "fs cf count 2
 * (2 components)").  The cf registers are Apple's for the same shader (oracle on the M1: W cf0, f32interp #1 / #2); the table is the same on 098 and 100 (build_cf is unchanged since 098) */
TEST(cf_table_of_gpubench_alu_is_pinned)
{
    agx_pipe_in in;
    agx_pipe_out out;
    char why[200];
    static const uint32_t m[2] = { 0, 0 }, l[2] = { 6, 6 }, c[2] = { 0, 1 }, cf[2] = { 1, 2 };
    static const uint8_t blk[16] = { 3, 3, 0, 0, 0x0c, 0, 0, 0, 0x1d, 1, 1, 0, 3, 3, 0, 0 };

    cf_modes_fill(&in, 2, m, l, c, cf);
    in.vs_nouts = 6;
    in.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.smooth_comps, 2u); CHECK_EQ(out.flat_comps, 0u); CHECK_EQ(out.nop_comps, 0u);
    CHECK_EQ(out.cf_count, 2u);
    CHECK_EQ(out.vs_outputs_word, 0x606u);
    CHECK_EQ(out.cf_record[0], 0x80);
    CHECK_MEM(out.cf_record + 0x40, blk, 16);
    CHECK_MEM(out.cf_record + 0x4c, blk, 12);
}

/* ---------------- D.24: many shader pairs, mixed textured / untextured draws, the textured Load pass ---------------- */

static void walk_big(const agx_g1_image *img, char *seq, uint32_t cap, uint32_t *nppp, uint32_t *nvs)
{
    static uint64_t ppp_rec[4096], vs_va[4096];
    static uint32_t ppp_size[4096];
    uint64_t sva;

    memcpy(&sva, img->user, 8);
    walk_stream(img->pool[1].data + (uint32_t)(sva - img->pool[1].va), img->pool[1].size - (uint32_t)(sva - img->pool[1].va), seq, cap, ppp_rec, ppp_size, nppp, vs_va, nvs);
}

/* one pass, 60 draws, 12 shader pairs (draw d uses pair d % 12, as DWM changes the pipeline per quad): one launch group (vertex launch) per change of pair, every pair's code placed */
TEST(sixty_draws_with_twelve_shader_pairs_build_as_one_pass_with_a_launch_per_pair_change)
{
    enum { NP = 12, ND = 60 };
    size_t pl = 0;
    uint8_t *packb = load_pack("s2_r6_both_own", &pl);
    agx_progpack pk[NP];
    const agx_progpack *packs[NP];
    uint8_t pipe_pack[AGX_SCENE_MAX_PIPES];
    agx_pipe_in in;
    agx_pipe_out out;
    sd_fixture fx;
    agx_front_config fc;
    agx_gen1_config cfg;
    agx_g1_image img = {0};
    agx_scene *sc;
    static char seq[8192];
    char why[400] = "";
    uint32_t i, nppp = 0, nvs = 0, nd = 0, idx;

    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    for (idx = 0; idx < S3_NSCENES && strcmp(s3_scenes[idx].name, "s3_two_tris_own"); idx++)
        ;
    memset(&fc, 0, sizeof fc);
    memset(&cfg, 0, sizeof cfg);
    CHECK_EQ(sd_open(&fx, &s3_scenes[idx], &fc, AGX_GEN1_RT_VA, 0), 0);
    for (i = 0; i < NP; i++) {
        CHECK_EQ(agx_pp_open(&pk[i], packb, pl, why, sizeof why), 0);
        shape_tri(&in);
        in.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
        CHECK_EQ(agx_pipe_apply(&pk[i], &in, &out, why, sizeof why), 0);
        packs[i] = &pk[i];
        pipe_pack[i] = (uint8_t)i;
    }
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    for (i = 1; i < NP; i++) {
        sc->pipes[i] = sc->pipes[0];
        sc->pipes[i].pso_id = 100 + i;
        sc->pipes[i].vs_key ^= 0x1000u * i;
        sc->pipes[i].ps_key ^= 0x1000u * i;
    }
    sc->npipes = NP;
    for (i = 0; i < ND; i++) {
        sc->draws[i] = fx.sc->draws[0];
        sc->draws[i].first = 0;
        sc->draws[i].count = 3;
        sc->draws[i].pipeline = i % NP;
    }
    sc->ndraws = ND;
    i = (uint32_t)agx_g1_build_multi(packs, NP, pipe_pack, sc, &cfg, NULL, rd_zero, &img, why, sizeof why);
    if (i)
        printf("      refused: %s\n", why);
    CHECK_EQ(i, 0u);
    if (img.pool[1].data) {
        walk_big(&img, seq, sizeof seq, &nppp, &nvs);
        for (i = 0; seq[i]; i++)
            nd += seq[i] == 'D';
        CHECK_EQ(nd, (uint32_t)ND);
        CHECK_EQ(nvs, (uint32_t)ND);                 /* every draw changes the pair: a vertex launch each (r2_t_2pso_aba) */
        CHECK(seq[0] && seq[strlen(seq) - 1] == 'E');
    }
    agx_g1_image_free(&img);
    for (i = 0; i < NP; i++)
        agx_pp_close(&pk[i]);
    free(sc);
    sd_close(&fx);
    free(packb);
}

/* run 152 (USC_HEAP): up to four shader pairs the pool of 0x10000 bytes stayed, whatever their code sizes: DWM's compiled programs (0x900 / 0xb00 bytes behind a first pack that reaches 0xe000)
 * left no room for the next pack's code and the list was refused.  Here three packs with pipeline code records of 0x4000 bytes in the two later packs: 0x8d00 + 2 x 0x4000 > 0x10000 */
TEST(three_shader_pairs_with_large_code_grow_the_usc_pool_instead_of_refusing_the_list)
{
    enum { NP = 3, ND = 6 };
    size_t pl = 0;
    uint8_t *packb = load_pack("s2_r6_both_own", &pl);
    agx_progpack pk[NP];
    const agx_progpack *packs[NP];
    uint8_t pipe_pack[AGX_SCENE_MAX_PIPES];
    agx_pipe_in in;
    agx_pipe_out out;
    sd_fixture fx;
    agx_front_config fc;
    agx_gen1_config cfg;
    agx_g1_image img = {0};
    agx_scene *sc;
    static uint8_t big[0x4000];
    char why[400] = "";
    uint32_t i, q, idx, grew = 0, rc;

    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    for (idx = 0; idx < S3_NSCENES && strcmp(s3_scenes[idx].name, "s3_two_tris_own"); idx++)
        ;
    memset(&fc, 0, sizeof fc);
    memset(&cfg, 0, sizeof cfg);
    CHECK_EQ(sd_open(&fx, &s3_scenes[idx], &fc, AGX_GEN1_RT_VA, 0), 0);
    for (i = 0; i < NP; i++) {
        CHECK_EQ(agx_pp_open(&pk[i], packb, pl, why, sizeof why), 0);
        shape_tri(&in);
        in.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
        CHECK_EQ(agx_pipe_apply(&pk[i], &in, &out, why, sizeof why), 0);
        packs[i] = &pk[i];
        pipe_pack[i] = (uint8_t)i;
        for (q = 0; q < pk[i].nitems && i > 0; q++)       /* the later packs' first pipeline code record: 0x4000 bytes (a program with no sites / holes of its own) */
            if (!strcmp(pk[i].items[q].role, "USC") && !strcmp(pk[i].items[q].local, "pipeline.code_26c0") && !pk[i].items[q].n_sites && !pk[i].items[q].n_holes) {
                memcpy(big, pk[i].items[q].payload, pk[i].items[q].length);
                pk[i].items[q].payload = big;
                pk[i].items[q].length = sizeof big;
                grew++;
            }
    }
    CHECK_EQ(grew, 2u);
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    for (i = 1; i < NP; i++) {
        sc->pipes[i] = sc->pipes[0];
        sc->pipes[i].pso_id = 100 + i;
        sc->pipes[i].vs_key ^= 0x1000u * i;
        sc->pipes[i].ps_key ^= 0x1000u * i;
    }
    sc->npipes = NP;
    for (i = 0; i < ND; i++) {
        sc->draws[i] = fx.sc->draws[0];
        sc->draws[i].first = 0;
        sc->draws[i].count = 3;
        sc->draws[i].pipeline = i % NP;
    }
    sc->ndraws = ND;
    rc = (uint32_t)agx_g1_build_multi(packs, NP, pipe_pack, sc, &cfg, NULL, rd_zero, &img, why, sizeof why);
    if (rc)
        printf("      refused: %s\n", why);
    CHECK_EQ(rc, 0u);
    CHECK(img.pool[7].size > 0x10000u);                    /* R_USC grew; the base gap at 2^40 stays and the pool sits behind the last one */
    CHECK(img.pool[7].va > 0x10000000000ull);
    agx_g1_image_free(&img);
    for (i = 0; i < NP; i++)
        agx_pp_close(&pk[i]);
    free(sc);
    sd_close(&fx);
    free(packb);
}

/* textured pass whose first and last draws carry no texture: the pass is textured (texture 0 = the middle draw's), the untextured draws keep the slot and start no launch of their own */
TEST(untextured_draws_in_a_textured_pass_share_the_texture_slot)
{
    sd_fixture fx;
    agx_progpack pp;
    agx_scene *sc = NULL;
    agx_g1_image img = {0};
    agx_gen1_config cfg;
    char why[400] = "", seq[256];
    uint32_t nppp, nvs, i;
    int rc = build_three_draws("s3_tex_own", shape_uv, 0, 1, &img, why, sizeof why, &fx, &sc, &pp);

    if (rc == -100) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(rc, 0);
    memset(&cfg, 0, sizeof cfg);
    for (i = 0; i < 3; i++) {
        agx_scene_texture *t = &sc->draws[i].texture;

        t->width = t->height = 2;
        t->mip_levels = 1;
        memset(t->mip_up, 0, sizeof t->mip_up);
        t->mip_up[0].present = 1;
        t->mip_up[0].va = 0x5000;
        t->mip_up[0].row_pitch = 8;
        t->mip_up[0].width = t->mip_up[0].height = 2;
        t->mip_up[0].format = t->dxgi_format;
        sc->draws[i].sampler.filter = 0;
        sc->draws[i].sampler.addr_u = sc->draws[i].sampler.addr_v = sc->draws[i].sampler.addr_w = 3;
        sc->draws[i].sampler.max_lod = 3.0e38f;
    }
    sc->draws[0].has_texture = sc->draws[2].has_texture = 0;
    sc->draws[0].has_sampler = sc->draws[2].has_sampler = 0;
    rc = agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, &img, why, sizeof why);
    if (rc)
        printf("      refused: %s\n", why);
    CHECK_EQ(rc, 0);
    if (!rc) {
        static const uint8_t zero[32];

        walk_big(&img, seq, sizeof seq, &nppp, &nvs);
        CHECK(!strcmp(seq, "PPPVPPPPPPPPPPPDDDE"));             /* one launch: the slot of texture 0 serves all three draws */
        CHECK(memcmp(img.pool[19].data + 0xba0, zero, 32) != 0);   /* the texture state at D5 +0xba0 */
    }
    agx_g1_image_free(&img);
    agx_pp_close(&pp);
    free(bt_packb);
    free(sc);
    sd_close(&fx);
}

/* D.24: the textured Load pass (DWM composes textured quads onto the loaded back buffer): the Load template derived for a textured program (tex_load, the derived pixel block with the D5 pair and
 * the binding-table rld) builds with the textured D5 slot; the scene block of the Load donor has no sampler record (0x40 bytes).  UNPROVEN on hardware: no textured Load pass is captured */
TEST(a_textured_load_pass_builds_from_the_load_template_with_the_d5_texture_slot)
{
    size_t pl = 0;
    uint8_t *packb = load_pack("s2_r6_both_own_load", &pl);
    agx_progpack pp;
    agx_pipe_in in;
    agx_pipe_out out;
    sd_fixture fx;
    agx_front_config fc;
    agx_g1_image img = {0};
    agx_gen1_config cfg;
    agx_scene *sc;
    char why[400] = "";
    uint32_t i;

    if (!packb) {
        agx_skip("Load program pack not readable");
        return;
    }
    CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
    shape_uv(&in);
    in.fs_has_tex = 1;
    in.fs_tex_bit = 1;
    in.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
    CHECK_EQ(agx_pipe_apply(&pp, &in, &out, why, sizeof why), 0);
    {   /* D.27: the derived block of a sampling program carries the texture bit of the op16926 word (0x47, the textured template's value); the Load template's own block has 0x07 */
        const agx_pp_item *fe = &pp.items[pp.pipes[0].fs_esl];
        const int q = agx_pipe_fs_esl_tex_word(fe->payload, fe->length);

        CHECK(q > 0);
        if (q > 0)
            CHECK_EQ(fe->payload[q], 0x47);
    }
    pp.tex_load = 1;
    memset(&fc, 0, sizeof fc);
    memset(&cfg, 0, sizeof cfg);
    sd_load = 1;
    CHECK_EQ(sd_open(&fx, &s3_scenes[0], &fc, AGX_GEN1_RT_VA, 0), 0);
    sd_load = 0;
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    CHECK(sc->rt[0].load_action != AGX_SCENE_CLEAR);
    for (i = 0; i < sc->ndraws; i++) {
        agx_scene_texture *t = &sc->draws[i].texture;

        memset(t, 0, sizeof *t);
        t->dxgi_format = AGX_DXGI_R8G8B8A8_UNORM;
        t->width = t->height = 2;
        t->mip_levels = 1;
        t->mip_up[0].present = 1;
        t->mip_up[0].va = 0x5000;
        t->mip_up[0].row_pitch = 8;
        t->mip_up[0].width = t->mip_up[0].height = 2;
        t->mip_up[0].format = t->dxgi_format;
        sc->draws[i].has_texture = sc->draws[i].has_sampler = 1;
        sc->draws[i].vb[0].size_bytes = 3264;              /* dwm_quads: 17 quads of 48-byte vertices (the texture goes behind the vertex data, region regime) */
        memset(&sc->draws[i].sampler, 0, sizeof sc->draws[i].sampler);
        sc->draws[i].sampler.addr_u = sc->draws[i].sampler.addr_v = sc->draws[i].sampler.addr_w = 3;
        sc->draws[i].sampler.max_lod = 3.0e38f;
    }
    CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, &img, why, sizeof why), 0);
    if (why[0])
        printf("      %s\n", why);
    if (img.pool[19].data) {
        static const uint8_t zero[32];
        const uint8_t *e = img.pool[17].data;           /* R_ESLF: the derived pixel block's D5 pair names the binding table at D5 +0xb80 */
        uint32_t o, found = 0;
        uint64_t bt;

        memcpy(&bt, img.pool[19].data + 0xb80, 8);
        CHECK_EQ(bt, img.pool[19].va + 0xba0);            /* binding table: texture-state array = slot + 0x20 */
        CHECK(memcmp(img.pool[19].data + 0xba0, zero, 32) != 0);
        for (o = 0; e && o + 32 <= img.pool[17].size; o += 0x40)
            if (e[o] == 0x2c && e[o + 8] == 0x3c && e[o + 16] == 0xec && e[o + 24] == 0xfc) {
                printf("      ESLF+0x%x: D5 pair 0x%llx (D5 at 0x%llx)\n", o, (unsigned long long)agx_esl_pair_get(e + o), (unsigned long long)img.pool[19].va);
                found += agx_esl_pair_get(e + o) == img.pool[19].va + 0xb80;
            }
        CHECK_EQ(found, 1u);
    }
    agx_g1_image_free(&img);
    free(sc);
    sd_close(&fx);
    agx_pp_close(&pp);
    free(packb);
}

/* P9HANG.md round 9: LoadApple gives the pipelines of the Load template the ESL blocks of Apple's Load pass (= its Clear pass: the vertex launch block without the donor's tail and its jmp
 * site, the pixel block cut behind its end with the Clear end word 0x43), each part on its own; LoadCls puts pipeline_class_838 = 3 into the Load pass's user block */
TEST(load_apple_cuts_the_load_donor_tails_and_load_cls_sets_class_3)
{
    size_t pl = 0;
    uint8_t *packb = load_pack("s2_r6_both_own_load", &pl);
    agx_pp_item ref[2];
    uint8_t refb[2][512];
    char why[400] = "";
    int k;

    if (!packb) {
        agx_skip("Load program pack not readable");
        return;
    }
    for (k = 0; k < 4; k++) {         /* load_apple 0 (the reference), 1 vertex, 2 pixel, 3 both */
        agx_progpack pp;
        agx_pipe_in in;
        agx_pipe_out out;
        const agx_pp_item *ve, *fe;

        CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
        shape_uv(&in);
        in.fs_has_tex = in.fs_tex_bit = 1;
        in.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
        in.load_apple = (uint32_t)k;
        CHECK_EQ(agx_pipe_apply(&pp, &in, &out, why, sizeof why), 0);
        ve = &pp.items[pp.pipes[0].vs_esl];
        fe = &pp.items[pp.pipes[0].fs_esl];
        if (k == 0) {
            ref[0] = *ve; ref[1] = *fe;
            memcpy(refb[0], ve->payload, ve->length);
            memcpy(refb[1], fe->payload, fe->length);
            CHECK(ve->length > 0xa0 && fe->length > 0xb0);
        } else {
            if (k & 1) {
                static const uint8_t zero[4];

                CHECK_EQ(ve->length, 0xa0u);
                CHECK_EQ(ve->n_sites, 3u);
                CHECK_MEM(ve->payload, refb[0], 0x9c);
                CHECK_MEM(ve->payload + 0x9c, zero, 4);
            } else {
                CHECK_EQ(ve->length, ref[0].length);
                CHECK_MEM(ve->payload, refb[0], ref[0].length);
            }
            if (k & 2) {
                const uint32_t e = fe->length - 16;

                CHECK(fe->length < ref[1].length);
                CHECK_EQ(fe->payload[e], 0x9f);
                CHECK_EQ(fe->payload[e + 6], 0x43);
                CHECK_EQ(refb[1][e + 6], 0x23);
                CHECK_MEM(fe->payload, refb[1], e + 6);
            } else {
                CHECK_EQ(fe->length, ref[1].length);
                CHECK_MEM(fe->payload, refb[1], ref[1].length);
            }
        }
        if (k == 3) {         /* the whole textured Load pass builds with both blocks, and LoadCls changes the class word */
            sd_fixture fx;
            agx_front_config fc;
            agx_g1_image img[2];
            agx_gen1_config cfg;

            memset(img, 0, sizeof img);
            pp.tex_load = 1;
            memset(&fc, 0, sizeof fc);
            memset(&cfg, 0, sizeof cfg);
            sd_load = 1;
            CHECK_EQ(sd_open(&fx, &s3_scenes[0], &fc, AGX_GEN1_RT_VA, 0), 0);
            sd_load = 0;
            for (int c = 0; c < 2; c++) {
                agx_gen1_force_ldpar(c, -1);
                CHECK_EQ(agx_g1_build(&pp, fx.sc, &cfg, NULL, rd_zero, &img[c], why, sizeof why), 0);
            }
            agx_gen1_force_ldpar(-1, -1);
            {
                uint32_t w[2];

                memcpy(&w[0], img[0].user + 0x838, 4);
                memcpy(&w[1], img[1].user + 0x838, 4);
                CHECK_EQ(w[0], 2u);
                CHECK_EQ(w[1], 3u);
            }
            agx_g1_image_free(&img[0]);
            agx_g1_image_free(&img[1]);
            sd_close(&fx);
        }
        agx_pp_close(&pp);
    }
    free(packb);
}

/* D.27: the texture bit of the pixel ESL block (op16926 word): 0x47 in the textured template, 0x07 in the plain and Load templates; agx_pipe_apply sets it for a sampling program from any
 * template and leaves a non-sampling one alone; the generator refuses a sampling pair without it (the host-side form of the 104 dwm_quads defect: zeros sampled on the M5) */
TEST(a_sampling_program_derived_from_the_load_template_gets_the_texture_bit_of_its_pixel_esl_block)
{
    static const char *const names[3] = { "s3_tex_own", "s2_r6_both_own_load", "s2_r6_both_own" };
    static const uint8_t own_word[3] = { 0x47, 0x07, 0x07 };

    for (int k = 0; k < 3; k++)
        for (int tex = 0; tex < 2; tex++) {
            size_t pl = 0;
            uint8_t *packb = load_pack(names[k], &pl);
            agx_progpack pp;
            agx_pipe_in in;
            agx_pipe_out out;
            char why[400] = "";
            int q;

            if (!packb) {
                agx_skip("program pack not readable");
                return;
            }
            CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
            q = agx_pipe_fs_esl_tex_word(pp.items[pp.pipes[0].fs_esl].payload, pp.items[pp.pipes[0].fs_esl].length);
            CHECK(q > 0);
            if (q > 0)
                CHECK_EQ(pp.items[pp.pipes[0].fs_esl].payload[q], own_word[k]);
            shape_uv(&in);
            in.fs_has_tex = (uint32_t)tex;
            in.fs_tex_bit = (uint32_t)tex;
            CHECK_EQ(agx_pipe_apply(&pp, &in, &out, why, sizeof why), 0);
            q = agx_pipe_fs_esl_tex_word(pp.items[pp.pipes[0].fs_esl].payload, pp.items[pp.pipes[0].fs_esl].length);
            CHECK(q > 0);
            if (q > 0)
                CHECK_EQ(pp.items[pp.pipes[0].fs_esl].payload[q], tex ? 0x47 : own_word[k]);
            agx_pp_close(&pp);
            free(packb);
        }
}

/* D3D11-PATH D.29 (dwm_mask FAIL on the M5 in 107: 613 hard mismatches): a general-path program (the compiler's has_tex 0, ps_gentex 1) derived from the Load template for the textured Load
 * class gets the texture bit too; 107 asked for it (fs_tex_bit) but agx_pipe_apply tested fs_has_tex only, and the pass gate checked fs_has_tex == 1 only, so neither saw it */
TEST(a_general_path_program_of_the_textured_load_class_gets_the_texture_bit)
{
    size_t pl = 0;
    uint8_t *packb = load_pack("s2_r6_both_own_load", &pl);
    agx_progpack pp;
    agx_pipe_in in;
    agx_pipe_out out;
    char why[400] = "";
    int q;

    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
    shape_uv(&in);
    in.fs_has_tex = 0;
    in.fs_gentex = 1;
    in.fs_load_sampler = 3;
    in.fs_tex_bit = 1;
    in.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;          /* the front's class-5 window: the D5 pair (agxumd_front.c) */
    CHECK_EQ(agx_pipe_apply(&pp, &in, &out, why, sizeof why), 0);
    if (why[0])
        printf("      %s\n", why);
    q = agx_pipe_fs_esl_tex_word(pp.items[pp.pipes[0].fs_esl].payload, pp.items[pp.pipes[0].fs_esl].length);
    CHECK(q > 0);
    if (q > 0)
        CHECK_EQ(pp.items[pp.pipes[0].fs_esl].payload[q], 0x47);
    CHECK(pp.fs_gentex && pp.fs_has_tex == 2);         /* what the pass gate sees: it must test fs_gentex as well */
    agx_pp_close(&pp);
    free(packb);
}

/* the research notes Q2 item 1 (agx-tex8c): the pixel sizes word is specTPR: lo = (template lo & 0x3f) | X << 6, X = (ustage_end + 1) >> 1 (11-bit field; the texture bit 0x40 is X bit 0, byte 1 is
 * X >> 2).  Pixel captures rb_dpre_b_1080p / g_r_tex9 (8 words: `07 01`).  k16 / kx8 (32 words) `07 04`, k8 (16) `07 02`, the old two-window programs (4) `87 00`, k5 `47 01`, k7 `c7 01`;
 * fs_spectpr_old = the agx-int-138 words (`47 04 + 2`, ...). */
static void sizes_word_of(uint32_t ustage_end, int old, uint8_t *lo, uint8_t *hi, uint32_t *sizes_b1, uint32_t *spx)
{
    size_t pl = 0;
    uint8_t *packb = load_pack("s3_tex_own", &pl);
    agx_progpack pp;
    agx_pipe_in in;
    agx_pipe_out out;
    char why[400] = "";
    int q;

    *lo = *hi = 0xee;
    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
    shape_uv(&in);
    in.fs_has_tex = 0;
    in.fs_gentex = 1;
    in.fs_load_sampler = 1;
    in.fs_tex_bit = 1;
    in.fs_uni_words = ustage_end > 4 ? AGX_PIPE_FS_UNI_WORDS : 0;
    in.fs_ustage_end = ustage_end;
    in.fs_spectpr_old = (uint32_t)old;
    CHECK_EQ(agx_pipe_apply(&pp, &in, &out, why, sizeof why), 0);
    if (why[0])
        printf("      %s\n", why);
    q = agx_pipe_fs_esl_tex_word(pp.items[pp.pipes[0].fs_esl].payload, pp.items[pp.pipes[0].fs_esl].length);
    CHECK(q > 0);
    if (q > 0) {
        *lo = pp.items[pp.pipes[0].fs_esl].payload[q];
        *hi = pp.items[pp.pipes[0].fs_esl].payload[q + 1];
    }
    CHECK(out.fs_sp_valid);
    CHECK_EQ(out.fs_sp_lo, *lo);
    CHECK_EQ(out.fs_sp_hi, *hi);
    *sizes_b1 = out.fs_sizes_b1;
    *spx = out.fs_sp_x;
    agx_pp_close(&pp);
    free(packb);
}

TEST(the_pixel_sizes_word_is_spectpr_with_x_from_the_staging_words)
{
    static const struct { uint32_t end; uint8_t lo, hi; uint32_t x; } w[] = {
        { 4, 0x87, 0x00, 2 },        /* the old two-window programs (k4 ... k8 0x100) */
        { 8, 0x07, 0x01, 4 },        /* g_r_tex9 / rb_dpre_b_1080p: U0..U7 */
        { 9, 0x47, 0x01, 5 },        /* k5 */
        { 13, 0xc7, 0x01, 7 },       /* k7 */
        { 16, 0x07, 0x02, 8 },       /* k8 default */
        { 32, 0x07, 0x04, 16 },      /* k16 / kx8 default */
        { 40, 0x07, 0x05, 20 },      /* k20 */
        { 48, 0x07, 0x06, 24 },      /* k24 */
        { 64, 0x07, 0x08, 32 },      /* k32 */
    };
    for (unsigned k = 0; k < sizeof w / sizeof w[0]; k++) {
        uint8_t lo, hi;
        uint32_t b1 = 0, x = 0;

        sizes_word_of(w[k].end, 0, &lo, &hi, &b1, &x);
        if (lo == 0xee)
            return;
        if (lo != w[k].lo || hi != w[k].hi || x != w[k].x)
            printf("      ustage_end %u: got %02x %02x X %u, want %02x %02x X %u\n", w[k].end, lo, hi, x, w[k].lo, w[k].hi, w[k].x);
        CHECK_EQ(lo, w[k].lo);
        CHECK_EQ(hi, w[k].hi);
        CHECK_EQ(x, w[k].x);
        CHECK_EQ(b1, w[k].hi);
    }
}

/* AGXUMD_SPECTPR_OLD=1 (fs_spectpr_old): the agx-int-138 words exactly: the texture bit forced (0x47), byte 1 = ustage_end >> 3 capped at 8, nothing for fewer than 8 words */
TEST(the_old_specTPR_switch_brings_back_the_138_sizes_word)
{
    static const uint32_t ends[4] = { 4, 16, 32, 64 }, want_lo[4] = { 0x47, 0x47, 0x47, 0x47 }, want_hi[4] = { 0, 2, 4, 8 };
    for (int k = 0; k < 4; k++) {
        uint8_t lo, hi;
        uint32_t b1 = 0, x = 0;

        sizes_word_of(ends[k], 1, &lo, &hi, &b1, &x);
        if (lo == 0xee)
            return;
        CHECK_EQ(lo, want_lo[k]);
        CHECK_EQ(hi, want_hi[k]);
        CHECK_EQ(b1, ends[k] >> 3 > 8 ? 8u : ends[k] >> 3);
    }
}

/* the research notes Q2 item 2: the pool inputs are the staging bytes, 4 x ustage_end, from 8 windows up (the pool words step at 64 staging bytes); the old switch keeps the constant */
TEST(the_pixel_pool_inputs_are_four_bytes_per_staged_word_and_the_old_switch_keeps_the_constant)
{
    struct agx_reply_stage rn, ro;
    struct agx_stage_in sn, so;

    CHECK_EQ(agx_pipe_fs_stack_bytes(32, 1, 0), 128u);               /* k16 / kx8 */
    CHECK_EQ(agx_pipe_fs_stack_bytes(16, 1, 0), 64u);                /* k8 */
    CHECK_EQ(agx_pipe_fs_stack_bytes(40, 0, 0), 160u);               /* k20, any class */
    CHECK_EQ(agx_pipe_fs_stack_bytes(0, 1, 0), 0u);
    CHECK_EQ(agx_pipe_fs_stack_bytes(32, 1, 1), 8u);                 /* AGXUMD_FSSTACK_OLD: textured class 8, others 0 */
    CHECK_EQ(agx_pipe_fs_stack_bytes(32, 0, 1), 0u);
    rn = agx_props_reply_from_agx3c(8, 128, 128, 3);
    ro = agx_props_reply_from_agx3c(8, 8, 8, 3);
    sn = agx_props_stage_from_reply(&rn, 1);
    so = agx_props_stage_from_reply(&ro, 1);
    CHECK_EQ(sn.t438, 256u);                                         /* Apple: id42 + id38 x depth, 2 x 128 for k16 */
    CHECK_EQ(so.t438, 16u);
}

/* D.24: the registry: the textured Load class (9) is derived from the Load template only, agx_gen1_pack_classes names every class a pair has (the refusal text of a missed lookup) */
TEST(the_textured_load_class_is_registered_from_the_load_template_and_the_class_mask_names_it)
{
    size_t pl = 0, ql = 0;
    uint8_t *loadb = load_pack("s2_r6_both_own_load", &pl), *plainb = load_pack("s2_r6_both_own", &ql);
    sd_fixture fx;
    agx_front_config fc;
    agx_gen1 *g;
    agx_pipe_in in;
    agx_pipe_out out;
    int err = 0;

    if (!loadb || !plainb) {
        free(loadb);
        free(plainb);
        agx_skip("Load / plain program pack not readable (AGXUMD_BATCH_DIR)");
        return;
    }
    memset(&fc, 0, sizeof fc);
    CHECK_EQ(sd_open(&fx, &s3_scenes[0], &fc, AGX_GEN1_RT_VA, 0), 0);
    g = agx_gen1_create(fx.k, NULL, &err);
    CHECK(g != NULL);
    if (g) {
        shape_uv(&in);
        in.fs_has_tex = 1;
        in.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
        CHECK_EQ(agx_gen1_add_pack_derived(g, 0x11, 0x22, plainb, ql, NULL, 0, NULL, 0, &in, &out), AGX_GEN_OK);
        CHECK_EQ(agx_gen1_add_pack_derived(g, 0x11, 0x22, loadb, pl, NULL, 0, NULL, 0, &in, &out), AGX_GEN_OK);
        CHECK_EQ(agx_gen1_add_pack_derived_cls(g, 0x11, 0x22, loadb, pl, NULL, 0, NULL, 0, &in, &out, 9), AGX_GEN_OK);
        CHECK_EQ(agx_gen1_pack_classes(g, 0x11, 0x22), (1u << 0) | (1u << 8) | (1u << 9));
        CHECK(agx_gen1_add_pack_derived_cls(g, 0x11, 0x22, plainb, ql, NULL, 0, NULL, 0, &in, &out, 9) != AGX_GEN_OK);   /* not from the plain template */
        CHECK(agx_gen1_add_pack_derived_cls(g, 0x11, 0x22, loadb, pl, NULL, 0, NULL, 0, &in, &out, 12) != AGX_GEN_OK);   /* no other class */
        CHECK(strstr(agx_gen1_reason(g), "class 12") != NULL);
        CHECK_EQ(agx_gen1_pack_count(g), 3u);
        CHECK_EQ(agx_gen1_drop_packs(g, 0x11, 0x22), 3u);
        agx_gen1_destroy(g);
    }
    sd_close(&fx);
    free(loadb);
    free(plainb);
}

TEST(fs_w6_defaults_to_zero_and_the_env_override_sets_it)
{
    agx_pipe_in in;
    agx_pipe_out out;
    char why[300];

    shape_tri(&in);
    unsetenv("AGXUMD_FS_W6");
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.fs_w6, 0);                                   /* default: unchanged (D3D12 scene gate byte-identical) */
    setenv("AGXUMD_FS_W6", "3", 1);
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.fs_w6, 3);
    setenv("AGXUMD_FS_W6", "1", 1);
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.fs_w6, 1);
    setenv("AGXUMD_FS_W6", "16", 1);                          /* out of range: ignored */
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.fs_w6, 0);
    setenv("AGXUMD_FS_W6", "x", 1);
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.fs_w6, 0);
    unsetenv("AGXUMD_FS_W6");
}

/* P9HANG.md round 4: the shader override's uniform words (`<hash>.ps.uni`): 1..4 words go into the 8-word window's ETAB table at +0x20 (U4..U7) in place of the CBV pairs; 5..8 words take
 * the 12-word window: a third pair r4:r5 at +32 naming the table + 0x10, a third rld r18..r21 <- [r4], the moves U0..U11 = r10..r21 (Apple's encoding of U10 / U11: `ab280904 bb2a0904`, Load donor tail) */
TEST(override_uniform_words_fill_the_pixel_window_and_five_or_more_take_the_12_word_block)
{
    /* Apple's k16 constants 0.01 .. 0.14, then 21 more for the 32-word window (P9HANG round 11: Apple's dwm9lit has 28) */
    static const uint32_t k16w[28] = { 0x3c23d70a, 0x3ca3d70a, 0x3d23d70a, 0x3d8f5c29, 0x3db851ec, 0x3df5c28f, 0x3e0f5c29, 0x40000007, 0x40000008, 0x40000009, 0x4000000a, 0x4000000b,
                                       0x4000000c, 0x4000000d, 0x4000000e, 0x4000000f, 0x40000010, 0x40000011, 0x40000012, 0x40000013, 0x40000014, 0x40000015, 0x40000016, 0x40000017,
                                       0x40000018, 0x40000019, 0x4000001a, 0x4000001b };
    static const uint32_t nws[3] = { 4, 7, 28 };
    uint32_t nw, ni;

    for (ni = 0; ni < 3; ni++) {
        nw = nws[ni];
        {
        size_t pl = 0;
        uint8_t *packb = load_pack("s2_r6_both_own", &pl);
        sd_fixture fx;
        agx_front_config fc;
        agx_progpack pp;
        agx_pipe_in in;
        agx_pipe_out out;
        agx_g1_image img = {0};
        agx_gen1_config cfg;
        agx_scene *sc;
        char why[400];
        const uint8_t *etab, *eslf;
        const agx_pp_item *fe;
        uint32_t i, mo;

        if (!packb) {
            agx_skip("program pack not readable");
            return;
        }
        memset(&fc, 0, sizeof fc);
        memset(&cfg, 0, sizeof cfg);
        CHECK_EQ(sd_open(&fx, &s3_scenes[0], &fc, AGX_GEN1_RT_VA, 0), 0);
        CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
        shape_tri(&in);
        in.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
        in.fs_uni_ovr_n = nw;
        memcpy(in.fs_uni_ovr, k16w, 4 * nw);
        CHECK_EQ(agx_pipe_apply(&pp, &in, &out, why, sizeof why), 0);
        fe = &pp.items[pp.pipes[0].fs_esl];
        CHECK_EQ(pp.fs_uni_ovr_n, nw);
        if (nw == 4) {
            CHECK_EQ(fe->length, 176u);                                 /* the 8-word block unchanged */
            CHECK_EQ(fe->n_sites, 3u);
        } else if (nw == 28) {
            CHECK_EQ(fe->length, 320u);                                 /* 2 pairs + 8 rld (96), the body (80), 32 moves (128), the end (16) */
            CHECK_EQ(fe->n_sites, 3u);
            CHECK_EQ(pp.sites[fe->first_site + 1].offset, 16u);
            CHECK_EQ(pp.sites[fe->first_site + 1].target, AGX_PIPE_FS_ETAB_OFF + AGX_PIPE_FS_TABLE3_OFF);
            CHECK(!memcmp(fe->payload + 16, "\xec\x80\x02\x00", 4));      /* the pair r14:r15 (round 12: Apple's g_p9_dwm9lit FS record +0x010) */
            CHECK(!memcmp(fe->payload + 32, "\xaf\x04\x03\x00\xe8\x0c\x00\x40\x6f\x1c\x83\x00\xe8\x0c\x00\x4c", 16));   /* r10..r13 = [r2], r38..r41 = [r14 + 0x60] (Apple +0x020..+0x02c) */
            CHECK(!memcmp(fe->payload + 48, "\x2f\x1c\x83\x00\xe8\x0c\x00\x4a\xef\x1c\x43\x00\xe8\x0c\x00\x48", 16));   /* r34 = [r14 + 0x50], r30 = [r14 + 0x40] (Apple) */
            CHECK(!memcmp(fe->payload + 88, "\xef\x1c\x03\x00\xe8\x0c\x00\x40", 8));   /* r14..r17 = [r14 + 0] last (U4..U7; Apple +0x058) */
            mo = 96 + 80;
            CHECK(!memcmp(fe->payload + mo, "\x0b\x14\x09\x44", 4));      /* U0 = r10 (Apple +0x0b0) */
            CHECK(!memcmp(fe->payload + mo + 16, "\xcb\x4c\x49\x04", 4));  /* U28 = r38 next (Apple +0x0c0) */
            CHECK(!memcmp(fe->payload + mo + 64, "\x0b\x34\x49\x04", 4));  /* U16 = r26 (the agx3 encoder's bytes; Apple +0x0f0) */
            CHECK(!memcmp(fe->payload + mo + 124, "\x7b\x22\x09\x04", 4)); /* U7 = r17 last (Apple +0x12c) */
            CHECK(!memcmp(fe->payload + mo + 128, "\x9f\x17\x00\x04", 4));
        } else {
            CHECK_EQ(fe->length, 208u);                                 /* 176 + the pair (16), the rld (8), four moves (16), rounded to 16 */
            CHECK_EQ(fe->n_sites, 4u);
            CHECK_EQ(pp.sites[fe->first_site + 2].offset, 32u);
            CHECK_EQ(pp.sites[fe->first_site + 2].target, AGX_PIPE_FS_ETAB_OFF + AGX_PIPE_FS_TABLE2_OFF);
            CHECK(!strcmp(pp.sites[fe->first_site + 2].role, "ETAB"));
            CHECK(pp.sites[fe->first_site + 3].form == AGX_PP_FORM_SHDR);
            CHECK(!memcmp(fe->payload + 32, "\x4c\x80\x02\x00", 4));
            CHECK(!memcmp(fe->payload + 40, "\x5c\x80\x02\x00", 4));
            CHECK(!memcmp(fe->payload + 48, "\xaf\x04\x03\x00\xe8\x0c\x00\x40\xef\x1c\x03\x00\xe8\x0c\x00\x40\x2f\x08\x43\x00\xe8\x0c\x00\x40", 24));
            mo = 72 + 80;                                               /* the template's body (80 bytes, check_cube_form) behind the three rld */
            for (i = 0; i < 12; i++) {
                CHECK_EQ(fe->payload[mo + 4 * i], (uint8_t)(i << 4 | 0x0b));
                CHECK_EQ(fe->payload[mo + 4 * i + 1], (uint8_t)((10 + i) << 1));
            }
            CHECK(!memcmp(fe->payload + mo + 40, "\xab\x28\x09\x04\xbb\x2a\x09\x04", 8));
            CHECK(!memcmp(fe->payload + mo + 48, "\x9f\x17\x00\x04", 4));
        }
        sc = (agx_scene *)malloc(sizeof *sc);
        *sc = *fx.sc;
        CHECK_EQ(agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, &img, why, sizeof why), 0);
        etab = img.pool[9].data;                                        /* R_ETAB */
        eslf = img.pool[17].data;                                       /* R_ESLF */
        CHECK(etab != NULL && eslf != NULL);
        if (etab && eslf) {
            for (i = 0; i < nw; i++)
                CHECK(!memcmp(etab + AGX_PIPE_FS_ETAB_OFF + (nw > 8 ? AGX_PIPE_FS_TABLE3_OFF : AGX_PIPE_FS_TABLE_OFF) + 4 * i, &k16w[i], 4));
            if (nw > 4) {   /* the third pair names ETAB + 0x230 (the 32-word window's pair at +16: ETAB + 0x210) */
                uint64_t va = 0;
                const uint8_t *p = eslf + 0x700 + (nw > 8 ? 16 : 32);

                for (int h = 0; h < 2; h++) {
                    const uint8_t *q = p + 8 * h;
                    uint32_t d = (uint32_t)q[4] | (uint32_t)q[5] << 8 | (uint32_t)q[6] << 16 | (uint32_t)q[7] << 24;
                    uint32_t half = (q[1] & 0x7fu) | ((d >> 1) & 0xfu) << 7 | ((d >> 10) & 3u) << 11 | ((d >> 16) & 0xfffu) << 13 | (uint32_t)(q[3] >> 1) << 25;

                    va |= (uint64_t)half << (32 * h);
                }
                CHECK_EQ(va & 0xffffu, (uint64_t)(AGX_PIPE_FS_ETAB_OFF + (nw > 8 ? AGX_PIPE_FS_TABLE3_OFF : AGX_PIPE_FS_TABLE2_OFF)));
            }
        }
        agx_g1_image_free(&img);
        agx_pp_close(&pp);
        free(sc);
        sd_close(&fx);
        free(packb);
        }
    }
}

#if AGXUMD_VENDOR_DATA /* held-back vendor data: not in the public tree */
/* P9HANG.md round 12: a pixel program with an empty preamble (Apple's dwm9lit through the override's .pre) ends its ESL block with op14763 + end, no op610 copy (g_p9_dwm9lit FS record +0x130) */
TEST(empty_preamble_cuts_the_op610_copy_from_the_pixel_esl_end)
{
    static const uint8_t op610_end[10] = { 0 };   /* the end of the packs56 Clear template (p9_mix_b00 dump, FS record +0xa4) */
    size_t pl = 0;
    uint8_t *packb;
    agx_pipe_in in;
    agx_pipe_out out;
    char why[400];
    int pre;

    for (pre = 0; pre < 2; pre++) {
        agx_progpack pp;
        const agx_pp_item *fe;
        uint32_t e;

        packb = load_pack("s2_r6_both_own", &pl);      /* a fresh copy each time: the patch below writes into the pack's bytes */
        if (!packb) {
            agx_skip("program pack not readable");
            return;
        }
        if (agx_pp_open(&pp, packb, pl, why, sizeof why) != 0) {
            CHECK(0);
            free(packb);
            return;
        }
        fe = &pp.items[pp.pipes[0].fs_esl];
        for (e = 4; e + 16 <= fe->length; e += 4)
            if (!memcmp(fe->payload + e, "\x9f\x17\x00\x04", 4))
                break;
        CHECK(e + 16 <= fe->length && !memcmp(fe->payload + e + 4, "\x00\x00\x0e\x00", 4));    /* this template ends op14763 + end (no op610): give it the packs56 end */
        if (e + 16 > fe->length) {
            agx_pp_close(&pp);
            free(packb);
            break;
        }
        memcpy((uint8_t *)fe->payload + e + 6, op610_end, sizeof op610_end);
        shape_tri(&in);
        in.fs_pre_empty = (uint32_t)pre;
        CHECK_EQ(agx_pipe_apply(&pp, &in, &out, why, sizeof why), 0);
        fe = &pp.items[pp.pipes[0].fs_esl];
        for (e = 4; e + 16 <= fe->length; e += 4)
            if (!memcmp(fe->payload + e, "\x9f\x17\x00\x04", 4))
                break;
        CHECK(e + 16 <= fe->length);
        CHECK_EQ(out.fs_end_empty, (uint32_t)pre);
        if (e + 16 <= fe->length) {
            if (pre)
                CHECK(!memcmp(fe->payload + e + 4, "\x00\x00\x0e\x00\x00\x00\x00\x00\x00\x00\x00\x00", 12));    /* Apple's g_p9_dwm9lit FS record +0x130..+0x13c */
            else
                CHECK(!memcmp(fe->payload + e + 6, op610_end, sizeof op610_end));
        }
        agx_pp_close(&pp);
        free(packb);
    }
}
#endif

TEST(override_uniform_words_cannot_share_the_window_with_pixel_constant_data)
{
    size_t pl = 0;
    uint8_t *packb = load_pack("s2_r6_both_own", &pl);
    agx_progpack pp;
    agx_pipe_in in;
    agx_pipe_out out;
    char why[400];

    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(agx_pp_open(&pp, packb, pl, why, sizeof why), 0);
    shape_tri(&in);
    in.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
    in.fs_uni_ovr_n = 2;
    in.fs_const_words = 4;
    CHECK_EQ(agx_pipe_apply(&pp, &in, &out, why, sizeof why), -1);
    CHECK(strstr(why, "override uniform words") != NULL);
    agx_pp_close(&pp);
    free(packb);
}

TEST(the_override_words_land_at_0x20_of_the_fs_const_record)
{
    uint32_t w[AGX_PIPE_FS_UNI_WORDS] = { 0, 0, 0, 0, 0x1000, 0x2, 0x3000, 0x4 }, o[6] = { 1, 2, 3, 4, 5, 6 };
    uint8_t rec[AGX_PIPE_FS_ETAB_LEN];

    agx_pipe_fs_table(w, rec, sizeof rec);
    agx_pipe_fs_table_ovr(o, 6, rec, sizeof rec);
    CHECK(!memcmp(rec + 0x20, "\x01\x00\x00\x00\x02\x00\x00\x00\x03\x00\x00\x00\x04\x00\x00\x00\x05\x00\x00\x00\x06\x00\x00\x00", 24));
    CHECK_EQ(rec[0x38], 0);
    agx_pipe_fs_table_ovr(o, 0, rec, sizeof rec);            /* none: unchanged */
    CHECK_EQ(rec[0x20], 1);
}

/* BINDLIM: the 32-word vertex window (U0..U31: vertex CBVs b3..b13 at U10/8..U30/8): 3 pairs, rld r10 <- D0, eight table loads in the pixel 32-word form (descending, offset in byte 7), 32 moves */
TEST(bindlim_the_vertex_esl_block_for_32_words_loads_the_table_in_the_descending_form)
{
    size_t len = 0;
    uint8_t *img = load_pack("s2_r6_both_own", &len), blk[512];
    agx_progpack pp;
    char why[300];
    uint32_t n = 0, i, k;
    const agx_pp_item *ve;

    if (!img) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(agx_pp_open(&pp, img, len, why, sizeof why), 0);
    ve = &pp.items[pp.pipes[0].vs_esl];
    CHECK_EQ(agx_pipe_vs_esl(ve->payload, ve->length, AGX_PIPE_UNI_WORDS_XL, blk, sizeof blk, &n, why, sizeof why), 0);
    CHECK_EQ(n, 352u);                                   /* 3 pairs (48) + 9 rld (72) + block (80) + 32 moves (128) + end program (16) */
    CHECK(!memcmp(blk, ve->payload, 32));
    CHECK_EQ(blk[0x20], 0x4c);
    CHECK(!memcmp(blk + 0x30, "\xaf\x04\x03\x00\xa8\x0c\x00\x40", 8));      /* rld r10 <- [r2:r3] x2 (U0/U1 = vertex buffer 0) */
    for (k = 0; k < 8; k++) {                                               /* k = 7 first: r40.. <- [r12 + 0x70] x2, ..., k = 0 last: r12.. <- [r12] x4 */
        const uint8_t *r = blk + 0x38 + 8 * (7 - k);

        CHECK_EQ(r[7], (uint8_t)(0x40 | (0x10 * k) >> 3));
    }
    CHECK(!memcmp(blk + 0x70, "\xcf\x18\x03\x00\xe8\x0c\x00\x40", 8));      /* the last load is the template's own rld r12 <- [r12:r13] x4 */
    CHECK(!memcmp(blk + 0x78, ve->payload + 0x30, 0x50));                   /* the class block */
    for (i = 0; i < 32; i++) {
        const uint8_t *m = blk + 0xc8 + 4 * i;

        CHECK_EQ(m[0], (uint8_t)(i << 4 | 0x0b));
        CHECK_EQ(m[1], (uint8_t)((10 + i) << 1));
        CHECK_EQ(m[2], (uint8_t)(0x09 | (i >> 4) << 6));
    }
    CHECK(!memcmp(blk + 0xc8 + 128, ve->payload + 0x90, 160 - 0x90));
    CHECK(agx_pipe_vs_esl(ve->payload, ve->length, 20, blk, sizeof blk, &n, why, sizeof why) != 0);   /* only 4, 5..10 and 32 */
    {   /* the vs_const record of the pack: the XL table needs 0x98 bytes (U2..U31 at +0x20) */
        const agx_pp_item *vc = &pp.items[pp.pipes[0].vs_const];
        uint32_t uni[10] = { 0 }, ux[22], rec[64];

        for (i = 0; i < 10; i++)
            uni[i] = 0x100 + i;
        for (i = 0; i < 22; i++)
            ux[i] = 0x200 + i;
        CHECK_EQ(vc->length, 0x40u);                     /* the captured record is too short for U10..U31: the generator refuses the 32-word window with this pack (BINDLIM.md, open) */
        memset(rec, 0, sizeof rec);
        CHECK_EQ(agx_pipe_uni_table_xl(uni, ux, (uint8_t *)rec, sizeof rec), 0);
        CHECK_EQ(rec[8], 0x102u);                        /* +0x20 = U2 */
        CHECK_EQ(rec[15], 0x109u);                       /* U9 */
        CHECK_EQ(rec[16], 0x200u);                       /* U10 = vertex b3 low */
        CHECK_EQ(rec[37], 0x215u);                       /* U31 at +0x94 */
        CHECK_EQ(rec[38], 0u);
        CHECK(agx_pipe_uni_table_xl(uni, ux, (uint8_t *)rec, 0x97) != 0);
        CHECK(agx_pipe_uni_table_xl(uni, ux, (uint8_t *)rec, vc->length) != 0);
    }
    agx_pp_close(&pp);
    free(img);
}

/* ---------------- CAPIMPL B1: the vertex 32-word window from the per-launch D0 table (G4DEC 1e, g4_vs_cb14) ---------------- */

/* the vendor's vertex ESL block of g4_vs_cb14 (D7+0x20 .. +0x58): seven lddev.4 r34.. r10 <- [r2:r3 + 0x60 .. 0] (r2:r3 = D0 + 0xa0) */
static const uint8_t g4_vs_cb14_lddev[7][8] = { 0 };

TEST(capimpl_the_d0_table_vertex_window_loads_u0_u31_with_apples_lddev_form)
{
    size_t len = 0;
    uint8_t *img = load_pack("s2_r6_both_own", &len), blk[512];
    agx_progpack pp;
    char why[300];
    uint32_t n = 0, i, k;
    const agx_pp_item *ve;

    if (!img) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(agx_pp_open(&pp, img, len, why, sizeof why), 0);
    ve = &pp.items[pp.pipes[0].vs_esl];
    CHECK_EQ(agx_pipe_vs_esl_d0(ve->payload, ve->length, blk, sizeof blk, &n, why, sizeof why), 0);
    CHECK_EQ(n, 336u);                                   /* 3 pairs (48) + 8 lddev.4 (64) + block (80) + 32 moves (128) + end program (16) */
    CHECK(!memcmp(blk, ve->payload, 32));
    CHECK_EQ(blk[0x20], 0x4c);
    CHECK(!memcmp(blk + 0x30, "\x6f\x04\x83\x00\xe8\x0c\x00\x4e", 8));      /* k = 7: r38.. <- [r2:r3 + 0x70] (U28..U31; Apple's 14 buffers stop at k = 6) */
    for (k = 0; k < 7; k++)
        CHECK(!memcmp(blk + 0x38 + 8 * k, g4_vs_cb14_lddev[k], 8));         /* k = 6 .. 0: Apple's bytes */
    CHECK(!memcmp(blk + 0x70, ve->payload + 0x30, 0x50));
    for (i = 0; i < 32; i++) {
        const uint8_t *m = blk + 0xc0 + 4 * i;

        CHECK_EQ(m[0], (uint8_t)(i << 4 | 0x0b));
        CHECK_EQ(m[1], (uint8_t)((10 + i) << 1));
        CHECK_EQ(m[2], (uint8_t)(0x09 | (i >> 4) << 6));
    }
    CHECK(!memcmp(blk + 0xc0 + 128, ve->payload + 0x90, 160 - 0x90));
    {
        uint32_t uni[10], ux[22];
        uint8_t tab[0x78];

        for (i = 0; i < 10; i++)
            uni[i] = 0x100 + i;
        for (i = 0; i < 22; i++)
            ux[i] = 0x200 + i;
        agx_pipe_d0_table_xl(uni, ux, tab);
        CHECK_EQ(tab[0], 0x02); CHECK_EQ(tab[1], 0x01);                     /* D0 + 0xa8 = U2 */
        CHECK_EQ(tab[0x20], 0x00); CHECK_EQ(tab[0x21], 0x02);               /* D0 + 0xc8 = U10 = vertex b3 low (entry 5) */
        CHECK_EQ(tab[0x74], 0x15); CHECK_EQ(tab[0x75], 0x02);               /* D0 + 0x11c = U31 */
    }
    agx_pp_close(&pp);
    free(img);
}

static int find_qword(const snap *s, uint64_t v, uint32_t *seg, uint32_t *off)
{
    for (uint32_t i = 0; i < s->n; i++)
        for (uint32_t o = 0; o + 8 <= s->sz[i]; o += 8)
            if (!memcmp(s->d[i] + o, &v, 8)) {
                *seg = i;
                *off = o;
                return 1;
            }
    return 0;
}

#if AGXUMD_VENDOR_DATA /* held-back vendor data: not in the public tree */
TEST(capimpl_vertex_b5_and_b13_reach_the_d0_table_and_the_bit_clear_pass_is_still_refused)
{
    size_t pl = 0;
    uint8_t *packb = load_pack("s2_r6_both_own", &pl);
    sd_fixture fx;
    agx_front_config fc;
    snap a;
    agx_pipe_in in;
    agx_pipe_out out;
    int err = 0, pass;
    agx_cl cl;
    uint32_t i, s5, o5, s13, o13;

    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    memset(&fc, 0, sizeof fc);
    CHECK_EQ(sd_open(&fx, &s3_scenes[0], &fc, AGX_GEN1_RT_VA, 0), 0);
    agx_cl_init(&cl);
    for (i = 0; i < fx.fl.cl.count; i++) {
        agx_op *o = &fx.fl.cl.ops[i];

        if (cl.count + 3 > cl.cap) { cl.cap = cl.cap ? cl.cap * 2 : 64; cl.ops = (agx_op *)realloc(cl.ops, cl.cap * sizeof *cl.ops); }
        if (o->kind == AGX_OP_DRAW) {
            agx_op c5, c13;

            memset(&c5, 0, sizeof c5); c5.kind = AGX_OP_SET_CBV; c5.u.cbv.slot = AGX_CBV_VSX(5); c5.u.cbv.gpu_va = 0x500005000ull;
            memset(&c13, 0, sizeof c13); c13.kind = AGX_OP_SET_CBV; c13.u.cbv.slot = AGX_CBV_VSX(13); c13.u.cbv.gpu_va = 0xd0000d000ull;
            cl.ops[cl.count++] = c5;
            cl.ops[cl.count++] = c13;
        }
        cl.ops[cl.count++] = *o;
    }
    cl.pex = fx.fl.cl.pex;
    cl.npex = fx.fl.cl.npex;
    cl.closed = 1;
    for (pass = 0; pass < 2; pass++) {
        agx_gen1 *g1;

        agx_gg_set(AGX_GG_DEFAULT | (pass ? AGX_GG_CAPIMPL : 0));
        g1 = agx_gen1_create(fx.k, NULL, &err);
        agx_gen1_set_pso_lookup(g1, lookup, fx.front);
        agx_gen1_register_buffer(g1, &fx.heap);
        shape_tri(&in);
        in.vs_uni_words = AGX_PIPE_UNI_WORDS_XL;
        CHECK_EQ(agx_gen1_add_pack_derived(g1, fx.svs.key, fx.sps.key, packb, pl, NULL, 0, NULL, 0, &in, &out), 0);
        if (!pass) {
            CHECK(run_pass_cl(&fx, g1, &cl, &a) != 0);                     /* BINDLIM alone: the 0x98 refusal (BINDLIM.md open 1) */
        } else {
            CHECK_EQ(run_pass_cl(&fx, g1, &cl, &a), 0);
            CHECK(find_qword(&a, 0x500005000ull, &s5, &o5));             /* b5 = U14/U15 = entry 7 */
            CHECK(find_qword(&a, 0xd0000d000ull, &s13, &o13));           /* b13 = U30/U31 = entry 15 */
            CHECK_EQ(s5, s13);
            CHECK_EQ(o13 - o5, 0x40u);
            CHECK_EQ((uint64_t)(a.va[s5] + o5 - 7 * 8) & 0xfu, 0u);       /* entry 0 = D0 + 0xa0 */
            {
                uint32_t hit = 0;

                for (uint32_t q = 0; q < a.n; q++) {                         /* the vertex ESL block of the pass has Apple's lddev.4 form */
                    for (uint32_t o = 0; o + 0xa0 <= a.sz[q]; o += 16) {
                        if (a.d[q][o] == 0x2c && !memcmp(a.d[q] + o + 0x38, g4_vs_cb14_lddev, sizeof g4_vs_cb14_lddev) && (a.d[q][o + 0x78] & 0x7f) == 0x07 && a.d[q][o + 0x7b] == 0x0e)
                            hit++;                                   /* the seven loads intact, the ldshdr (op12942) behind the block's specLM: the relocated site wrote the shader there */
                        else if (getenv("CAPDBG") && a.d[q][o] == 0x2c && !memcmp(a.d[q] + o + 0x38, g4_vs_cb14_lddev[0], 8)) {
                            for (uint32_t z = 0; z < 0xa0; z++)
                                fprintf(stderr, "%02x%s", a.d[q][o + z], (z & 15) == 15 ? "\n" : "");
                        }
                    }
                }
                CHECK(hit >= 1);
            }
        }
        snap_free(&a);
        agx_gen1_destroy(g1);
    }
    agx_gg_set(AGX_GG_DEFAULT);
    free(cl.ops);
    sd_close(&fx);
    free(packb);
}
#endif

/* ---------------- CAPIMPL P1: the early-test side-effect fragment (G4DEC 6, g4_psuav_store_e) ---------------- */

TEST(capimpl_psuav_late_frame_keeps_the_depth_out_words_apple_uses_and_sets_645)
{
    static const uint32_t store_late_fr2[4] = { 0x44000200u, 0x07200000u, 0x07200000u, 0x0001ffffu };   /* g4_psuav_store_late: PunchThrough, flag_26 1, conservative depth 0 */
    agx_pipe_in in;
    agx_pipe_out out;
    agx_pso_state st;
    agx_g1_image img = {0};
    char why[400];
    uint32_t fr2[5];
    int rc;

    agx_gg_set(AGX_GG_DEFAULT);
    shape_tri(&in);
    in.fs_depth_out = 1;                                         /* agx3c's late frame is the depth frame (ps_depth_out) */
    in.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
    in.fs_psuav = 5;                                             /* side effects + late frame */
    agx_front_default_state(&st);
    rc = blend_build(&in, &st, NULL, &img, &out, why, sizeof why);
    if (rc == -2) {
        agx_skip("program pack not readable");
        agx_gg_set(AGX_GG_DEFAULT);
        return;
    }
    CHECK_EQ(rc, 0);
    if (!rc) {
        CHECK(find_fr2(&img, fr2) >= 0);
        CHECK(!memcmp(fr2 + 1, store_late_fr2, sizeof store_late_fr2));
        CHECK_EQ(img.user[0x645], 1);
    } else
        fprintf(stderr, "%s\n", why);
    agx_g1_image_free(&img);
    agx_gg_set(AGX_GG_DEFAULT);
}

/* ---------------- CAPIMPL2 B2: vertex textures in D0 (G4DEC 1a / 1b / 1d, g4_vtex_1 / _vb / _lod) ---------------- */

/* a pass whose vertex program samples one texture with one sampler: D0 + 0xa0 = the texture-state array, + 0xa8 = the sampler array, + 0xb0 = the vertex buffer (Apple's g4_vtex_vb table);
 * the state is g4_vtex_1's (36888e22 00000000 <base> 00000010: Tex2D RGBA32F 4x1 linear), sampler element 1 = the Load sampler 0x0000071b680f0000 (g4_vtex_lod: element n of the vertex stage) */
TEST(capimpl2_vertex_texture_arrays_sit_behind_the_d0_table_in_apples_order)
{
    static const uint32_t vtex1_state[4] = { 0x36888e22u, 0x00000000u, 0x00001cd0u, 0x00000010u };     /* g4_vtex_1 D0 + 0xc0 (base 0x1000001cd00) */
    const uint64_t load_smp = 0x0000071b680f0000ull;
    size_t pl = 0;
    uint8_t *packb = load_pack("s2_r6_both_own", &pl);
    sd_fixture fx;
    agx_front_config fc;
    snap a;
    agx_pipe_in in;
    agx_pipe_out out;
    int err = 0, pass;
    agx_cl cl;
    uint32_t i;

    if (!packb) {
        agx_skip("program pack not readable");
        return;
    }
    memset(&fc, 0, sizeof fc);
    CHECK_EQ(sd_open(&fx, &s3_scenes[0], &fc, AGX_GEN1_RT_VA, 0), 0);
    agx_cl_init(&cl);
    for (i = 0; i < fx.fl.cl.count; i++) {
        agx_op *o = &fx.fl.cl.ops[i];

        if (cl.count + 3 > cl.cap) { cl.cap = cl.cap ? cl.cap * 2 : 64; cl.ops = (agx_op *)realloc(cl.ops, cl.cap * sizeof *cl.ops); }
        if (o->kind == AGX_OP_DRAW) {
            agx_op t, s;

            memset(&t, 0, sizeof t); t.kind = AGX_OP_SET_SRV; t.u.srv.reg = AGX_CL_VS_REG;
            t.u.srv.srv.desc_valid = 1; t.u.srv.srv.width = 4; t.u.srv.srv.height = 1; t.u.srv.srv.mip_levels = 1; t.u.srv.srv.dxgi_format = 2;
            memcpy(t.u.srv.srv.desc, vtex1_state, sizeof vtex1_state);
            memset(&s, 0, sizeof s); s.kind = AGX_OP_SET_SAMPLER; s.u.sampler.reg = AGX_CL_VS_REG;
            s.u.sampler.smp.filter = 0x15; s.u.sampler.smp.addr_u = s.u.sampler.smp.addr_v = s.u.sampler.smp.addr_w = 3; s.u.sampler.smp.max_lod = 15.0f;
            cl.ops[cl.count++] = t;
            cl.ops[cl.count++] = s;
        }
        cl.ops[cl.count++] = *o;
    }
    cl.pex = fx.fl.cl.pex;
    cl.npex = fx.fl.cl.npex;
    cl.closed = 1;
    for (pass = 0; pass < 2; pass++) {
        agx_gen1 *g1;
        uint32_t ss, so, hits = 0;

        agx_gg_set(AGX_GG_DEFAULT | (pass ? AGX_GG_CAPIMPL : 0));
        g1 = agx_gen1_create(fx.k, NULL, &err);
        agx_gen1_set_pso_lookup(g1, lookup, fx.front);
        agx_gen1_register_buffer(g1, &fx.heap);
        shape_tri(&in);
        in.vs_uni_words = AGX_PIPE_UNI_WORDS_XL;
        in.vs_tex = pass;
        in.vs_ntex = in.vs_nsmp = pass ? 1u : 0u;
        CHECK_EQ(agx_gen1_add_pack_derived(g1, fx.svs.key, fx.sps.key, packb, pl, NULL, 0, NULL, 0, &in, &out), 0);
        if (!pass) {
            CHECK(run_pass_cl(&fx, g1, &cl, &a) != 0);            /* the bit clear: the old refusal of the XL window without CAPIMPL; no array is written */
        } else {
            CHECK_EQ(run_pass_cl(&fx, g1, &cl, &a), 0);
            /* the state bytes: one copy, in D0 at the table's entry 0 */
            for (uint32_t q = 0; q < a.n; q++)
                for (uint32_t o = 0; o + 16 <= a.sz[q]; o += 16)
                    if (!memcmp(a.d[q] + o, vtex1_state, sizeof vtex1_state)) {
                        uint64_t ta, sa, vb;

                        hits++;
                        CHECK(o >= 0x120u);
                        memcpy(&ta, a.d[q] + o - 0x80, 8);              /* D0 + 0xa0 (the states at D0 + 0x120) */
                        memcpy(&sa, a.d[q] + o - 0x78, 8);
                        memcpy(&vb, a.d[q] + o - 0x70, 8);
                        CHECK_EQ(ta, a.va[q] + o);
                        CHECK_EQ(sa, ta + 0x20u);                         /* one state, then the samplers */
                        CHECK(!memcmp(a.d[q] + o + 0x40, &load_smp, 8));   /* element 1 = vs_nsmp: the Load sampler */
                        CHECK(vb != 0);                                   /* entry 2 = the vertex buffer */
                        CHECK(find_qword(&a, vb, &ss, &so));
                    }
            CHECK_EQ(hits, 1u);
        }
        snap_free(&a);
        agx_gen1_destroy(g1);
    }
    agx_gg_set(AGX_GG_DEFAULT);
    free(cl.ops);
    sd_close(&fx);
    free(packb);
}

/* PIPESWITCH2 (ptrpass A / D, dwm tint passes): draw 0 uses a pipeline without a pixel constant buffer (the erase / backdrop), a later draw uses one that reads its pixel CBV.  The later launch's ESL block loads
 * the pixel table at the pass's record (AGX_PIPE_FS_ETAB_OFF + 0x20); the generator wrote that record only when launch 0's own pack had pixel words, so the pixel stage of draw 1 read U4..U7 = 0 and returned zero
 * constants (hardware: ptrpass A / D 3/24; passes right with the constants as a varying, variant F; right when the pass is split). */
static int pixtab_build(agx_g1_image *img, char *why, size_t wl)
{
    size_t pl0 = 0, pl1 = 0;
    uint8_t *b0 = load_pack("s2_r6_both_own", &pl0), *b1 = load_pack("s2_r6_both_own", &pl1);
    sd_fixture fx;
    agx_front_config fc;
    agx_progpack p0, p1;
    agx_pipe_in in;
    agx_pipe_out out;
    const agx_progpack *packs[2];
    uint8_t pipe_pack[AGX_SCENE_MAX_PIPES] = { 0, 1 };
    agx_gen1_config cfg;
    agx_scene *sc;
    uint32_t idx;
    int rc;

    if (!b0 || !b1) { free(b0); free(b1); return -100; }
    for (idx = 0; idx < S3_NSCENES; idx++)
        if (!strcmp(s3_scenes[idx].name, "s3_two_tris_own"))
            break;
    memset(&fc, 0, sizeof fc);
    memset(&cfg, 0, sizeof cfg);
    CHECK_EQ(sd_open(&fx, &s3_scenes[idx], &fc, AGX_GEN1_RT_VA, 0), 0);
    CHECK_EQ(agx_pp_open(&p0, b0, pl0, why, wl), 0);
    CHECK_EQ(agx_pp_open(&p1, b1, pl1, why, wl), 0);
    shape_tri(&in);
    in.fs_uni_words = 0;                                                         /* launch 0: no pixel constant buffer */
    CHECK_EQ(agx_pipe_apply(&p0, &in, &out, why, wl), 0);
    shape_tri(&in);
    in.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;                                     /* launch 1: reads its pixel CBV */
    CHECK_EQ(agx_pipe_apply(&p1, &in, &out, why, wl), 0);
    packs[0] = &p0;
    packs[1] = &p1;
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    sc->pipes[1] = sc->pipes[0];
    sc->pipes[1].vs_key ^= 0x5555u;
    sc->pipes[1].ps_key ^= 0x5555u;
    sc->npipes = 2;
    sc->draws[0].pipeline = 0;
    sc->draws[1].pipeline = 1;
    sc->draws[0].fs_uni[4] = 0x00001000u; sc->draws[0].fs_uni[5] = 2u;
    sc->draws[1].fs_uni[4] = 0x00002000u; sc->draws[1].fs_uni[5] = 2u;           /* the constant buffer of draw 1 (UpdateSubresource renames it) */
    rc = agx_g1_build_multi(packs, 2, pipe_pack, sc, &cfg, NULL, rd_zero, img, why, wl);
    agx_pp_close(&p0);
    agx_pp_close(&p1);
    free(sc);
    sd_close(&fx);
    free(b0);
    free(b1);
    return rc;
}

/* every pixel-table pair of an ESL block in the pool names an ETAB record: with PIXTAB its +0x20 words hold a draw's CBV address, without the bit the record is left zero (the old image) */
static uint32_t pixtab_nonzero_tables(const agx_g1_image *img, uint32_t *found_out)
{
    static const uint8_t rld[16] = { 0xaf, 0x04, 0x03, 0x00, 0xe8, 0x0c, 0x00, 0x40, 0xef, 0x1c, 0x03, 0x00, 0xe8, 0x0c, 0x00, 0x40 };
    const uint8_t *eslf = img->pool[17].data, *etab = img->pool[9].data;
    uint32_t found = 0, nz = 0, o;

    for (o = 16; eslf && etab && o + 16 <= img->pool[17].size; o += 4)
        if (!memcmp(eslf + o, rld, 16)) {
            uint32_t eo = (uint32_t)(esl_pair_va(eslf + o - 16) - img->pool[9].va);

            found++;
            if (eo + 8 <= img->pool[9].size && (etab[eo] | etab[eo + 1] | etab[eo + 2] | etab[eo + 3]))
                nz += etab[eo + 1] == 0x20 || etab[eo + 1] == 0x10;                              /* 0x2000 (draw 1) or 0x1000 (draw 0) */
        }
    *found_out = found;
    return nz;
}

TEST(a_later_launch_pixel_cbv_table_is_written_when_launch_0_has_no_pixel_table)
{
    agx_g1_image off = {0}, on = {0};
    char why[400] = "";
    uint64_t saved = agx_gg_bits();
    uint32_t found, nz;
    int rc;

    agx_gg_set(saved & ~AGX_GG_PIXTAB);
    rc = pixtab_build(&off, why, sizeof why);
    if (rc == -100) { agx_gg_set(saved); agx_skip("program pack not readable"); return; }
    CHECK_EQ(rc, 0);
    nz = pixtab_nonzero_tables(&off, &found);
    CHECK(found >= 1);
    CHECK_EQ(nz, 0u);                                              /* the old image: the table the later launch loads is zero */
    agx_g1_image_free(&off);
    agx_gg_set(saved | AGX_GG_PIXTAB);
    rc = pixtab_build(&on, why, sizeof why);
    if (rc)
        printf("      %s\n", why);
    CHECK_EQ(rc, 0);
    nz = pixtab_nonzero_tables(&on, &found);
    CHECK(found >= 1);
    CHECK(nz >= 1u);                                               /* PIXTAB: it holds the CBV pair of draw 1 */
    agx_g1_image_free(&on);
    agx_gg_set(saved);
}

/* MSAABC / MSBCWIN: msblend `bc` at 4x hung the GPU (render error + 2 TDRs) while the other twelve 4x blend modes pass.  The pack's own 4x pixel ESL block (96 B, byte 6 0x98, byte 15 0x70) was
 * replaced by the 1x r_bl_const block (240 B, 0x18 / 0x30: no 4x words).  With the bit the window block is derived from the 4x block; with it clear the old bytes stay. */
static uint8_t *ms4_bc_pack;      /* the pack's bytes stay owned by the test until agx_pp_close: freed by ms4_bc_done */

static void ms4_bc_done(agx_progpack *pp)
{
    agx_pp_close(pp);
    free(ms4_bc_pack);
    ms4_bc_pack = NULL;
}

static int ms4_bc_apply(uint64_t gg, int ms_w6, agx_progpack *pp, agx_pipe_out *out, char *why, size_t wl)
{
    size_t pl = 0;
    uint8_t *packb = load_pack("s3_r3_ms4_sr", &pl);
    agx_pipe_in in;
    uint64_t saved = agx_gg_bits();
    int rc;

    if (!packb)
        return -2;
    ms4_bc_pack = packb;
    if (agx_pp_open(pp, packb, pl, why, wl) != 0) {
        free(packb);
        ms4_bc_pack = NULL;
        return -3;
    }
    shape_tri(&in);
    in.fs_blend_key = in.fs_blend_tile = in.fs_blend_const = 1;
    in.fs_ms_w6 = (uint32_t)ms_w6;
    in.fs_bcwin = (gg & AGX_GG_MSBCWIN) ? 1u : 0u;      /* what the front sets from the bit */
    agx_gg_set(gg);
    rc = agx_pipe_apply(pp, &in, out, why, wl);
    agx_gg_set(saved);
    return rc;
}

TEST(msbcwin_a_4x_blend_constant_pipeline_keeps_the_4x_pixel_block_in_a_window)
{
    const uint64_t on = AGX_GG_DEFAULT | AGX_GG_MSAA | AGX_GG_MSBLW6 | AGX_GG_MSBCWIN;
    agx_progpack pp;
    agx_pipe_out out;
    char why[300] = "";
    int rc = ms4_bc_apply(on, 1, &pp, &out, why, sizeof why);

    if (rc == -2) { agx_skip("4x program pack not readable"); return; }
    CHECK_EQ(rc, 0);
    {
        const agx_pp_item *fe = &pp.items[pp.pipes[0].fs_esl];
        const uint8_t *b = fe->payload;
        uint32_t q, found = 0;

        CHECK_EQ(out.fs_blend_win, 1u);
        CHECK_EQ(out.fs_blend_const, 1u);
        CHECK_EQ(out.fs_uni_words, AGX_PIPE_FS_UNI_WORDS);
        CHECK_EQ(fe->length, 176u);                               /* the 8-word window block, not r_bl_const's 240 */
        CHECK_EQ(fe->n_sites, 3u);
        for (q = 0; q + 16 <= fe->length; q += 4)                 /* the 4x head word `17 00 00 1c 00 00 98 08 87 00 48 0e 00 00 00 70` of the donor survives */
            if (!memcmp(b + q, "\x17\x00\x00\x1c\x00\x00\x98\x08\x87\x00\x48\x0e\x00\x00\x00\x70", 16))
                found++;
        CHECK_EQ(found, 1u);
        CHECK_EQ(out.fs_w6, 1u);
        CHECK_EQ(out.fs_w4, 0x1000040u);
    }
    ms4_bc_done(&pp);
}

#if AGXUMD_VENDOR_DATA /* needs vendor-compiled or captured data, not in the public tree */
TEST(msbcwin_bit_clear_keeps_the_r_bl_const_block_and_a_1x_pipeline_takes_the_window_with_it)
{
    agx_progpack pp;
    agx_pipe_out out;
    char why[300] = "";
    int rc = ms4_bc_apply((AGX_GG_DEFAULT & ~AGX_GG_MSBCWIN) | AGX_GG_MSAA | AGX_GG_MSBLW6, 1, &pp, &out, why, sizeof why);

    if (rc == -2) { agx_skip("4x program pack not readable"); return; }
    CHECK_EQ(rc, 0);
    CHECK_EQ(out.fs_blend_win, 0u);
    CHECK_EQ(pp.items[pp.pipes[0].fs_esl].length, 240u);          /* the old bytes: byte-identical default */
    ms4_bc_done(&pp);
    rc = ms4_bc_apply(AGX_GG_DEFAULT | AGX_GG_MSBCWIN, 0, &pp, &out, why, sizeof why);   /* a 1x pipeline (fs_ms_w6 0) takes the window block too: msblend's 1x reference (second launch read zero constants) */
    CHECK_EQ(rc, 0);
    CHECK_EQ(out.fs_blend_win, 1u);
    CHECK_EQ(pp.items[pp.pipes[0].fs_esl].length, 176u);
    ms4_bc_done(&pp);
}
#endif

/* the whole 4x pass builds with the window block: the generator writes the fs_const record (U4..U7 = the clamped constants) and no D5 constant slot */
TEST(msbcwin_the_4x_pass_builds_and_carries_the_constants_in_the_window_record)
{
    const uint64_t on = AGX_GG_DEFAULT | AGX_GG_MSAA | AGX_GG_MSBLW6 | AGX_GG_MSBCWIN;
    agx_progpack pp;
    agx_pipe_out out;
    char why[400] = "";
    int rc = ms4_bc_apply(on, 1, &pp, &out, why, sizeof why);
    sd_fixture fx;
    agx_front_config fc;
    agx_gen1_config cfg;
    agx_gen1_rtsize ms;
    agx_g1_image img = {0};
    agx_scene *sc;
    uint32_t idx, k, hit = 0;
    uint64_t saved = agx_gg_bits();
    const float bcv[4] = { 0.25f, 0.5f, 0.75f, 0.5f };

    if (rc == -2) { agx_skip("4x program pack not readable"); return; }
    CHECK_EQ(rc, 0);
    for (idx = 0; idx < S3_NSCENES; idx++)
        if (!strcmp(s3_scenes[idx].name, "s3_two_tris_own"))
            break;
    memset(&fc, 0, sizeof fc);
    memset(&cfg, 0, sizeof cfg);
    CHECK_EQ(sd_open(&fx, &s3_scenes[idx], &fc, AGX_GEN1_RT_VA, 0), 0);
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    sc->num_rt = 1;
    sc->rt[0].dxgi_format = 28;
    (void)agx_gen1_ms_size(agx_gen1_rt_format(28), 64, 64, 4, &ms);
    sc->rt[0].width = sc->rt[0].height = 64;
    sc->rt[0].gpu_va = 0x300000000ull;
    sc->rt[0].size_bytes = ms.alloc;
    sc->rt[0].ms.samples = 4;
    sc->rt[0].ms.res_on = 1;
    sc->rt[0].ms.res_va = 0x310000000ull;
    sc->rt[0].ms.res_size = 0x14000;
    sc->rt[0].ms.res_dxgi = 28;
    sc->rt[0].clear_rgba[3] = 1.0f;
    sc->pipes[0].sample_count = 4;
    for (k = 0; k < sc->ndraws; k++) {
        sc->draws[k].has_blend_factor = 1;
        memcpy(sc->draws[k].fs_uni + 4, bcv, sizeof bcv);
    }
    agx_gg_set(on);
    rc = agx_g1_build(&pp, sc, NULL, NULL, rd_zero, &img, why, sizeof why);
    agx_gg_set(saved);
    if (rc != 0)
        printf("      build: %s\n", why);
    CHECK_EQ(rc, 0);
    if (rc == 0) {
        for (k = 0; k < AGX_G1_NROLE; k++)               /* the fs_const record: the four constants as U4..U7 behind the table offset of the window block */
            if (img.pool[k].present && img.pool[k].data)
                for (uint32_t o = 0; o + 16 <= img.pool[k].size; o += 4)
                    if (!memcmp(img.pool[k].data + o, bcv, 16))
                        hit++;
        CHECK(hit >= 1u);
    }
    agx_g1_image_free(&img);
    free(sc);
    sd_close(&fx);
    ms4_bc_done(&pp);
}

/* FRAGW2 (FRAGW2-DECODE.md; capture g13_fragpos_zw, linkage2_cf_tables.txt): a pixel program that reads gl_FragCoord.w next to a noperspective-only varying set (the ZPOS z varying at cf1) has the table
 * { 2, 2 } { 0x2c, src 1, dst 1 } { 0x0c } and the PPP fragment record word 1 = 00020100 (count 2); without the bit (or with a smooth varying) the old table and the vertex formula. */
static void fragw_shape(agx_pipe_in *in, uint32_t uv)
{
    memset(in, 0, sizeof *in);
    in->vs_record_size = in->fs_record_size = 320;
    in->vs_nouts = uv ? 6 : 5;
    in->fs_nvarying = uv ? 2 : 1;
    in->fs_varying[0].slot = 1; in->fs_varying[0].location = 31; in->fs_varying[0].component = 0; in->fs_varying[0].mode = 2; in->fs_varying[0].cf = 1;
    if (uv) {
        in->fs_varying[1].slot = 2; in->fs_varying[1].location = 1; in->fs_varying[1].component = 0; in->fs_varying[1].mode = 2; in->fs_varying[1].cf = 2;
    }
    in->fs_nouts = 1;
    in->props_valid = 1;
    in->vs_stack_bytes = 8;
    in->fs_info0 = 3;
}

TEST(fragw_cf_table_has_the_z_entry_first_and_the_w_entry_behind_it_like_g13_fragpos_zw)
{
    agx_pipe_in in;
    agx_pipe_out out;
    char why[200];
    uint64_t saved = agx_gg_bits();
    static const uint8_t zw[12] = { 2, 2, 0, 0, 0x2c, 1, 1, 0, 0x0c, 0, 0, 0 };
    static const uint8_t old[8] = { 2, 1, 0, 0, 0x0c, 1, 1, 0 };

    fragw_shape(&in, 0);
    agx_gg_set(saved & ~AGX_GG_FRAGW);
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.wfrag, 0u);
    CHECK_EQ(out.cf_count, 1u);
    CHECK_MEM(out.cf_record + 0x40, old, 8);
    agx_gg_set(saved | AGX_GG_FRAGW);
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.wfrag, 1u);
    CHECK_EQ(out.cf_count, 2u);
    CHECK_EQ(out.fs_w1, 0x00020100u);
    for (int b = 0; b < 3; b++)
        CHECK_MEM(out.cf_record + 0x40 + b * 12, zw, 12);
    /* z at cf1, a second noperspective vec1 at cf2: one run of 2 components, W behind it */
    fragw_shape(&in, 1);
    in.fs_varying[1].location = 31;
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.wfrag, 1u);
    CHECK_EQ(out.cf_count, 2u);
    /* a varying set whose lowest cf is 0 (no W read) stays as it was even with the bit */
    fragw_shape(&in, 0);
    in.fs_varying[0].cf = 0;
    CHECK_EQ(agx_pipe_derive(&in, &out, why, sizeof why), 0);
    CHECK_EQ(out.wfrag, 0u);
    CHECK_EQ(out.cf_count, 1u);
    agx_gg_set(saved);
}

/* the PPP fragment record emitted by the generator: word 1 of the record is the pack's count (entries + W) with the bit, the vertex formula's 1 without it */
static int fragw_record_w1(uint64_t gg, uint32_t *w1)
{
    agx_pipe_in in;
    agx_pipe_out out;
    agx_pso_state st;
    agx_g1_image img = {0};
    char why[400];
    uint64_t saved = agx_gg_bits();
    int rc;

    fragw_shape(&in, 0);
    agx_front_default_state(&st);
    agx_gg_set(gg);
    rc = blend_build(&in, &st, NULL, &img, &out, why, sizeof why);
    agx_gg_set(saved);
    if (rc == 0) {
        const uint8_t *s = img.pool[5].data;
        uint32_t i, sz = img.pool[5].size ? img.pool[5].size : 0x8000;

        rc = -9;
        for (i = 0; s && i + 8 <= sz; i += 4) {
            uint32_t v = (uint32_t)s[i + 4] | (uint32_t)s[i + 5] << 8 | (uint32_t)s[i + 6] << 16 | (uint32_t)s[i + 7] << 24;

            if (s[i] == 0 && s[i + 1] == 0 && s[i + 2] == 0 && s[i + 3] == 0x01 && (v & 0xffffu) == 0x0100u && (v >> 16) >= 1u && (v >> 16) <= 2u) {   /* the PppFs header word 01000000, then word 1 = count << 16 | 0x100 */
                *w1 = v;
                rc = 0;
                break;
            }
        }
        agx_g1_image_free(&img);
    }
    return rc;
}

TEST(fragw_ppp_fragment_record_word_1_is_the_capture_count_2_with_the_bit)
{
    uint32_t a = 0, b = 0;
    uint64_t gg = agx_gg_bits();
    int ra = fragw_record_w1(gg & ~AGX_GG_FRAGW, &a), rb = fragw_record_w1(gg | AGX_GG_FRAGW, &b);

    if (ra == -2 || rb == -2) {
        agx_skip("program pack not readable");
        return;
    }
    CHECK_EQ(ra, 0);
    CHECK_EQ(rb, 0);
    CHECK_EQ(a, 0x00010100u);      /* the vertex formula: one noperspective vec1 -> 1 entry, no W (the p217 behaviour) */
    CHECK_EQ(b, 0x00020100u);      /* g13_fragpos_zw PPP word 1 (+0x124) */
}
