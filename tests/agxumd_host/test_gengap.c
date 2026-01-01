// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GENGAP (GENGAP.md): generator forms synthesised from captured parts, behind AGX_GG_GENGAP (1 << 34).
 * Item 1: the depth + Load class (10): the colour Load template (s2_r6_both_own_load, class 8) registered as class 10 builds colour Load + depth Load / Clear passes of the s3 depth rung.
 * The reference is the capture g3_rgba8_l_d32_ls (colour Load / Store + D32 Load / Store, macOS 27.3, 2026-11-27 trip): its user block (the d002 overlay of d000, G3DEC section 0) is
 * data/gengap_l_d32_ls_ub.h; the words that name a placement (VAs, the pass id, the scene's extent / viewport words) are the only ones allowed to differ.
 * The packs are read at run time from AGXUMD_BATCH_DIR (default ./scratch/agxgen/s3) and AGXUMD_LOAD_BATCH_DIR (default ./scratch/agx-int2-build/batch); every test SKIPs visibly without them. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_gg.h"
#include "scene_drive.h"
#include "agxumd_gen1.h"
#include "agx_render_replay.h"
#include "agxumd_kmt_fake.h"
#include "gen/agx3_user_pack.h"
#include "data/gengap_l_d32_ls_ub.h"
#include "data/g4a_ub.h"

#define BATCH_DEFAULT "./scratch/agxgen/s3"
#define LOAD_DEFAULT "./scratch/agx-int2-build/batch"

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

static const char *envdir(const char *name, const char *dflt)
{
    const char *v = getenv(name);

    return v && *v ? v : dflt;
}

static const agx_scene_pipeline *lookup(void *u, uint32_t id) { return agx_front_pso_find((const agx_front *)u, id); }

typedef struct gb {
    int rc, gst;
    char why[600];
    uint32_t w[AGX3_USER_BLOCK_LENGTH / 4];
    struct agx3_user_block ub;
} gb;

enum { P_DEPTH, P_LOAD, P_TEX };

/* G4A: a depth-state override the builds take when g4_dov_on (format, depth / stencil states, stencil clear); no_clear stays build()'s zload */
static sd_depth_override g4_dov;
static int g4_dov_on;

/* one build of the s3 depth rung (two triangles, LESS, write): pack P_DEPTH (s3_depth_a_own, class 2) or P_LOAD (the Load template, registered under class cls; -1 = its own class 8),
 * colour Load (cload), depth Load (zload), depth target at depth_va (0 = none).  -1 = packs absent */
static int build(gb *o, uint64_t bits, int pk, int cls, int cload, int zload, uint64_t depth_va)
{
    char path[1024];
    sd_fixture fx;
    agx_front_config fc;
    agx_gen1 *g1;
    const s3_scene_def *def = NULL;
    uint8_t *packb, blob[AGX_SUBMIT_SIZE(1)], user[AGX_USER_BLOCK_BYTES];
    size_t pl = 0, size = 0;
    int err = 0;
    uint32_t i;

    memset(o, 0, sizeof *o);
    for (i = 0; i < S3_NSCENES; i++)
        if (!strcmp(s3_scenes[i].name, "s3_depth_a_own"))
            def = &s3_scenes[i];
    if (pk == P_DEPTH)
        snprintf(path, sizeof path, "%s/packs/s3_depth_a_own.pack", envdir("AGXUMD_BATCH_DIR", BATCH_DEFAULT));
    else if (pk == P_TEX)
        snprintf(path, sizeof path, "%s/packs/s3_tex_own.pack", envdir("AGXUMD_BATCH_DIR", BATCH_DEFAULT));
    else
        snprintf(path, sizeof path, "%s/packs/s2_r6_both_own_load.pack", envdir("AGXUMD_LOAD_BATCH_DIR", LOAD_DEFAULT));
    packb = def ? slurp(path, &pl) : NULL;
    if (!packb)
        return -1;
    agx_gg_set(bits);
    memset(&sd_depth, 0, sizeof sd_depth);
    if (g4_dov_on)
        sd_depth = g4_dov;
    sd_depth.no_clear = zload;
    sd_load = cload;
    memset(&fc, 0, sizeof fc);
    if (sd_open(&fx, def, &fc, AGX_GEN1_RT_VA, depth_va)) {
        snprintf(o->why, sizeof o->why, "sd_open: %s", fx.why);
        o->rc = -99;
        goto out_nofx;
    }
    g1 = agx_gen1_create(fx.k, NULL, &err);
    agx_gen1_set_pso_lookup(g1, lookup, fx.front);
    if (cls >= 0)
        o->rc = agx_gen1_add_pack_cls(g1, fx.svs.key, fx.sps.key, packb, pl, cls);
    else
        o->rc = agx_gen1_add_pack(g1, fx.svs.key, fx.sps.key, packb, pl);
    if (o->rc == 0) {
        agx_gen1_register_buffer(g1, &fx.heap);
        o->rc = agx_submit_from_cl(&fx.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &o->gst);
    } else {
        o->rc = -98;
    }
    snprintf(o->why, sizeof o->why, "%s", agx_gen1_reason(g1));
    if (o->rc == 0) {
        agx_abi_copy(user, blob + sizeof(agx_submit_hdr) + sizeof(agx_cmd_render), sizeof user);
        for (i = 0; i < AGX3_USER_BLOCK_LENGTH / 4; i++)
            o->w[i] = (uint32_t)user[4 * i] | (uint32_t)user[4 * i + 1] << 8 | (uint32_t)user[4 * i + 2] << 16 | (uint32_t)user[4 * i + 3] << 24;
        agx3_user_block_unpack(&o->ub, o->w);
    }
    agx_gen1_destroy(g1);
    sd_close(&fx);
out_nofx:
    free(packb);
    memset(&sd_depth, 0, sizeof sd_depth);
    sd_load = 0;
    agx_gg_set(AGX_GG_DEFAULT);
    return 0;
}

#define ON (AGX_GG_DEFAULT)

/* ---- item 1: depth + Load class ---- */

TEST(gengap_bit_clear_keeps_the_pack_lookup_refusal_of_187)
{
    gb b;
    int r = build(&b, AGX_GG_DEFAULT, P_LOAD, -1, 1, 0, AGX_GEN1_DEPTH_VA);

    if (r < 0) { agx_skip("Load pack not readable"); return; }
    CHECK(b.rc != 0);                                        /* IAFIX stencil_separate: "no program pack of the pass's class ... class tried 10" */
    CHECK(strstr(b.why, "no program pack of the pass's class") != NULL);
    CHECK(strstr(b.why, "class tried 10") != NULL);
}

/* BBDSV TEXDEPTH3: the textured template (class 1) is accepted as the textured + depth Clear class 3 only with the bit (the front registers it so; the generator then adds the depth words as for class 2) */
TEST(texdepth3_class_3_of_the_textured_template_is_accepted_only_with_the_bit)
{
    gb off, on;
    int r = build(&off, AGX_GG_DEFAULT, P_TEX, 3, 0, 0, AGX_GEN1_DEPTH_VA);

    if (r < 0) { agx_skip("textured pack not readable"); return; }
    CHECK_EQ(off.rc, -98);                                   /* refused: gengap_cls_ok */
    CHECK_EQ(build(&on, AGX_GG_DEFAULT | AGX_GG_TEXDEPTH3, P_TEX, 3, 0, 0, AGX_GEN1_DEPTH_VA), 0);
    CHECK(on.rc != -98);
}

static uint32_t words_differing(const uint32_t *a, const uint32_t *b, uint32_t *idx, uint32_t cap)
{
    uint32_t i, n = 0;

    for (i = 0; i < AGX3_USER_BLOCK_LENGTH / 4; i++)
        if (a[i] != b[i]) {
            if (n < cap)
                idx[n] = 4 * i;
            n++;
        }
    return n;
}

/* G3DEC 8: colour Load / Store + depth Load / Store.  Every user word equals the capture's but two: +0x550 uma3d_min_pool (the pool request the generator derives from the pipeline's compiler
 * properties: the capture's pipeline is not ours; our depth Clear build of the same pipeline has the same 0x00ae8000) and +0x810 pass_id (a counter).  The VAs agree because the layout is py's
 * layout (the capture's own) */
TEST(gengap_colour_load_depth_load_user_block_equals_the_capture)
{
    gb b, clr;
    uint32_t idx[8], n;
    int r = build(&b, ON, P_LOAD, 10, 1, 1, AGX_GEN1_DEPTH_VA);

    if (r < 0) { agx_skip("Load pack not readable"); return; }
    if (b.rc != 0)
        printf("      build: %s\n", b.why);
    CHECK_EQ(b.rc, 0);
    if (b.rc != 0)
        return;
    n = words_differing(b.w, gengap_l_d32_ls_ub, idx, 8);
    CHECK_EQ(n, 2);
    CHECK_EQ(idx[0], 0x550);
    CHECK_EQ(idx[1], 0x810);
    CHECK_EQ(b.w[0x3c8 / 4], 0x00088044u);                  /* ZLS: Z Load (bit 15), the store and tag plane bits */
    CHECK_EQ(b.w[0x7d8 / 4], 0x01010000u);                  /* b2 (the Load-family background) + b3 (depth Load) */
    CHECK_EQ(b.ub.load_store_flag_645, 1);
    CHECK_EQ(b.ub.process_tiles, 0);
    CHECK_EQ(b.ub.depth_clear_value, 0x3f800000u);
    CHECK_EQ(build(&clr, ON, P_DEPTH, -1, 0, 0, AGX_GEN1_DEPTH_VA), 0);
    CHECK_EQ(clr.rc, 0);
    CHECK_EQ(clr.w[0x550 / 4], b.w[0x550 / 4]);             /* the pool request is the pipeline's, not the pass class's */
}

/* colour Load + depth Clear (the stencil_separate shape): not captured, composed: the user block of the captured colour Load + depth Load pass with the two depth Load words of the Clear form
 * (G3DEC 8: the capture's setup pass differs from it in the depth words by exactly ZLS bit 15 and pass_flag_7d8_b3) */
TEST(gengap_colour_load_depth_clear_is_the_capture_minus_the_z_load_words)
{
    gb b, zl;
    uint32_t idx[8], n;
    int r = build(&b, ON, P_LOAD, 10, 1, 0, AGX_GEN1_DEPTH_VA);

    if (r < 0) { agx_skip("Load pack not readable"); return; }
    CHECK_EQ(b.rc, 0);
    CHECK_EQ(build(&zl, ON, P_LOAD, 10, 1, 1, AGX_GEN1_DEPTH_VA), 0);
    if (b.rc != 0 || zl.rc != 0)
        return;
    n = words_differing(b.w, zl.w, idx, 8);
    CHECK_EQ(n, 3);
    CHECK_EQ(idx[0], 0x3c8);
    CHECK_EQ(idx[1], 0x7d8);
    CHECK_EQ(idx[2], 0x820);
    CHECK_EQ(b.w[0x3c8 / 4], 0x00080044u);                  /* the capture's setup (Clear / Store) control word */
    CHECK_EQ(b.w[0x7d8 / 4], 0x00010001u);                  /* G4A G1 (g4_l_dclear C): b2 + b0 (the depth is cleared), process_tiles 1 */
    CHECK_EQ(b.w[0x820 / 4], 1u);
    CHECK_EQ(b.ub.load_store_flag_645, 1);
}

/* prints the user words of a build that differ from a capture's (diagnostics of the G4A comparisons) */
static uint32_t diff_print(const char *tag, const uint32_t *ours, const uint32_t *cap, uint32_t *idx, uint32_t cap_n)
{
    uint32_t i, n = 0;

    for (i = 0; i < AGX3_USER_BLOCK_LENGTH / 4; i++)
        if (ours[i] != cap[i]) {
            printf("      %s +0x%03x ours %08x capture %08x\n", tag, 4 * i, ours[i], cap[i]);
            if (n < cap_n)
                idx[n] = 4 * i;
            n++;
        }
    return n;
}

/* G4A G1 (G4DEC 4, g4_l_dclear C): colour Load + depth Clear */
TEST(g4a_g1_colour_load_depth_clear_equals_g4_l_dclear)
{
    gb b;
    uint32_t idx[16], n;
    int r = build(&b, ON, P_LOAD, 10, 1, 0, AGX_GEN1_DEPTH_VA);

    if (r < 0) { agx_skip("Load pack not readable"); return; }
    CHECK_EQ(b.rc, 0);
    if (b.rc != 0)
        return;
    n = diff_print("G1", b.w, g4_l_dclear_ub, idx, 16);
    CHECK_EQ(n, 2);                                          /* +0x550 the pipeline's pool request, +0x810 the pass id (as in gengap_colour_load_depth_load_user_block_equals_the_capture) */
    CHECK_EQ(idx[0], 0x550);
    CHECK_EQ(idx[1], 0x810);
    CHECK_EQ(b.w[0x3c8 / 4], 0x00080044u);
    CHECK_EQ(b.w[0x7d8 / 4], 0x00010001u);                  /* b0 (the depth is cleared) + b2 */
    CHECK_EQ(b.w[0x820 / 4], 1u);                           /* process_tiles */
    CHECK_EQ(b.ub.load_store_flag_645, 1);
    CHECK_EQ(build(&b, AGX_GG_DEFAULT, P_LOAD, 9, 1, 0, AGX_GEN1_DEPTH_VA), 0);
    CHECK(b.rc != 0);                                        /* bit clear: the 187 refusal */
}

/* G4A G2 (G4DEC 4, g4_dsl C): colour Load, D32S8 with depth Load and a tested stencil it does not clear (stencil Load): +0x7dc = 1 */
TEST(g4a_g2_stencil_load_equals_g4_dsl)
{
    static const uint32_t eq[2][4] = { { 3, 1, 1, 1 }, { 3, 1, 1, 1 } };
    gb b, off;
    uint32_t idx[16], n;
    int r, k;

    memset(&g4_dov, 0, sizeof g4_dov);
    g4_dov.on = 1;
    g4_dov.dsv_dxgi = AGX_DXGI_D32_FLOAT_S8X24;
    for (k = 0; k < 4; k++) { g4_dov.enable[k] = 1; g4_dov.write[k] = 1; g4_dov.func[k] = 2; }
    g4_dov.stencil = 1;
    memcpy(g4_dov.face[0], eq, sizeof eq);
    g4_dov_on = 1;
    r = build(&b, ON, P_LOAD, 10, 1, 1, AGX_GEN1_DEPTH_VA);
    if (r == 0)
        build(&off, ON, P_LOAD, -1, 1, 1, AGX_GEN1_DEPTH_VA);
    g4_dov_on = 0;
    if (r < 0) { agx_skip("Load pack not readable"); return; }
    if (b.rc != 0)
        printf("      build: %s\n", b.why);
    CHECK_EQ(b.rc, 0);
    if (b.rc != 0)
        return;
    n = diff_print("G2", b.w, g4_dsl_ub, idx, 16);
    CHECK_EQ(n, 2);                                          /* the pipeline's pool request, the pass id */
    CHECK_EQ(idx[0], 0x550);
    CHECK_EQ(idx[1], 0x810);
    CHECK_EQ(b.w[0x3c8 / 4], 0x000cc154u);                  /* Z Load 15 + S Load 14 + the D32S8 store bits */
    CHECK_EQ(b.w[0x7d8 / 4], 0x01010000u);
    CHECK_EQ(b.w[0x7dc / 4], 1u);
    CHECK(off.rc != 0);                                      /* bit clear: refused as in 188 (no depth + Load class pack) */
}

/* KREJ3 (DLOADNOST, retired: unconditional since GGRETIRE7): colour Load + D32S8 depth Load, stencil attached but neither cleared nor tested: the pass is the captured D32 Load pass (g3_rgba8_l_d32_ls: ZLS 0x88044,
 * 0x7d8 0x01010000, no stencil words); the old word 0x88154 + 0x101010000 no capture has was refused by the KMD validator (vstatus 24, SubD11 / SimpleBezier11 / HDRToneMappingCS11) */
TEST(krej3_dloadnost_colour_depth_load_with_untouched_stencil_is_the_d32_load_pass)
{
    gb b;
    int r, k;

    memset(&g4_dov, 0, sizeof g4_dov);
    g4_dov.on = 1;
    g4_dov.dsv_dxgi = AGX_DXGI_D32_FLOAT_S8X24;
    for (k = 0; k < 4; k++) { g4_dov.enable[k] = 1; g4_dov.write[k] = 1; g4_dov.func[k] = 2; }
    g4_dov_on = 1;
    r = build(&b, ON, P_LOAD, 10, 1, 1, AGX_GEN1_DEPTH_VA);
    g4_dov_on = 0;
    if (r < 0) { agx_skip("Load pack not readable"); return; }
    if (b.rc != 0)
        printf("      build: %s\n", b.why);
    CHECK_EQ(b.rc, 0);
    if (b.rc != 0)
        return;
    CHECK_EQ(b.w[0x3c8 / 4], 0x00088044u);
    CHECK_EQ(b.w[0x7d8 / 4], 0x01010000u);
    CHECK_EQ(b.w[0x7dc / 4], 0u);
    CHECK_EQ(b.w[0x438 / 4] | b.w[0x43c / 4] | b.w[0x450 / 4] | b.w[0x454 / 4] | b.w[0x7b8 / 4] | b.w[0x7bc / 4] | b.w[0x7c0 / 4] | b.w[0x7c4 / 4], 0u);
}

static int rd_zero(void *u, uint64_t va, size_t len, void *out) { (void)u; (void)va; memset(out, 0, len); return 0; }

/* builds the colour Load + depth Load pass through agx_g1_build with the Load template as the depth + Load class (pp.depth_load), the pool images in *img */
static int img_build(agx_g1_image *img, int zload, char *why, size_t wl)
{
    char path[1024];
    uint8_t *packb;
    size_t pl = 0;
    const s3_scene_def *def = NULL;
    agx_front_config fc;
    sd_fixture fx;
    agx_progpack pp;
    uint32_t i;
    int rc;

    for (i = 0; i < S3_NSCENES; i++)
        if (!strcmp(s3_scenes[i].name, "s3_depth_a_own"))
            def = &s3_scenes[i];
    snprintf(path, sizeof path, "%s/packs/s2_r6_both_own_load.pack", envdir("AGXUMD_LOAD_BATCH_DIR", LOAD_DEFAULT));
    packb = def ? slurp(path, &pl) : NULL;
    if (!packb)
        return 99;
    memset(img, 0, sizeof *img);
    memset(&fc, 0, sizeof fc);
    memset(&sd_depth, 0, sizeof sd_depth);
    sd_depth.no_clear = zload;
    sd_load = 1;
    rc = sd_open(&fx, def, &fc, AGX_GEN1_RT_VA, AGX_GEN1_DEPTH_VA);
    sd_load = 0;
    memset(&sd_depth, 0, sizeof sd_depth);
    if (rc != 0) { free(packb); return 98; }
    if (agx_pp_open(&pp, packb, pl, why, wl) != 0) { sd_close(&fx); free(packb); return 97; }
    pp.depth_load = 1;
    agx_gg_set(ON);
    rc = agx_g1_build(&pp, fx.sc, NULL, NULL, rd_zero, img, why, wl);
    agx_gg_set(AGX_GG_DEFAULT);
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
    return rc;
}

/* the pass's attachment arguments and pass programs equal the capture's: ATT [0, 0x120) byte for byte; the ESLF pass-program blocks byte for byte except their relocation sites (the BG's esl
 * site to ETAB at +0x10 and its shdr at +0x48, the end-of-tile shdr at +0x128, the partial end-of-tile shdr at +0x1e8: the capture's records sit at other offsets of ETAB / USC, its pipeline
 * programs are not ours) */
TEST(gengap_colour_load_depth_load_att_and_pass_programs_equal_the_capture)
{
    static const uint32_t site_words[] = { 0x10, 0x14, 0x48, 0x128, 0x1e8 };
    agx_g1_image img = {0};
    char why[400] = "";
    int rc = img_build(&img, 1, why, sizeof why);
    const uint8_t *e;
    uint32_t i, j, bad = 0;

    if (rc == 99) { agx_skip("Load pack not readable"); return; }
    if (rc != 0)
        printf("      build: %s\n", why);
    CHECK_EQ(rc, 0);
    if (rc != 0)
        return;
    CHECK_EQ(img.pool[15].va, 0x10000128000ull);           /* R_ATTACH, R_ESLF at the capture's VAs */
    CHECK_EQ(img.pool[17].va, 0x10000148000ull);
    CHECK_MEM(img.pool[15].data, gengap_l_d32_ls_att, sizeof gengap_l_d32_ls_att);
    e = img.pool[17].data;
    for (i = 0; i < sizeof gengap_l_d32_ls_eslf; i += 4) {
        int site = 0;

        for (j = 0; j < sizeof site_words / sizeof site_words[0]; j++)
            site |= site_words[j] == i;
        if (!site && memcmp(e + i, gengap_l_d32_ls_eslf + i, 4) != 0) {
            printf("      ESLF +0x%x differs\n", i);
            bad++;
        }
    }
    CHECK_EQ(bad, 0);
    agx_g1_image_free(&img);
}

/* ---- item 2: pixel constant data on a pack of the region regime (the Load template) ---- */
static void shape_tri(agx_pipe_in *in)
{
    memset(in, 0, sizeof *in);
    in->vs_record_size = in->fs_record_size = 320;
    in->vs_nouts = 8;
    in->fs_nvarying = 4;
    for (uint32_t i = 0; i < 4; i++) { in->fs_varying[i].slot = 1 + i; in->fs_varying[i].location = 0; in->fs_varying[i].component = i; }
    in->fs_nouts = 1;
    in->props_valid = 1;
    in->vs_stack_bytes = 8;
    in->fs_info0 = 5;
}

static int find_va(const uint8_t *p, uint32_t n, uint64_t va)
{
    uint32_t i, k;

    for (i = 0; i + 8 <= n; i += 4) {
        uint64_t v = 0;

        for (k = 0; k < 8; k++)
            v |= (uint64_t)p[i + k] << (8 * k);
        if (v == va)
            return (int)i;
    }
    return -1;
}

/* the s2_r6 Load scene (sd_load) on the Load template, the pixel program with 64 words of constant data in CBV b1; *img = the pool images */
static int cd_build(uint64_t bits, int words, agx_g1_image *img, char *why, size_t wl)
{
    char path[1024];
    uint8_t *packb;
    size_t pl = 0;
    sd_fixture fx;
    agx_front_config fc;
    agx_progpack pp;
    agx_pipe_in in;
    agx_pipe_out out;
    agx_gen1_config cfg;
    agx_scene *sc;
    s3_scene_def def = s3_scenes[0];
    int rc;
    uint32_t k;

    snprintf(path, sizeof path, "%s/packs/s2_r6_both_own_load.pack", envdir("AGXUMD_LOAD_BATCH_DIR", LOAD_DEFAULT));
    packb = slurp(path, &pl);
    if (!packb)
        return 99;
    def.name = "s2_r6_both_own_load";
    def.vsn = "vs_s2_r6_both_own_load";
    def.psn = "fs_s2_r6_both_own_load";
    memset(&fc, 0, sizeof fc);
    memset(&cfg, 0, sizeof cfg);
    memset(img, 0, sizeof *img);
    sd_load = 1;
    rc = sd_open(&fx, &def, &fc, AGX_GEN1_RT_VA, 0);
    sd_load = 0;
    if (rc != 0) { free(packb); snprintf(why, wl, "sd_open: %s", fx.why); return 98; }
    if (agx_pp_open(&pp, packb, pl, why, wl) != 0) { sd_close(&fx); free(packb); return 97; }
    shape_tri(&in);
    in.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
    in.fs_const_slot = 1;
    in.fs_const_words = (uint32_t)words;
    for (k = 0; k < (uint32_t)words; k++)
        in.fs_const_data[k] = 0x3f800000u + k;
    rc = agx_pipe_apply(&pp, &in, &out, why, wl);
    sc = (agx_scene *)malloc(sizeof *sc);
    *sc = *fx.sc;
    if (rc == 0) {
        agx_gg_set(bits);
        rc = agx_g1_build(&pp, sc, &cfg, NULL, rd_zero, img, why, wl);
        agx_gg_set(AGX_GG_DEFAULT);
    } else {
        rc = 96;
    }
    free(sc);
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
    return rc;
}

/* the copy lies behind the vertex data at +0x4d00 (and the template's driver tables, which end at +0x4dc0), 0x100 aligned; the pixel table's CBV pair names it; the vertex data and every other CONST
 * byte are the build without constant data */
TEST(gengap_pixel_constant_data_on_the_region_regime_lies_behind_the_buffers)
{
    agx_g1_image img = {0}, ref = {0};
    char why[400] = "";
    int rc = cd_build(ON, 64, &img, why, sizeof why), rr;
    const uint8_t *cst, *etab;
    uint64_t cva;
    uint32_t k, other = 0;

    if (rc == 99) { agx_skip("Load pack not readable"); return; }
    if (rc != 0)
        printf("      build: %s\n", why);
    CHECK_EQ(rc, 0);
    rr = cd_build(ON, 0, &ref, why, sizeof why);
    CHECK_EQ(rr, 0);
    if (rc != 0 || rr != 0)
        return;
    cst = img.pool[8].data;                                  /* R_CONST */
    etab = img.pool[9].data;                                 /* R_ETAB */
    cva = img.pool[8].va + 0x4e00;                           /* the s2_r6 vertex buffer (48 bytes) at +0x4d00: the next 0x100 step */
    CHECK(find_va(etab, img.pool[9].size, cva) >= 0);
    for (k = 0; k < 64; k++)
        CHECK_EQ((uint32_t)cst[0x4e00 + 4 * k] | (uint32_t)cst[0x4e00 + 4 * k + 1] << 8 | (uint32_t)cst[0x4e00 + 4 * k + 2] << 16 | (uint32_t)cst[0x4e00 + 4 * k + 3] << 24, 0x3f800000u + k);
    for (k = 0; k < img.pool[8].size && k < ref.pool[8].size; k++)
        if ((k < 0x4e00 || k >= 0x4f00) && cst[k] != ref.pool[8].data[k])
            other++;
    CHECK_EQ(other, 0);
    agx_g1_image_free(&img);
    agx_g1_image_free(&ref);
}

/* ---- item 3: the zero buffer for unbound vertex slots ---- */
typedef struct zfx { sd_fixture fx; agx_progpack pp; uint8_t *packb; agx_scene *sc; agx_gen1 *g1; } zfx;

static int zfx_open(zfx *f)
{
    char path[1024], why[300];
    size_t pl = 0;
    s3_scene_def def = s3_scenes[0];
    agx_front_config fc;
    unsigned i;
    int err = 0;

    memset(f, 0, sizeof *f);
    for (i = 0; i < S3_NSCENES; i++)
        if (!strcmp(s3_scenes[i].name, "s3_two_tris_own"))
            def = s3_scenes[i];
    snprintf(path, sizeof path, "%s/packs/s3_two_tris_own.pack", envdir("AGXUMD_BATCH_DIR", BATCH_DEFAULT));
    f->packb = slurp(path, &pl);
    if (!f->packb)
        return 1;
    memset(&fc, 0, sizeof fc);
    if (sd_open(&f->fx, &def, &fc, AGX_GEN1_RT_VA, 0) != 0 || agx_pp_open(&f->pp, f->packb, pl, why, sizeof why) != 0) {
        free(f->packb);
        return 1;
    }
    f->sc = (agx_scene *)malloc(sizeof *f->sc);
    *f->sc = *f->fx.sc;
    f->g1 = agx_gen1_create(f->fx.k, NULL, &err);
    return 0;
}

static void zfx_close(zfx *f)
{
    agx_gen1_destroy(f->g1);
    free(f->sc);
    agx_pp_close(&f->pp);
    sd_close(&f->fx);
    free(f->packb);
}

/* a table-mode pipeline (GG4U2 V.2, VSLOTS) reading slots 0 and 1 (per vertex, stride 16) with slot 1 unbound: the 187 refusal names it; the fill gives the slot the zero buffer (zeroed, big enough for
 * the draw's vertices), and the pass then builds with the zero buffer's VA in the placed slot table */
TEST(gengap_unbound_table_slot_reads_the_zero_buffer)
{
    zfx f;
    agx_g1_image img = {0};
    char why[300] = "";
    uint32_t bad = 99, d;
    agx_scene_pipeline *p;
    uint64_t z;

    if (zfx_open(&f)) { agx_skip("s3_two_tris_own pack not readable"); return; }
    p = &f.sc->pipes[0];
    p->vt.n = 2; p->vt.slot[0] = 0; p->vt.slot[1] = 1; p->vt.stride[0] = 48; p->vt.stride[1] = 16; p->vt.step[0] = 0; p->vt.step[1] = 0;
    for (d = 0; d < 2; d++) {
        f.sc->draws[d].vtab_n = 2;
        f.sc->draws[d].vtab[0] = 0x1000000000ull; f.sc->draws[d].vtab[1] = 0;
        f.sc->draws[d].vb_mask = 1; f.sc->draws[d].vb[0].stride_bytes = 48;
    }
    agx_gg_set(AGX_GG_DEFAULT);
    memset(&img, 0, sizeof img);
    CHECK(agx_g1_build(&f.pp, f.sc, NULL, NULL, rd_zero, &img, why, sizeof why) != 0);       /* 187: refused by name */
    CHECK(strstr(why, "no buffer is bound") != NULL);
    agx_gg_set(AGX_GG_DEFAULT);
    CHECK_EQ(agx_gen1_zero_unbound(f.g1, f.sc, why, sizeof why, &bad), 0);
    z = f.sc->draws[0].vtab[1];
    CHECK(z != 0);
    CHECK_EQ(f.sc->draws[1].vtab[1], z);                      /* one buffer for both draws */
    CHECK_EQ(f.sc->draws[0].vtab[0], 0x1000000000ull);       /* a bound slot keeps its pointer */
    CHECK_EQ(f.sc->draws[0].vb[1].stride_bytes, 16u);
    CHECK(f.sc->draws[0].vb[1].size_bytes >= 16u * ((uint64_t)f.sc->draws[0].first + f.sc->draws[0].count + 1));
    CHECK_EQ(agx_kmt_va_resource(f.fx.k, z, 0x10000), 0);   /* the KMD-placed allocation is not an application resource */
    memset(&img, 0, sizeof img);
    CHECK_EQ(agx_g1_build(&f.pp, f.sc, NULL, NULL, rd_zero, &img, why, sizeof why), 0);
    {
        const uint8_t *c = img.pool[8].data;                  /* the slot table: draw 0's pointers, the zero buffer second */
        uint64_t t1 = 0;

        for (d = 0; d < 8; d++)
            t1 |= (uint64_t)c[8 + d] << (8 * d);
        CHECK_EQ(t1, z);
    }
    agx_g1_image_free(&img);
    agx_gg_set(AGX_GG_DEFAULT);
    zfx_close(&f);
}

/* the vs_stride1 form (P9HANG round 23: slot 1's VA in U6/8): an unbound slot 1 gets the zero buffer in U6/8 (per instance: + first instance x stride), the buffer is zero-filled, a bigger need
 * grows it (a new allocation; the old one stays); over the cap the draw is refused by name */
TEST(gengap_unbound_slot1_reads_the_zero_buffer)
{
    zfx f;
    char why[300] = "";
    uint32_t bad = 99;
    agx_scene_pipeline *p;
    agx_scene_draw *d;
    uint64_t z, z2;

    if (zfx_open(&f)) { agx_skip("s3_two_tris_own pack not readable"); return; }
    p = &f.sc->pipes[0];
    p->vs_stride1 = 16;
    p->vs_inst1 = 1;
    d = &f.sc->draws[0];
    d->vb_mask = 1;
    d->first_instance = 3;
    d->instance_count = 2;
    agx_gg_set(AGX_GG_DEFAULT);
    CHECK_EQ(agx_gen1_zero_unbound(f.g1, f.sc, why, sizeof why, &bad), 0);
    z = d->vb[1].gpu_va;
    CHECK(z != 0);
    CHECK_EQ(d->vb_mask & 2u, 2u);
    CHECK_EQ(((uint64_t)d->vs_uni[7] << 32 | d->vs_uni[6]), z + 3u * 16u);
    CHECK_EQ(d->vb[1].size_bytes, (3u + 2u + 1u) * 16u);
    CHECK_EQ(agx_kmt_va_taken(f.fx.k, z, 0x10000), 1);       /* the buffer is mapped, 64 KB (the first size) */
    p->vs_inst1 = 0;                                          /* per vertex: 0x10000 vertices of 16 bytes: a bigger buffer */
    d->vb_mask = 1;
    d->indexed = 0; d->first = 0; d->count = 0x10000;
    CHECK_EQ(agx_gen1_zero_unbound(f.g1, f.sc, why, sizeof why, &bad), 0);
    z2 = d->vb[1].gpu_va;
    CHECK(z2 != z);
    CHECK_EQ(agx_kmt_va_taken(f.fx.k, z, 0x10000), 1);       /* the old one is kept */
    d->count = 0x400000;                                      /* 64 MB + 16: over the cap */
    d->vb_mask = 1;
    CHECK(agx_gen1_zero_unbound(f.g1, f.sc, why, sizeof why, &bad) != 0);
    CHECK_EQ(bad, 0u);
    CHECK(strstr(why, "over the cap") != NULL);
    agx_gg_set(AGX_GG_DEFAULT);
    zfx_close(&f);
}

/* ---- item 4: the resolve of several MSAA targets folded into the last pass ---- */
static agx_target ms_tgt(uint64_t va, uint32_t id, uint32_t samples)
{
    agx_target t;

    memset(&t, 0, sizeof t);
    t.gpu_va = va;
    t.size_bytes = 0x40000;
    t.width = t.height = 64;
    t.pitch_bytes = 256;
    t.format = AGX_FMT_RGBA8_UNORM;
    t.dxgi_format = 28;
    t.resource_id = id;
    t.layout = AGX_LAYOUT_COMPRESSED;
    t.ms.samples = samples;
    return t;
}

TEST(gengap_resolve_of_two_msaa_targets_folds_into_both)
{
    static const float c[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    agx_cl cl;
    agx_target rt[2], dst[2], other;
    agx_ir_pass ip;

    rt[0] = ms_tgt(0x300000000ull, 1, 4);
    rt[1] = ms_tgt(0x320000000ull, 2, 4);
    dst[0] = ms_tgt(0x310000000ull, 3, 1);
    dst[1] = ms_tgt(0x330000000ull, 4, 1);
    other = ms_tgt(0x340000000ull, 5, 4);
    agx_cl_init(&cl);
    agx_cl_set_render_targets(&cl, 2, rt, NULL);
    agx_cl_clear_rtv(&cl, &rt[0], c);
    agx_cl_clear_rtv(&cl, &rt[1], c);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    CHECK_EQ(agx_cl_msaa_resolve(&cl, &rt[1], &dst[1]), -1);                 /* 187's fold: one target only */
    CHECK_EQ(agx_cl_msaa_resolve_ex(&cl, &other, &dst[1], 1), -1);          /* not a target of the pass */
    CHECK_EQ(agx_cl_msaa_resolve_ex(&cl, &rt[1], &rt[0], 1), -1);           /* a destination that is a target of the pass */
    CHECK_EQ(agx_cl_msaa_resolve_ex(&cl, &rt[1], &dst[1], 1), 0);
    CHECK_EQ(agx_cl_msaa_resolve_ex(&cl, &rt[1], &dst[0], 1), -1);          /* target 1 is resolved already */
    CHECK_EQ(agx_cl_msaa_resolve_ex(&cl, &rt[0], &dst[1], 1), -1);          /* the destination of target 1 */
    CHECK_EQ(agx_cl_msaa_resolve_ex(&cl, &rt[0], &dst[0], 1), 0);
    CHECK_EQ(agx_cl_pass_count(&cl), 1);
    CHECK_EQ(agx_cl_get_pass(&cl, 0, &ip), 0);
    CHECK_EQ(ip.ex.num_rt, 2);
    CHECK_EQ(ip.ex.rt[0].ms.res_on, 1);
    CHECK_EQ(ip.ex.rt[0].ms.res_va, dst[0].gpu_va);
    CHECK_EQ(ip.ex.rt[1].ms.res_on, 1);
    CHECK_EQ(ip.ex.rt[1].ms.res_va, dst[1].gpu_va);
    CHECK_EQ(ip.ex.rt[1].ms.res_id, 4u);
    agx_cl_free(&cl);
}

/* MSFOLD: Wine's alpha_to_coverage sequence: a 3-target 4x pass, ResolveSubresource of target 0 (folds), a flush (the readback of target 0), then ResolveSubresource of targets 1 and 2: the pass is gone, each
 * gets a Load / Resolve pass of its own (zero draws, LOAD action, its destination), kept as it is by the clear folds of the passes that follow */
TEST(msfold_wines_a2c_sequence_late_resolves_get_load_resolve_passes)
{
    static const float c[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    agx_cl cl;
    agx_target rt[3], dst[3], other;
    agx_ir_pass ip;
    uint32_t k;

    for (k = 0; k < 3; k++) {
        rt[k] = ms_tgt(0x300000000ull + 0x20000000ull * k, 1 + k, 4);
        dst[k] = ms_tgt(0x310000000ull + 0x20000000ull * k, 10 + k, 1);
    }
    other = ms_tgt(0x380000000ull, 20, 1);
    agx_cl_init(&cl);
    agx_cl_set_render_targets(&cl, 3, rt, NULL);
    for (k = 0; k < 3; k++)
        agx_cl_clear_rtv(&cl, &rt[k], c);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    CHECK_EQ(agx_cl_msaa_resolve_ex(&cl, &rt[0], &dst[0], 1), 0);
    CHECK_EQ(agx_cl_pass_count(&cl), 1);
    agx_cl_free(&cl);                                                           /* the flush: the list was executed */
    agx_cl_init(&cl);
    CHECK_EQ(agx_cl_msaa_resolve_ex(&cl, &rt[1], &dst[1], 1), -1);             /* no pass to fold into (resolve.no_form before) */
    CHECK_EQ(agx_cl_msaa_load_resolve(&cl, &rt[1], &dst[1], 0), 0);
    CHECK_EQ(agx_cl_msaa_load_resolve(&cl, &rt[2], &dst[2], 0), 0);
    CHECK_EQ(agx_cl_pass_count(&cl), 2);
    for (k = 1; k <= 2; k++) {
        CHECK_EQ(agx_cl_get_pass(&cl, k - 1, &ip), 0);
        CHECK_EQ(ip.draw_count, 0u);
        CHECK_EQ(ip.ex.num_rt, 1);
        CHECK_EQ(ip.ex.rt_load[0], AGX_LOAD_LOAD);
        CHECK_EQ(ip.ex.rt[0].gpu_va, rt[k].gpu_va);
        CHECK_EQ(ip.ex.rt[0].ms.samples, 4u);
        CHECK_EQ(ip.ex.rt[0].ms.res_on, 1u);
        CHECK_EQ(ip.ex.rt[0].ms.res_va, dst[k].gpu_va);
        CHECK_EQ(ip.ex.rt[0].ms.res_id, 10u + k);
        CHECK_EQ(ip.ex.rt[0].ms.res_dxgi, 28u);
    }
    CHECK_EQ(agx_cl_msaa_load_resolve(&cl, &rt[1], &rt[2], 0), -1);            /* a destination of another size class / a multisample one is refused */
    CHECK_EQ(agx_cl_msaa_load_resolve(&cl, &other, &dst[1], 0), -1);          /* a single-sample source */
    CHECK_EQ(agx_cl_msaa_load_resolve(&cl, &rt[1], &rt[1], 0), -1);           /* the surface itself */
    /* a pass that begins afterwards folds the clear-only passes at the tail: the Load / Resolve passes stay */
    agx_cl_set_render_targets(&cl, 1, &other, NULL);
    agx_cl_clear_rtv(&cl, &other, c);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    CHECK_EQ(agx_cl_pass_count(&cl), 3);
    CHECK_EQ(agx_cl_get_pass(&cl, 0, &ip), 0);
    CHECK_EQ(ip.ex.rt[0].ms.res_on, 1u);
    CHECK_EQ(agx_cl_get_pass(&cl, 1, &ip), 0);
    CHECK_EQ(ip.ex.rt[0].ms.res_va, dst[2].gpu_va);
    agx_cl_free(&cl);
}

/* one target: the extended fold is the 187 fold */
TEST(gengap_resolve_of_one_msaa_target_is_the_187_fold)
{
    static const float c[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    agx_cl a, b;
    agx_target rt = ms_tgt(0x300000000ull, 1, 4), dst = ms_tgt(0x310000000ull, 2, 1);
    agx_ir_pass pa, pb;

    agx_cl_init(&a);
    agx_cl_init(&b);
    agx_cl_set_render_targets(&a, 1, &rt, NULL);
    agx_cl_clear_rtv(&a, &rt, c);
    agx_cl_draw(&a, 3, 1, 0, 0);
    agx_cl_set_render_targets(&b, 1, &rt, NULL);
    agx_cl_clear_rtv(&b, &rt, c);
    agx_cl_draw(&b, 3, 1, 0, 0);
    CHECK_EQ(agx_cl_msaa_resolve(&a, &rt, &dst), 0);
    CHECK_EQ(agx_cl_msaa_resolve_ex(&b, &rt, &dst, 1), 0);
    CHECK_EQ(agx_cl_get_pass(&a, 0, &pa), 0);
    CHECK_EQ(agx_cl_get_pass(&b, 0, &pb), 0);
    CHECK_MEM(&pa.ex.rt[0].ms, &pb.ex.rt[0].ms, sizeof pa.ex.rt[0].ms);
    agx_cl_free(&a);
    agx_cl_free(&b);
}

/* MSDEPTH: the pass of a 4x colour target and a 4x D32 depth that the application resolves is ONE pass with the resolve folded in (the captured g4_ms4_d32 stores and resolves).  Without the fold the
 * pass stores only and the generator allocates the spare resolve target at the layout VA of target 0, where the 1x resolve destination sits (HW dx1201T173229: "fixed VA ... overlaps the live resource").
 * Every other depth stays unfolded as before: a 1x depth, a 2x / 8x depth, a second colour target */
TEST(msdepth_a_4x_colour_and_depth_pass_folds_the_resolve)
{
    static const float c[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    static const uint32_t dsamples[] = { 4, 1, 2, 8, 0 };

    for (unsigned k = 0; k < sizeof dsamples / sizeof dsamples[0]; k++) {
        agx_cl cl;
        agx_target rt, dst, ds;
        agx_ir_pass ip;
        const int want = dsamples[k] == 4 ? 0 : -1;

        rt = ms_tgt(0x300000000ull, 1, 4);
        dst = ms_tgt(0x310000000ull, 3, 1);
        ds = ms_tgt(0x320000000ull, 2, dsamples[k]);
        ds.format = AGX_FMT_D32_FLOAT;
        ds.dxgi_format = 40;
        agx_cl_init(&cl);
        agx_cl_set_render_targets(&cl, 1, &rt, &ds);
        agx_cl_clear_rtv(&cl, &rt, c);
        agx_cl_clear_dsv(&cl, &ds, AGX_CLEAR_DEPTH, 1.0f, 0);
        agx_cl_draw(&cl, 3, 1, 0, 0);
        CHECK_EQ(agx_cl_msaa_resolve_ex(&cl, &rt, &dst, 1), want);
        if (want == 0) {
            CHECK_EQ(agx_cl_pass_count(&cl), 1);
            CHECK_EQ(agx_cl_get_pass(&cl, 0, &ip), 0);
            CHECK_EQ(ip.ex.has_dsv, 1);
            CHECK_EQ(ip.ex.rt[0].ms.res_on, 1);
            CHECK_EQ(ip.ex.rt[0].ms.res_va, dst.gpu_va);
        }
        agx_cl_free(&cl);
    }
}

/* ---- SHDRGUARD (RE-ANSWER-CLASS37.md section 5, RECLASS37): the +0x7c "class word" of the end-of-tile blocks is the low address bits of an ldshdr program pointer ---- */
enum { SH_DEPTH_CLEAR, SH_DEPTH_B, SH_LOAD };

static uint32_t le32p(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* one pass through agx_g1_build of the s3 scene `scene` on pack `packfile`: kind SH_DEPTH_CLEAR (s3_depth_a_own, class 2), SH_DEPTH_B (s3_depth_b_own),
 * SH_LOAD (the Load template with depth).  0 = built, 99 = data absent, else the refusal (why filled) */
static int sh_build(agx_g1_image *img, int kind, char *why, size_t wl)
{
    char path[1024];
    uint8_t *packb;
    size_t pl = 0;
    const s3_scene_def *def = NULL;
    const char *scene = kind == SH_DEPTH_B ? "s3_depth_b_own" : "s3_depth_a_own";
    agx_front_config fc;
    sd_fixture fx;
    agx_progpack pp;
    uint32_t i;
    int rc;

    for (i = 0; i < S3_NSCENES; i++)
        if (!strcmp(s3_scenes[i].name, scene))
            def = &s3_scenes[i];
    if (kind == SH_LOAD)
        snprintf(path, sizeof path, "%s/packs/s2_r6_both_own_load.pack", envdir("AGXUMD_LOAD_BATCH_DIR", LOAD_DEFAULT));
    else
        snprintf(path, sizeof path, "%s/packs/%s.pack", envdir("AGXUMD_BATCH_DIR", BATCH_DEFAULT), scene);
    packb = def ? slurp(path, &pl) : NULL;
    if (!packb)
        return 99;
    memset(img, 0, sizeof *img);
    memset(&fc, 0, sizeof fc);
    memset(&sd_depth, 0, sizeof sd_depth);
    sd_load = kind == SH_LOAD;
    rc = sd_open(&fx, def, &fc, AGX_GEN1_RT_VA, AGX_GEN1_DEPTH_VA);
    sd_load = 0;
    if (rc != 0) { free(packb); return 98; }
    if (agx_pp_open(&pp, packb, pl, why, wl) != 0) { sd_close(&fx); free(packb); return 97; }
    pp.depth_load = kind == SH_LOAD;
    agx_gg_set(ON);
    rc = agx_g1_build(&pp, fx.sc, NULL, NULL, rd_zero, img, why, wl);
    agx_gg_set(AGX_GG_DEFAULT);
    agx_pp_close(&pp);
    sd_close(&fx);
    free(packb);
    return rc;
}

/* the block at `va` of the ESLF pool: *blk = its bytes; the USC pool record at the VA the ldshdr at `off` names (minus 0x40) = *rec, its u16 size = *recsz (0 when the VA is outside the pool) */
static int sh_decode(const agx_g1_image *img, uint64_t va, uint32_t off, const uint8_t **blk, uint64_t *shva, uint32_t *recsz)
{
    const agx_g1_pool *e = &img->pool[17], *u = &img->pool[7];     /* R_ESLF, R_USC */
    const uint8_t *b;

    if (va < e->va || va + off + 10 > e->va + e->size || !e->data)
        return -1;
    b = e->data + (va - e->va);
    *blk = b;
    *shva = (uint64_t)(b[off] & 0xc0) | (uint64_t)b[off + 1] << 8 | (uint64_t)le32p(b + off + 6) << 16;
    *recsz = 0;
    if (u->data && *shva - 0x40 >= u->va && *shva - 0x40 + 2 <= u->va + u->size)
        *recsz = (uint32_t)(u->data[*shva - 0x40 - u->va] | u->data[*shva - 0x40 - u->va + 1] << 8);
    return 0;
}

static void sh_userblock(const agx_g1_image *img, struct agx3_user_block *ub)
{
    uint32_t w[AGX3_USER_BLOCK_LENGTH / 4], i;

    for (i = 0; i < AGX3_USER_BLOCK_LENGTH / 4; i++)
        w[i] = le32p(img->user + 4 * i);
    agx3_user_block_unpack(ub, w);
}

/* (a) eot_a and partial_eot_b +0x7e decode to record_va + 0x40 (the record there is the 0x5fc0 one), and (le32(+0x7c) >> 16) == ((record_va + 0x40) & 0xffc0 | 7), in builds whose pools put the record
 * at different VAs (the pack's own offset and one moved by agx_gen1_test_usc_pad) */
TEST(shdrguard_eot_ldshdr_decodes_to_the_record_va_plus_0x40_at_every_placement)
{
    static const int kinds[] = { SH_DEPTH_CLEAR, SH_DEPTH_CLEAR };
    static const uint32_t pads[] = { 0, 0x1240 };                          /* the record at its pack offset and 0x1240 bytes further */
    uint64_t seen[2] = { 0, 0 };
    uint32_t k, n = 0;

    for (k = 0; k < 2; k++) {
        agx_g1_image img = {0};
        char why[400] = "";
        struct agx3_user_block ub;
        const uint8_t *b;
        uint64_t sva, vas[2];
        uint32_t recsz, t;
        int rc;

        agx_gen1_test_usc_pad(pads[k]);
        rc = sh_build(&img, kinds[k], why, sizeof why);
        agx_gen1_test_usc_pad(0);
        if (rc == 99) { agx_skip("pack not readable"); continue; }
        if (rc != 0)
            printf("      build: %s\n", why);
        CHECK_EQ(rc, 0);
        if (rc != 0)
            continue;
        sh_userblock(&img, &ub);
        vas[0] = ub.eot_a_va;
        vas[1] = ub.partial_eot_b_va;
        for (t = 0; t < 2; t++) {
            CHECK_EQ(sh_decode(&img, vas[t], 0x7e, &b, &sva, &recsz), 0);
            CHECK_EQ(b[0x7c], 0x18);
            CHECK_EQ(b[0x7d], 0x08);
            CHECK_EQ(recsz, 0x5fc0u);                                       /* the uber end-of-tile record is at ldshdr VA - 0x40 */
            CHECK_EQ(le32p(b + 0x7c) >> 16, (uint32_t)(((sva & 0xffc0) | 7)));
            CHECK_EQ(b[0x80 + 0], 0x58);                                    /* size class 3: 0x40 | 3 << 3 */
            if (t == 0)
                seen[k] = sva;
        }
        n++;
        agx_g1_image_free(&img);
    }
    if (n == 2)
        CHECK(seen[0] != seen[1]);                                          /* two different record placements were covered */
}

/* (b) the guard refuses a pass whose end-of-tile ldshdr was changed after the placement (flip of tmp[0x7f]); (c) the same for the Load template's ldshdr at +0x28 */
TEST(shdrguard_refuses_a_corrupted_ldshdr_of_the_class_3_pass_and_of_the_load_template)
{
    agx_g1_image img = {0};
    char why[400] = "";
    int rc = sh_build(&img, SH_DEPTH_CLEAR, why, sizeof why);

    if (rc == 99) { agx_skip("pack not readable"); return; }
    CHECK_EQ(rc, 0);
    agx_g1_image_free(&img);
    agx_gen1_test_corrupt_shdr(0x7e);
    memset(&img, 0, sizeof img);
    why[0] = 0;
    rc = sh_build(&img, SH_DEPTH_CLEAR, why, sizeof why);
    agx_gen1_test_corrupt_shdr(0);
    CHECK(rc != 0);
    CHECK(strstr(why, "SHDRGUARD") != NULL);
    if (rc == 0)
        agx_g1_image_free(&img);
    memset(&img, 0, sizeof img);
    rc = sh_build(&img, SH_LOAD, why, sizeof why);
    if (rc == 99) { agx_skip("Load pack not readable"); return; }
    CHECK_EQ(rc, 0);                                                        /* the guard passes the Load template as it is (size-class byte 0x40) */
    {
        struct agx3_user_block ub;
        const uint8_t *b;
        uint64_t sva;
        uint32_t recsz;

        sh_userblock(&img, &ub);
        CHECK_EQ(sh_decode(&img, ub.eot_a_va, 0x28, &b, &sva, &recsz), 0);
        CHECK_EQ(b[0x28 + 2], 0x40);
        CHECK_EQ(recsz, 0xc0u);
    }
    agx_g1_image_free(&img);
    agx_gen1_test_corrupt_shdr(0x28);
    memset(&img, 0, sizeof img);
    why[0] = 0;
    rc = sh_build(&img, SH_LOAD, why, sizeof why);
    agx_gen1_test_corrupt_shdr(0);
    CHECK(rc != 0);
    CHECK(strstr(why, "SHDRGUARD") != NULL);
    if (rc == 0)
        agx_g1_image_free(&img);
}
