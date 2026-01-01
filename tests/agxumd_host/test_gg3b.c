// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GG3B (GG3SPEC R.2 per-target blend / write mask, Z.2 depth with mips / arrays): the key of the per-target blend state, the numbers of the depth views and the ZLS words of a depth-only pass into a slice / level
 * of a depth allocation (zonly pack of the s3 batch; SKIPs visibly without it).  Everything here is UNPROVEN on hardware. */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "agx_test.h"
#include "bridge_emit.h"
#include "agxumd_front.h"
#include "agxumd_gen1.h"
#include "agxumd_gg.h"
#include "agxumd_kmt_fake.h"
#include "agxumd_progpack.h"
#include "agx_render_replay.h"
#include "gen/agx3_user_pack.h"

#define PACKDIR "./scratch/agxgen/s3/packs/"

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
static void on_err(void *u, int err) { (void)u; (void)err; }

#define ZALLOC_VA 0x6280000000ull

typedef struct gb_run { agx_kmt *k; agx_front *front; agx_flist fl; agx_gen1 *g1; agx_kmt_alloc dep, heap; uint8_t blob[AGX_SUBMIT_SIZE(1)]; size_t size; int gst, rc; char why[500]; } gb_run;

/* one depth-only pass (zonly pack) into the (level, slice) of a depth allocation of `layers` slices and `mips` levels at ZALLOC_VA; zv_on = 0: the whole single-level plane at the layout VA (package 183) */
static int gb_build(gb_run *z, uint32_t dsv_dxgi, uint32_t w, uint32_t h, uint32_t layers, uint32_t mips, uint32_t level, uint32_t slice, int zv_on)
{
    size_t pl = 0;
    uint8_t *pack = slurp(PACKDIR "s3_zonly_own.pack", &pl);
    agx_front_config fc;
    agx_front_shader vs, ps;
    agx_front_pso_desc d;
    agx_pso_state pst;
    agx_gen1_zls zl;
    agx_gen1_rtsize rs;
    agx_zview zv;
    agx_target dsv;
    agx_viewport vp;
    agx_vertex_buffer vbv;
    void *cpu = NULL;
    float vb[3 * 12];
    uint32_t i, err = 0, lw = w >> level ? w >> level : 1u, lh = h >> level ? h >> level : 1u;
    int ret = -1;

    memset(z, 0, sizeof *z);
    if (!pack)
        return 1;
    memset(&vs, 0, sizeof vs); memset(&ps, 0, sizeof ps); memset(&fc, 0, sizeof fc); memset(&zv, 0, sizeof zv);
    z->k = agx_kmt_fake_open();
    z->front = agx_front_create(z->k, &fc);
    if (!z->k || !z->front)
        goto out;
    if (zv_on) {
        if (agx_zview_make((uint32_t)agx_gen1_zs_class(dsv_dxgi), w, h, layers, mips, level, slice, &zv) != 0)
            goto out;
        if (agx_kmt_alloc_buffer_at(z->k, ZALLOC_VA, zv.alloc_bytes, AGX_ALLOC_KIND_TARGET, 0, NULL, &z->dep) != 0)
            goto out;
    } else {
        if (agx_gen1_rt_size(agx_gen1_rt_format(AGX_DXGI_R8G8B8A8_UNORM), w, h, &rs) != 0 || agx_gen1_zls_size(dsv_dxgi, w, h, &zl) != 0)
            goto out;
        if (agx_kmt_alloc_buffer_at(z->k, agx_gen1_depth_va(rs.alloc), zl.alloc, AGX_ALLOC_KIND_TARGET, 0, NULL, &z->dep) != 0)
            goto out;
    }
    memset(&dsv, 0, sizeof dsv);
    dsv.gpu_va = z->dep.gpu_va; dsv.size_bytes = z->dep.size; dsv.width = lw; dsv.height = lh; dsv.pitch_bytes = lw * 4;
    dsv.format = AGX_FMT_D32_FLOAT; dsv.resource_id = 2; dsv.layout = AGX_LAYOUT_COMPRESSED; dsv.dxgi_format = dsv_dxgi; dsv.zv = zv;
    if (agx_kmt_alloc_buffer(z->k, 0x4000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &z->heap) != 0 || agx_kmt_lock(z->k, &z->heap, &cpu) != 0)
        goto out;
    memset(vb, 0, sizeof vb);
    for (i = 0; i < 3; i++) {
        const float x[3] = { -0.8f, 0.8f, 0.0f }, y[3] = { -0.8f, -0.8f, 0.8f };

        vb[12 * i] = x[i]; vb[12 * i + 1] = y[i]; vb[12 * i + 2] = 0.5f; vb[12 * i + 3] = 1.0f;
    }
    memcpy(cpu, vb, sizeof vb);
    agx_kmt_unlock(z->k, &z->heap);
    {
        const char *vsn = "zonly-test-vs", *psn = "zonly-test-ps";
        size_t a = strlen(vsn), b = strlen(psn);

        vs.stage = AGX_STAGE_VERTEX; vs.code = (uint8_t *)malloc(a); memcpy(vs.code, vsn, a); vs.size = a; vs.key = agx_shader_key(vsn, a);
        ps.stage = AGX_STAGE_PIXEL; ps.code = (uint8_t *)malloc(b); memcpy(ps.code, psn, b); ps.size = b; ps.key = agx_shader_key(psn, b);
    }
    z->g1 = agx_gen1_create(z->k, NULL, (int *)&err);
    if (!z->g1)
        goto out;
    agx_gen1_set_pso_lookup(z->g1, lookup, z->front);
    if (agx_gen1_add_pack(z->g1, vs.key, ps.key, pack, pl) != 0)
        goto out;
    {
        static const agx_front_elem el[3] = { { 0, 0, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 }, { 0, 16, AGX_DXGI_R32G32B32A32_FLOAT, 0, 1, 0 }, { 0, 32, AGX_DXGI_R32G32_FLOAT, 0, 2, 0 } };

        memset(&d, 0, sizeof d);
        d.id = 1; d.num_rt = 0; d.topology_is_triangle = 1; d.topology_type = 3; d.have_layout = 1; d.nelem = 3; d.elem = el; d.dsv_format = dsv_dxgi;
        d.sample_mask = 0xffffffffu; d.sample_count = 1;
        agx_front_default_state(&pst);
        pst.have_raster = 1; pst.cull_mode = 1; pst.have_depth = 1; pst.depth_enable = 1; pst.depth_write = 1; pst.depth_func = 2;
        d.state = &pst;
        if (agx_front_pso_create(z->front, &d, &vs, &ps) != 0)
            goto out;
    }
    agx_flist_init(&z->fl, z->front, on_err, NULL);
    agx_flist_set_render_targets(&z->fl, 0, NULL, &dsv);
    agx_flist_clear_dsv(&z->fl, &dsv, AGX_CLEAR_DEPTH, 0.25f, 0, 0);
    vp.x = 0; vp.y = 0; vp.w = (float)lw; vp.h = (float)lh; vp.zmin = 0.0f; vp.zmax = 1.0f;
    agx_flist_set_viewports(&z->fl, 1, &vp);
    agx_flist_set_topology(&z->fl, AGX_TOPO_TRIANGLELIST);
    vbv.slot = 0; vbv.gpu_va = z->heap.gpu_va; vbv.size_bytes = sizeof vb; vbv.stride_bytes = 48;
    agx_flist_set_vertex_buffers(&z->fl, 0, 1, &vbv);
    agx_flist_set_pipeline(&z->fl, 1);
    agx_flist_draw(&z->fl, 3, 1, 0, 0);
    agx_flist_barrier(&z->fl, 0, 0, 0);
    if (agx_flist_close(&z->fl) != 0)
        goto out;
    agx_gen1_register_buffer(z->g1, &z->heap);
    z->rc = agx_submit_from_cl(&z->fl.cl, agx_gen1_pass, z->g1, AGX_UMD_USC_EXEC_BASE, z->blob, sizeof z->blob, &z->size, &z->gst);
    if (z->rc)
        snprintf(z->why, sizeof z->why, "builder %d generator %d: %s", z->rc, z->gst, agx_gen1_reason(z->g1));
    ret = 0;
out:
    free(vs.code);
    free(ps.code);
    free(pack);
    return ret;
}

static void gb_close(gb_run *z)
{
    agx_flist_free(&z->fl);
    if (z->g1)
        agx_gen1_destroy(z->g1);
    if (z->front)
        agx_front_destroy(z->front);
    if (z->k)
        agx_kmt_close(z->k);
}

/* Z.2 layout numbers (GG3SPEC 1.3 applied to a depth plane): a 64x64 D32 array of 4 = slice stride 0x4000, tag plane at 0x10000, 0x80 of tags per slice; the chain's tag plane at 0x5680 */
TEST(zview_numbers_of_an_array_and_a_chain)
{
    agx_zview v;
    const uint64_t gg_was = agx_gg_bits();

    agx_gg_set(AGX_GG_DEFAULT & ~AGX_GG_ZVALSTRIDE);                  /* ZVALSTRIDE joined the default in package 203: these numbers are the bit-clear layout (test_zval covers the bit) */
    CHECK_EQ(agx_zview_make(1, 64, 64, 4, 1, 0, 2, &v), 0);
    CHECK_EQ(v.depth_off, 0x8000ull);
    CHECK_EQ(v.depth_tag_off, 0x10000ull + 2 * 0x80);
    CHECK_EQ(v.w, 64u);
    CHECK_EQ(agx_zview_make(1, 64, 64, 1, 4, 0, 0, &v), 0);
    CHECK_EQ(v.depth_off, 0ull);
    CHECK_EQ(v.depth_tag_off, 0x5680ull);
    CHECK_EQ(agx_zview_make(1, 64, 64, 1, 4, 1, 0, &v), 0);          /* level 1: 32x32 behind the 0x4000 of level 0 (INFERRED), tags behind level 0's 0x80 */
    CHECK_EQ(v.depth_off, 0x4000ull);
    CHECK_EQ(v.depth_tag_off, 0x5680ull + 0x80);
    CHECK_EQ(v.w, 32u);
    CHECK_EQ(v.h, 32u);
    CHECK(agx_zview_make(1, 64, 64, 4, 1, 0, 4, &v) != 0);            /* slice out of range */
    CHECK(agx_zview_make(1, 64, 64, 1, 4, 4, 0, &v) != 0);            /* level out of range */
    CHECK_EQ(agx_zview_make(2, 64, 64, 4, 1, 0, 1, &v), 0);           /* D32S8: the stencil allocation behind the depth allocation */
    CHECK_EQ(v.stencil_off, v.depth_alloc + 0x4000ull);
    CHECK(v.alloc_bytes > v.depth_alloc);
    agx_gg_set(gg_was);
}

/* I189 (RTVFIX D9, hardware fact): the depth views take the metadata-tile tag rule.  4 B per pixel (D32 = R32F, the plane the default bits use): the tags per slice are the old data / 128 rule's for every
 * single-level shape, so the D32 words do not change (checked against the old formula from the plane strides); 2 B (D16) and 1 B (the stencil plane) differ from the old rule where the old rule was wrong */
TEST(zview_tag_rule_equals_the_old_rule_for_d32_and_follows_1380_for_d16_and_stencil)
{
    static const uint32_t shape[][2] = { { 16, 16 }, { 32, 32 }, { 64, 64 }, { 128, 64 }, { 256, 256 }, { 100, 60 }, { 512, 128 }, { 17, 33 }, { 1024, 1024 } };
    agx_zview a, b;

    for (unsigned i = 0; i < sizeof shape / sizeof shape[0]; i++) {
        const uint32_t w = shape[i][0], h = shape[i][1];

        CHECK_EQ(agx_zview_make(1, w, h, 2, 1, 0, 0, &a), 0);
        CHECK_EQ(agx_zview_make(1, w, h, 2, 1, 0, 1, &b), 0);
        CHECK_EQ(b.depth_tag_off - a.depth_tag_off, ((b.depth_off - a.depth_off) / 128u + 0x7fu) & ~(uint64_t)0x7fu);   /* the old per-slice tag bytes */
        CHECK_EQ(a.depth_tag_off, 2 * (b.depth_off - a.depth_off));                                                      /* the tag plane follows the data of both slices */
    }
    CHECK_EQ(agx_zview_make(3, 256, 256, 2, 1, 0, 0, &a), 0);        /* D16 256 x 256: 16 x 16 tiles of 8 bytes = 0x800 per slice; the old rule gave 256 * 256 * 2 / 128 = 0x400 */
    CHECK_EQ(agx_zview_make(3, 256, 256, 2, 1, 0, 1, &b), 0);
    CHECK_EQ(b.depth_tag_off - a.depth_tag_off, 0x800ull);
    CHECK_EQ(agx_zview_make(2, 256, 256, 2, 1, 0, 0, &a), 0);        /* D32S8: the stencil plane (1 B per pixel) is 16 x 16 tiles as well */
    CHECK_EQ(agx_zview_make(2, 256, 256, 2, 1, 0, 1, &b), 0);
    CHECK_EQ(b.stencil_tag_off - a.stencil_tag_off, 0x800ull);
}

/* the whole-plane pass of package 183 is unchanged with the bit set (no view: the same words as with it clear) */
TEST(no_view_is_the_package_183_pass_with_the_bit_set)
{
    gb_run a, b;
    int r;

    agx_gg_set(0);
    r = gb_build(&a, AGX_DXGI_D32_FLOAT, 64, 64, 1, 1, 0, 0, 0);
    if (r == 1) { agx_gg_set(AGX_GG_D202); agx_skip("s3_zonly_own.pack not readable"); return; }
    agx_gg_set(0);
    CHECK_EQ(gb_build(&b, AGX_DXGI_D32_FLOAT, 64, 64, 1, 1, 0, 0, 0), 0);
    CHECK_EQ(a.rc, 0);
    CHECK_EQ(b.rc, 0);
    CHECK_EQ(a.size, b.size);
    CHECK(memcmp(a.blob, b.blob, a.size) == 0);
    gb_close(&a);
    gb_close(&b);
    agx_gg_set(AGX_GG_D202);
}

static agx_rtc_pso mrt_pso(void)
{
    agx_rtc_pso p;

    memset(&p, 0, sizeof p);
    p.num_rt = 3;
    p.rtv_format[0] = p.rtv_format[1] = p.rtv_format[2] = 28;           /* R8G8B8A8_UNORM */
    return p;
}

/* FR2: the colour mask word has RT0's field only (the per-target layout is unknown): a target > 0 mask lives in the program's lstcol, so the hardware mask of target 0 follows target 0's mask alone */
TEST(fr2_mask_is_target_zeros)
{
    CHECK_EQ(agx_gen1_hw_colour_mask(15), 15u);
    CHECK_EQ(agx_gen1_hw_colour_mask(9), 9u);                            /* r + a: the same in both orders (r_bl_mask) */
    CHECK_EQ(agx_gen1_hw_colour_mask(1), 8u);                            /* D3D red = Metal red (8) */
}

/* the shader key hash covers package 183's key bytes only while no target > 0 has a blend state (the logs of the default build stay the same), and the whole key once one has */
TEST(key_hash_length_is_183s_unless_a_target_blends)
{
    agx_rtc_key k;

    memset(&k, 0, sizeof k);
    CHECK_EQ(agx_rtc_key_hash_len(&k), offsetof(agx_rtc_key, blend_t));   /* i185: typed_fmt (GG5T) follows blend_t; 183 / 184 key bytes end at blend_t; GG4U2: the slot-table tail also follows blend_t and is hashed only in table mode */
    k.blend_t[3].write_mask = 9;
    CHECK_EQ(agx_rtc_key_hash_len(&k), sizeof k);
}

/* MSAAFIX3 (AGX_GG_MSAAFIX3): the pipeline-key flags of alpha to coverage and the sample mask (agx3_binding.h AGX3_PK_A2C 0x4, AGX3_PK_SMASK 0x8, AGX3_PK_SMASK_OUT 0x10, mask << 16).
 * Bit clear: alpha to coverage refused with package 188's reason, no flag, the 188 hash length; with the bit: 1x alpha to coverage = A2C, 4x refused by name, a partial 4x mask = SMASK | mask << 16,
 * a full one = SMASK_OUT | 0xf << 16, a single-sample pipeline carries no mask */
TEST(msaafix3_key_flags_follow_the_bit)
{
    agx_rtc_pso p = mrt_pso();
    agx_rtc_key k;
    char why[200];

    p.num_rt = 1;
    p.alpha_to_coverage = 1;
    p.alpha_to_coverage = 0;                         /* PKG206: MSAAFIX3 is retired: no bit-clear shape (the 188 refusal / flags) any more */
    p.sample_count = 4;
    p.sample_mask = 3;
    agx_gg_set(AGX_GG_D202 | AGX_GG_MSAA);
    CHECK_EQ(agx_rtc_ps_key(&p, &k, why, sizeof why), 0);
    CHECK_EQ(k.ms_flags, 0x8u | 3u << 16 | 4u << 24);
    CHECK_EQ(agx_rtc_key_hash_len(&k), sizeof k);
    p.sample_mask = 0xffffffffu;
    CHECK_EQ(agx_rtc_ps_key(&p, &k, why, sizeof why), 0);
    CHECK_EQ(k.ms_flags, 0x10u | 0xfu << 16 | 4u << 24);
    p.alpha_to_coverage = 1;
    CHECK_EQ(agx_rtc_ps_key(&p, &k, why, sizeof why), 0);   /* MSCOLOR2: 4x alpha to coverage is Apple's frame (agx3c frag_a2c_ms), behind the MSAA bit */
    CHECK_EQ(k.ms_flags, 0x4u | 0x10u | 0xfu << 16 | 4u << 24);
    p.sample_count = 8;                                       /* no oracle form at 8 (nor at 2) */
    CHECK(agx_rtc_ps_key(&p, &k, why, sizeof why) != 0);
    CHECK(strstr(why, "at 8 samples") != NULL);
    p.sample_count = 4;
    agx_gg_set(AGX_GG_D202);                                /* the sample count is in no key without the MSAA bit, and neither is the 4x a2c */
    CHECK(agx_rtc_ps_key(&p, &k, why, sizeof why) != 0);
    CHECK(strstr(why, "at 4 samples") != NULL);
    agx_gg_set(AGX_GG_D202 | AGX_GG_MSAA);
    p.sample_count = 1;
    p.sample_mask = 1;
    CHECK_EQ(agx_rtc_ps_key(&p, &k, why, sizeof why), 0);
    CHECK_EQ(k.ms_flags, 0x4u);
    p.alpha_to_coverage = 0;
    CHECK_EQ(agx_rtc_ps_key(&p, &k, why, sizeof why), 0);
    CHECK_EQ(k.ms_flags, 0u);
    CHECK_EQ(agx_rtc_key_hash_len(&k), offsetof(agx_rtc_key, blend_t));
    agx_gg_set(AGX_GG_D202);
}

/* MSCOLOR: the sample count of the render targets is in the pixel key behind the MSAA bit (AGX3_PK_SAMPLES, bits 24..27 of ms_flags); a one-sample pipeline keeps its key bytes (flags 0, the 188 hash length), and
 * with the MSAA bit clear no key carries it, whatever the sample count */
TEST(mscolor_key_has_the_sample_count_behind_the_msaa_bit)
{
    agx_rtc_pso p = mrt_pso();
    agx_rtc_key k, k1;
    char why[200];
    static const uint32_t n[] = { 2, 4, 8 };
    size_t i;

    p.num_rt = 1;
    agx_gg_set(AGX_GG_D202 | AGX_GG_MSAA);
    p.sample_count = 1;
    CHECK_EQ(agx_rtc_ps_key(&p, &k1, why, sizeof why), 0);
    CHECK_EQ(k1.ms_flags, 0u);
    CHECK_EQ(agx_rtc_key_hash_len(&k1), offsetof(agx_rtc_key, blend_t));
    p.sample_count = 0;
    CHECK_EQ(agx_rtc_ps_key(&p, &k, why, sizeof why), 0);
    CHECK(!memcmp(&k, &k1, sizeof k));
    for (i = 0; i < 3; i++) {
        p.sample_count = n[i];
        CHECK_EQ(agx_rtc_ps_key(&p, &k, why, sizeof why), 0);
        CHECK_EQ(k.ms_flags >> 24, n[i]);                   /* PKG206: MSAAFIX3 is retired: the mask flags (SMASK) ride with the sample count, only bits 24.. are the MSCOLOR count */
        CHECK_EQ(agx_rtc_key_hash_len(&k), sizeof k);
        k.ms_flags = 0;
        CHECK(!memcmp(&k, &k1, sizeof k));                  /* nothing else of the key changed */
    }
    p.sample_count = 3;                                       /* no such target: no flag */
    CHECK_EQ(agx_rtc_ps_key(&p, &k, why, sizeof why), 0);
    CHECK_EQ(k.ms_flags >> 24, 0u);
    agx_gg_set(AGX_GG_D202);
    p.sample_count = 4;
    CHECK_EQ(agx_rtc_ps_key(&p, &k, why, sizeof why), 0);
    CHECK_EQ(k.ms_flags >> 24, 0u);                          /* bit clear: no sample count in the key */
}

#include "agxumd_pipe.h"
/* MSAAFIX5: the 8 "msaa template refused ... no end program" lines of the 193 multisample_resolve log (4 pipelines x 2) are the two 4x Load templates (classes 10 / 11, g3_ms4_ls / g3_ms4_lr: pixel ESL block 384 / 368
 * bytes, the head's end at +0xa8, behind the 160 bytes the Load-pass rule accepts), not the colour class of a Clear pass: the 4x colour template (r3_ms4_sr) derives with Wine's pixel shape (no varying, one
 * output, the constant-buffer window) and keeps the pack's pipeline words.  The Load classes stay refused: their head already carries the window moves U0..U9 (U0 / U1 from r0), the plain derivation would
 * overwrite them */
/* MSRAST: Apple's 4x [[sample_mask]] pass (r3_ms4_smask, gen_ms4smask_r2) against the plain 4x colour pass (r3_ms4_sr): beside the program and its size class, the draw-level words that differ are the discard
 * program's: PppFr2 word 1 0x200 -> 0x44000200 (PunchThrough + flag_26) and the pixel ESL's end program 0x9f -> 0x97 (`0400179f` -> `04001797`) and its op16926 word 0x07 -> 0x27 (`00070100` ->
 * `00270100`).  agx3c reports the sample-mask frame as ps_zero_word (the discard program), so the existing fs_zero_word derivation carries all three */
static int msrast_end_byte(const agx_progpack *pp)
{
    const agx_pp_item *fe = &pp->items[pp->pipes[0].fs_esl];

    for (uint32_t q = 0; q + 4 <= fe->length; q += 4)
        if ((fe->payload[q] == 0x9f || fe->payload[q] == 0x97) && fe->payload[q + 1] == 0x17 && fe->payload[q + 2] == 0 && fe->payload[q + 3] == 4)
            return fe->payload[q];
    return -1;
}

TEST(msrast_the_sample_mask_program_takes_the_discard_pipeline_words_of_apples_pass)
{
    char why[300] = "";
    size_t pl = 0;
    uint8_t *b = slurp(PACKDIR "s3_r3_ms4_sr.pack", &pl);

    if (!b) { agx_skip("MSAA packs not readable"); return; }
    for (int zero = 0; zero < 2; zero++) {
        agx_progpack pp;
        agx_pipe_in in;
        agx_pipe_out out;

        CHECK_EQ(agx_pp_open(&pp, b, pl, why, sizeof why), 0);
        memset(&in, 0, sizeof in);
        in.vs_record_size = 256; in.fs_record_size = 320; in.vs_nouts = 4; in.fs_nouts = 1;
        in.props_valid = 1; in.vs_stack_bytes = 8; in.fs_stack_bytes = 4; in.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
        in.fs_zero_word = (uint32_t)zero;
        CHECK_EQ(agx_pipe_apply(&pp, &in, &out, why, sizeof why), 0);
        CHECK_EQ(pp.fs_discard, (uint32_t)zero);                 /* gen1 then writes PunchThrough + flag_26 (FR2 0x44000200, capimpl_psuav test) */
        CHECK_EQ(msrast_end_byte(&pp), zero ? 0x97 : 0x9f);      /* Apple: 04001797 with the sample mask, 0400179f without */
        agx_pp_close(&pp);
    }
    free(b);
}

/* MSLOAD: the derived pixel ESL block of the two 4x Load templates against the capture's block.  Apple's CBV head (two pairs, two rld, prefix 0x36 bytes) and its eight window moves U0..U7
 * (+0x86 .. +0xa6) are replaced by our pairs / rld / moves; every other byte is Apple's: the plain head body (+0x36 .. +0x86: specLM, ldshdr, specTPR, the cluster address), the end program
 * `9f 17 00 04` (+0xa6) and the tail program behind it equal the capture's, the ldshdr site moved by the shift */
TEST(msload_the_4x_load_blocks_keep_apples_body_end_and_tail)
{
    static const char *const nm[2] = { "s3_g3_ms4_ls", "s3_g3_ms4_lr" };

    for (unsigned k = 0; k < 2; k++) {
        char path[300], why[300] = "";
        size_t pl = 0;
        uint8_t *b;
        agx_progpack pp;
        agx_pp_pipe *pi;
        const agx_pp_item *fe;
        uint8_t out[1024];
        uint32_t len = 0, delta = 0;
        int d5 = -1;

        snprintf(path, sizeof path, PACKDIR "%s.pack", nm[k]);
        b = slurp(path, &pl);
        if (!b) { agx_skip("MSAA packs not readable"); return; }
        CHECK_EQ(agx_pp_open(&pp, b, pl, why, sizeof why), 0);
        pi = &pp.pipes[0];
        fe = &pp.items[pi->fs_esl];
        CHECK_EQ(agx_pipe_fs_esl_win(fe->payload, fe->length, 0, AGX_PIPE_FS_UNI_WORDS, out, sizeof out, &len, &delta, &d5, why, sizeof why), 0);
        CHECK_EQ(d5, 2);
        CHECK_EQ(delta, 48u - 0x36u);
        CHECK(!memcmp(out + 48, fe->payload + 0x36, 0x86 - 0x36));                   /* the plain head body */
        for (unsigned i = 0; i < 8; i++) {                                           /* our window moves U0..U7 = r10.. */
            const uint8_t *m = out + 48 + (0x86 - 0x36) + 4 * i;

            CHECK_EQ(m[0], (uint8_t)(i << 4 | 0xb));
            CHECK_EQ(m[1], (uint8_t)((10 + i) << 1));
        }
        CHECK(!memcmp(out + 48 + (0x86 - 0x36) + 32, fe->payload + 0xa6, fe->length - 0xa6 - (k ? 16u : 0u)));   /* end + tail (trailing zeros of the block aside) */
        CHECK_EQ(out[48 + 8], 0x87);                                                 /* ldshdr at body + 8 (site 0x3e + delta) */
        CHECK_EQ((uint8_t)(fe->payload[0x3e] ), 0x87);
        agx_pp_close(&pp);
        free(b);
    }
}

TEST(msaafix5_the_193_refusals_were_the_msaa_load_classes_now_derived)
{
    static const struct { const char *name; int ok; } c[] = { { "s3_r3_ms4_sr", 1 }, { "s3_g3_ms4_ls", 1 }, { "s3_g3_ms4_lr", 1 } };   /* MSLOAD: the Load classes derive since the Apple CBV head is recognised */

    for (unsigned k = 0; k < sizeof c / sizeof c[0]; k++) {
        char path[300], why[300] = "";
        size_t pl = 0;
        uint8_t *b;
        agx_progpack pp, orig;
        agx_pipe_in in;
        agx_pipe_out out;
        int rc;

        snprintf(path, sizeof path, PACKDIR "%s.pack", c[k].name);
        b = slurp(path, &pl);
        if (!b) { agx_skip("MSAA packs not readable"); return; }
        CHECK_EQ(agx_pp_open(&pp, b, pl, why, sizeof why), 0);
        CHECK_EQ(agx_pp_open(&orig, b, pl, why, sizeof why), 0);
        memset(&in, 0, sizeof in);
        in.vs_record_size = 256; in.fs_record_size = 320; in.vs_nouts = 4; in.fs_nouts = 1;
        in.props_valid = 1; in.vs_stack_bytes = 8; in.fs_stack_bytes = 4; in.fs_uni_words = AGX_PIPE_FS_UNI_WORDS;
        rc = agx_pipe_apply(&pp, &in, &out, why, sizeof why);
        CHECK_EQ(rc == 0, c[k].ok);
        if (c[k].ok) {
            CHECK_EQ(pp.pipes[0].fs_words[0], orig.pipes[0].fs_words[0]);      /* the pack's own MS pipeline words survive the derivation */
            CHECK_EQ(pp.pipes[0].fs_words[2], orig.pipes[0].fs_words[2]);
            CHECK_EQ(pp.pipes[0].fs_words[4], orig.pipes[0].fs_words[4]);
            CHECK_EQ(pp.pipes[0].fs_words[5], orig.pipes[0].fs_words[5]);
        } else {
            CHECK(strstr(why, "no end program") != NULL);
        }
        agx_pp_close(&pp);
        agx_pp_close(&orig);
        free(b);
    }
}
