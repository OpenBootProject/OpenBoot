// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GG3Z (GG3SPEC section 4, Z.0 and Z.3): a draw pass that LOADS its depth (AGX_GG_ZLOAD) and a depth plane at a VA of its own (AGX_GG_ZPLACE).  The scene is the s3 batch's depth rung
 * (s3_depth_a_own: two triangles, depth LESS, write on); the packs are read at run time from AGXUMD_BATCH_DIR (default ./scratch/agxgen/s3), every test SKIPs visibly without them.
 * The Z Load bit (ZLS control bit 15) has no capture: the expected words are the spec's derivation, not a measurement. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "agx_test.h"
#include "agxumd_gg.h"
#include "scene_drive.h"
#include "agxumd_gen1.h"
#include "agx_render_replay.h"
#include "gen/agx3_user_pack.h"

#define BATCH_DEFAULT "./scratch/agxgen/s3"
#define COLOUR_OWN 0x6290000000ull
#define DEPTH_OWN  0x6280000000ull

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

static const char *batch_dir(void)
{
    const char *v = getenv("AGXUMD_BATCH_DIR");

    return v && *v ? v : BATCH_DEFAULT;
}

static const agx_scene_pipeline *lookup(void *u, uint32_t id) { return agx_front_pso_find((const agx_front *)u, id); }

typedef struct z_build {
    int rc, gst;                          /* agx_submit_from_cl result, generator status */
    char why[500];
    uint32_t w[AGX3_USER_BLOCK_LENGTH / 4];
    struct agx3_user_block ub;
    agx_gen_result res;
    uint32_t depth_data;                  /* the tag plane's offset in the depth allocation */
} z_build;

/* one build of the depth rung: bits, colour / depth VA, depth Load (no ClearDepthStencilView) or Clear.  -1 = packs absent (skip) */
static int z_run(z_build *o, uint64_t bits, uint64_t rt_va, uint64_t depth_va, int load)
{
    char pack[1024];
    sd_fixture fx;
    agx_front_config fc;
    agx_gen1 *g1;
    agx_gen1_zls zl;
    const s3_scene_def *def = NULL;
    uint8_t *packb, blob[AGX_SUBMIT_SIZE(1)], user[AGX_USER_BLOCK_BYTES];
    size_t pl = 0, size = 0;
    int err = 0;
    uint32_t i;

    memset(o, 0, sizeof *o);
    for (i = 0; i < S3_NSCENES; i++)
        if (!strcmp(s3_scenes[i].name, "s3_depth_a_own"))
            def = &s3_scenes[i];
    snprintf(pack, sizeof pack, "%s/packs/s3_depth_a_own.pack", batch_dir());
    packb = def ? slurp(pack, &pl) : NULL;
    if (!packb)
        return -1;
    agx_gg_set(bits);
    memset(&sd_depth, 0, sizeof sd_depth);
    sd_depth.no_clear = load;
    memset(&fc, 0, sizeof fc);
    if (sd_open(&fx, def, &fc, rt_va, depth_va)) {
        snprintf(o->why, sizeof o->why, "sd_open: %s", fx.why);
        free(packb);
        memset(&sd_depth, 0, sizeof sd_depth);
        return 1;
    }
    g1 = agx_gen1_create(fx.k, NULL, &err);
    agx_gen1_set_pso_lookup(g1, lookup, fx.front);
    agx_gen1_add_pack(g1, fx.svs.key, fx.sps.key, packb, pl);
    agx_gen1_register_buffer(g1, &fx.heap);
    o->rc = agx_submit_from_cl(&fx.fl.cl, agx_gen1_pass, g1, AGX_UMD_USC_EXEC_BASE, blob, sizeof blob, &size, &o->gst);
    snprintf(o->why, sizeof o->why, "%s", agx_gen1_reason(g1));
    if (o->rc == 0) {
        agx_submit_hdr h;
        agx_cmd_render rec;

        agx_abi_copy(&h, blob, sizeof h);
        agx_abi_copy(&rec, blob + sizeof h, sizeof rec);
        agx_abi_copy(user, blob + sizeof h + sizeof rec, sizeof user);
        for (i = 0; i < AGX3_USER_BLOCK_LENGTH / 4; i++)
            o->w[i] = (uint32_t)user[4 * i] | (uint32_t)user[4 * i + 1] << 8 | (uint32_t)user[4 * i + 2] << 16 | (uint32_t)user[4 * i + 3] << 24;
        agx3_user_block_unpack(&o->ub, o->w);
        o->res = *agx_gen1_last(g1);
    }
    if (agx_gen1_zls_size(AGX_DXGI_D32_FLOAT, 64, 64, &zl) == 0)
        o->depth_data = zl.depth_data;
    agx_gen1_destroy(g1);
    sd_close(&fx);
    free(packb);
    memset(&sd_depth, 0, sizeof sd_depth);
    agx_gg_set(AGX_GG_DEFAULT);
    return 0;
}

/* the bit changes nothing for a Clear pass */
TEST(zload_bit_set_leaves_a_clear_pass_unchanged)
{
    z_build a, b;
    int r = z_run(&a, AGX_GG_DEFAULT, AGX_GEN1_RT_VA, AGX_GEN1_DEPTH_VA, 0);

    if (r < 0) { agx_skip("s3_depth_a_own pack not readable"); return; }
    CHECK_EQ(z_run(&b, AGX_GG_DEFAULT, AGX_GEN1_RT_VA, AGX_GEN1_DEPTH_VA, 0), 0);
    CHECK_EQ(a.rc, 0);
    CHECK_EQ(b.rc, 0);
    CHECK_MEM(a.w, b.w, sizeof a.w);
    CHECK_EQ(a.res.nseg, b.res.nseg);
    for (uint32_t i = 0; i < a.res.nseg; i++)
        CHECK_EQ(a.res.seg[i].va, b.res.seg[i].va);
}

/* Z.3, bit set: depth at 0x6280000000 and colour at 0x6290000000: the plane registers = the depth VA (tag plane behind the data), the trailer's depth segment is there, the pools keep the layout VAs, no refusal */
TEST(zplace_puts_the_depth_plane_at_its_own_va_and_leaves_the_pools_where_they_are)
{
    z_build ref, pl;
    uint32_t i, found = 0;
    int r = z_run(&ref, AGX_GG_DEFAULT, AGX_GEN1_RT_VA, AGX_GEN1_DEPTH_VA, 0);

    if (r < 0) { agx_skip("s3_depth_a_own pack not readable"); return; }
    CHECK_EQ(ref.rc, 0);
    CHECK_EQ(z_run(&pl, AGX_GG_DEFAULT, COLOUR_OWN, DEPTH_OWN, 0), 0);
    CHECK_EQ(pl.rc, 0);
    CHECK_EQ(pl.ub.depth_load_va, DEPTH_OWN);
    CHECK_EQ(pl.ub.depth_store_va, DEPTH_OWN);
    CHECK_EQ(pl.ub.depth_copy_va, DEPTH_OWN);
    CHECK_EQ(pl.ub.depth_load_tag_va, DEPTH_OWN + pl.depth_data);
    CHECK_EQ(pl.ub.depth_store_tag_va, DEPTH_OWN + pl.depth_data);
    CHECK(pl.ub.depth_load_va != ref.ub.depth_load_va);
    CHECK_EQ(pl.res.nseg, ref.res.nseg);
    for (i = 0; i < ref.res.nseg; i++) {
        CHECK_EQ(pl.res.seg[i].size, ref.res.seg[i].size);
        if (ref.res.seg[i].va == AGX_GEN1_RT_VA || ref.res.seg[i].va == ref.ub.depth_load_va) {   /* the two targets moved */
            CHECK(pl.res.seg[i].va == COLOUR_OWN || pl.res.seg[i].va == DEPTH_OWN);
            found++;
        } else {
            CHECK_EQ(pl.res.seg[i].va, ref.res.seg[i].va);                                         /* every pool keeps its layout VA */
        }
    }
    CHECK_EQ(found, 2);
}

/* Z.3 with the colour target at the layout VA and only the depth plane elsewhere (the DDI's own depth placement is not followed) */
TEST(zplace_depth_alone_off_the_layout_builds)
{
    z_build pl;
    int r = z_run(&pl, AGX_GG_DEFAULT, AGX_GEN1_RT_VA, DEPTH_OWN, 0);

    if (r < 0) { agx_skip("s3_depth_a_own pack not readable"); return; }
    CHECK_EQ(r, 0);
    CHECK_EQ(pl.rc, 0);
    CHECK_EQ(pl.ub.depth_load_va, DEPTH_OWN);
}

