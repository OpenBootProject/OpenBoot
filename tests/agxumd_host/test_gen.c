// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Pass generator v0 (template instantiator) and the shader cache.
 *
 * Most tests run on a SYNTHETIC template built here (the right segment table, framing words and a few relocation sites, a recognisable byte pattern
 * everywhere else): no captured byte is needed.  The tests that use the real agxgen set s2_r6_both_own read it from /data at run time (AGXUMD_TEMPLATE,
 * default ./scratch/agxgen/s2/s2_r6_both_own.rpl) and the shader cache built from our compiler's records by `make shcache` (AGXUMD_SHCACHE, default
 * build/shcache_tri.bin); when either is absent they SKIP, visibly.  Nothing captured is committed. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "user_block_fill.h"
#include "agxumd_gen.h"
#include "agxumd_kmt_fake.h"
#include "agx_render_replay.h"

#define USC_BASE AGX_UMD_USC_EXEC_BASE

/* ---------- independent copy of the template segment table (VA, size, kind) ---------- */
static const struct { uint64_t va; uint32_t size, kind; } T[AGX_GEN_TPL_NSEG] = {
    { 0x0ull, 0x10000, 0 }, { 0x18000ull, 0x8000, 0 }, { 0x28000ull, 0x8000, 1 }, { 0x38000ull, 0x8000, 1 }, { 0x48000ull, 0x8000, 0 }, { 0x58000ull, 0x8000, 0 },
    { 0x68000ull, 0xc000, 0 }, { 0x10000000000ull, 0x10000, 3 }, { 0x10000018000ull, 0x10000, 0 }, { 0x10000040000ull, 0x10000, 0 }, { 0x10000080000ull, 0x8000, 2 },
    { 0x10000090000ull, 0x70000, 3 }, { 0x10000108000ull, 0x8000, 0 }, { 0x10000118000ull, 0x8000, 0 }, { 0x10000128000ull, 0x8000, 0 }, { 0x10000138000ull, 0x8000, 0 },
    { 0x10000148000ull, 0x10000, 0 }, { 0x10000250000ull, 0x8000, 0 }, { 0x10000260000ull, 0x8000, 1 }, { 0x10000270000ull, 0x8000, 1 }, { 0x10000280000ull, 0x8000, 1 },
    { 0x10000290000ull, 0x8000, 1 }, { 0x100002a0000ull, 0x10000, 1 },
};
#define S_STREAM 1
#define S_STATE 5
#define S_CTXSW 6
#define S_USC 7
#define S_CONST 8
#define S_RT 10
#define S_ATTACH 13
#define RT_VA T[S_RT].va

static void p32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void p64(uint8_t *p, uint64_t v) { p32(p, (uint32_t)v); p32(p + 4, (uint32_t)(v >> 32)); }
static uint32_t g32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t g64(const uint8_t *p) { return g32(p) | (uint64_t)g32(p + 4) << 32; }
static uint8_t pat(uint32_t seg, uint32_t i) { return (uint8_t)(i * 7u + seg * 13u + 3u) | 1u; }   /* never zero */

/* ---------- synthetic template ---------- */
static uint8_t *synth_template(size_t *out_len)
{
    static const uint32_t dlen[AGX_GEN_TPL_NSEG] = { 0x340, 0xb0, 0, 0, 0x20, 0x1c0, 0x30, 0x8d00, 0x1b40, 0x4c0, 0, 0x2000, 0x100, 0xba0, 0xa0, 0x760, 0x10, 0x10, 0, 0, 0, 0, 0 };
    uint32_t doff[AGX_GEN_TPL_NSEG], dstart[AGX_GEN_TPL_NSEG] = { 0 };
    size_t rec_off = 0x40, seg_off = rec_off + AGX_USER_BLOCK_BYTES, rel_off = seg_off + AGX_GEN_TPL_NSEG * 32, data = rel_off + 2 * 24, len;
    uint8_t *b;

    dstart[S_CTXSW] = 0x1e80;
    for (unsigned i = 0; i < AGX_GEN_TPL_NSEG; i++) {
        doff[i] = dlen[i] ? (uint32_t)data : 0;
        data += dlen[i];
    }
    len = data;
    b = calloc(1, len);
    memcpy(b, "AGXRPL01", 8);
    p32(b + 8, 1);
    p32(b + 0x10, AGX_GEN_TPL_NSEG);
    p32(b + 0x14, 2);                          /* two relocation sites */
    p32(b + 0x18, (uint32_t)rec_off);
    p32(b + 0x1c, AGX_USER_BLOCK_BYTES);
    p32(b + 0x20, (uint32_t)seg_off);
    p32(b + 0x24, (uint32_t)rel_off);
    p32(b + 0x28, (uint32_t)len);
    /* user block: pattern in the words that are neither zero-only nor address words, stream va, target size, tile size */
    for (uint32_t i = 0; i < AGX_USER_BLOCK_BYTES; i++)
        b[rec_off + i] = 0;
    ub_fill_seen_ref(b + rec_off);                 /* the words the validator holds to the captured values (agx_user_seen.h) */
    p64(b + rec_off + AGX_USER_OFF_STREAM_VA, T[S_STREAM].va);
    p32(b + rec_off + AGX_USER_OFF_TARGET_WIDTH, 64);
    p32(b + rec_off + AGX_USER_OFF_TARGET_HEIGHT, 64);
    p32(b + rec_off + AGX_USER_OFF_TILE_WIDTH, 32);
    p32(b + rec_off + AGX_USER_OFF_TILE_HEIGHT, 32);
    p64(b + rec_off + 0x3b0, T[16].va);        /* scissor array va: a q64 site, target = segment 16 */
    static const uint16_t must[] = { 0x60, 0x68, 0x228, 0x398, 0x3a8, 0x3b8, 0x4a8, 0x710, 0x720 }; /* address words zero is refused in (agx_user_seen.h): the stream's segment, not relocated */
    for (unsigned k = 0; k < sizeof must / sizeof must[0]; k++)
        p64(b + rec_off + must[k], T[S_STREAM].va);
    for (unsigned i = 0; i < AGX_GEN_TPL_NSEG; i++) {
        uint8_t *s = b + seg_off + 32 * i;

        p64(s, T[i].va);
        p32(s + 8, T[i].size);
        p32(s + 12, doff[i]);
        p32(s + 16, dlen[i]);
        p32(s + 20, dstart[i]);
        p32(s + 24, T[i].kind);
        for (uint32_t k = 0; k < dlen[i]; k++)
            b[doff[i] + k] = pat(i, k);
    }
    /* framing words */
    p32(b + doff[S_USC] + 0x26c0, 0x140);  b[doff[S_USC] + 0x26c0 + 1] = 0x01; b[doff[S_USC] + 0x26c0] = 0x40;
    b[doff[S_USC] + 0x2880] = 0x40;        b[doff[S_USC] + 0x2880 + 1] = 0x01;
    p32(b + doff[S_CTXSW], 0x3000);
    /* relocation 0: q64 site in the user block (seg 0xffffffff) at 0x3b0 -> segment 16 + 0 */
    p32(b + rel_off, 0xffffffffu); p32(b + rel_off + 4, 0x3b0); p32(b + rel_off + 8, 0); p64(b + rel_off + 16, T[16].va);
    /* relocation 1: sh4 site in the attachment segment at +0x28: storage address of the render target (VA >> 4 in bits 39:0, bits above kept) */
    p32(b + rel_off + 24, S_ATTACH); p32(b + rel_off + 28, 0x28); p32(b + rel_off + 32, 3); p64(b + rel_off + 40, RT_VA);
    p64(b + doff[S_ATTACH] + 0x28, (RT_VA >> 4) | (0xabull << 40));
    *out_len = len;
    return b;
}

/* ---------- synthetic shader cache ---------- */
static const char VS_BYTES[] = "synthetic vertex shader bytes (stand-in for DXBC)";
static const char PS_BYTES[] = "synthetic pixel shader bytes (stand-in for DXBC)";

static size_t put_entry(uint8_t *b, size_t off, uint64_t key, uint32_t stage, uint32_t rl, uint8_t fill)
{
    p64(b + off, key);
    p32(b + off + 8, stage);
    p32(b + off + 12, rl);
    for (uint32_t i = 0; i < rl; i++)
        b[off + 16 + i] = fill;
    b[off + 16] = (uint8_t)rl;
    b[off + 17] = (uint8_t)(rl >> 8);
    return off + 16 + rl;                      /* rl is a multiple of 0x40: already 8-aligned */
}

static void shc_seal(uint8_t *b, uint32_t count, size_t len)
{
    memset(b, 0, AGX_SHC_HDR);
    memcpy(b, "AGXSHC01", 8);
    p32(b + 8, 1);
    p32(b + 0x0c, count);
    p32(b + 0x10, (uint32_t)len);
    p32(b + 0x14, agx_shc_crc32(b + AGX_SHC_HDR, len - AGX_SHC_HDR));
}

static uint8_t *synth_cache(size_t *len)
{
    uint8_t *b = calloc(1, 4096);
    size_t off = AGX_SHC_HDR;

    off = put_entry(b, off, agx_shader_key(VS_BYTES, sizeof VS_BYTES), AGX_SHC_STAGE_VERTEX, 0x140, 0xc1);
    off = put_entry(b, off, agx_shader_key(PS_BYTES, sizeof PS_BYTES), AGX_SHC_STAGE_FRAGMENT, 0x140, 0xc2);
    off = put_entry(b, off, 0x1234567890abcdefull, AGX_SHC_STAGE_FRAGMENT, 0x80, 0xc3);      /* a record of another size */
    shc_seal(b, 3, off);
    *len = off;
    return b;
}

/* ---------- shader cache tests ---------- */
TEST(shader_key_is_fnv1a_64)
{
    CHECK_EQ(agx_shader_key("", 0), 0xcbf29ce484222325ull);
    CHECK_EQ(agx_shader_key("a", 1), 0xaf63dc4c8601ec8cull);
    CHECK_EQ(agx_shader_key("foobar", 6), 0x85944171f73967e8ull);
    CHECK(agx_shader_key("ab", 2) != agx_shader_key("ba", 2));
}

TEST(shc_crc32_is_zlib)
{
    CHECK_EQ(agx_shc_crc32("123456789", 9), 0xcbf43926u);
}

TEST(shc_open_and_find)
{
    size_t len;
    uint8_t *b = synth_cache(&len);
    agx_shader_cache c;
    const uint8_t *rec = NULL;
    uint32_t rl = 0;

    CHECK_EQ(agx_shc_open(&c, b, len), 0);
    CHECK_EQ(c.count, 3);
    CHECK_EQ(agx_shc_find(&c, agx_shader_key(VS_BYTES, sizeof VS_BYTES), AGX_SHC_STAGE_VERTEX, &rec, &rl), 0);
    CHECK_EQ(rl, 0x140);
    CHECK_EQ(rec[5], 0xc1);
    CHECK_EQ(agx_shc_find(&c, agx_shader_key(PS_BYTES, sizeof PS_BYTES), AGX_SHC_STAGE_FRAGMENT, &rec, &rl), 0);
    CHECK_EQ(rec[5], 0xc2);
    /* the key AND the stage must match */
    CHECK(agx_shc_find(&c, agx_shader_key(VS_BYTES, sizeof VS_BYTES), AGX_SHC_STAGE_FRAGMENT, &rec, &rl) != 0);
    CHECK(agx_shc_find(&c, 0xdeadull, AGX_SHC_STAGE_VERTEX, &rec, &rl) != 0);
    CHECK_EQ(agx_shc_find(&c, 0x1234567890abcdefull, AGX_SHC_STAGE_FRAGMENT, &rec, &rl), 0);
    CHECK_EQ(rl, 0x80);
    free(b);
}

TEST(shc_open_refuses_every_damage)
{
    size_t len;
    uint8_t *b = synth_cache(&len), *c = malloc(len + 8);
    agx_shader_cache sc;

    CHECK(agx_shc_open(NULL, b, len) != 0);
    CHECK(agx_shc_open(&sc, NULL, len) != 0);
    CHECK(agx_shc_open(&sc, b, 16) != 0);
    memcpy(c, b, len); c[0] = 'X';                                        /* magic */
    CHECK(agx_shc_open(&sc, c, len) != 0);
    memcpy(c, b, len); p32(c + 8, 2);                                     /* version */
    CHECK(agx_shc_open(&sc, c, len) != 0);
    memcpy(c, b, len); p32(c + 0x10, (uint32_t)len + 8);                  /* total length */
    CHECK(agx_shc_open(&sc, c, len) != 0);
    CHECK(agx_shc_open(&sc, b, len - 8) != 0);                            /* truncated */
    memcpy(c, b, len); c[AGX_SHC_HDR + 100] ^= 1;                         /* crc */
    CHECK(agx_shc_open(&sc, c, len) != 0);
    memcpy(c, b, len); c[0x18] = 1;                                       /* reserved must be zero */
    CHECK(agx_shc_open(&sc, c, len) != 0);
    memcpy(c, b, len); p32(c + AGX_SHC_HDR + 8, 2);                       /* stage 2, crc fixed up */
    p32(c + 0x14, agx_shc_crc32(c + AGX_SHC_HDR, len - AGX_SHC_HDR));
    CHECK(agx_shc_open(&sc, c, len) != 0);
    memcpy(c, b, len); p32(c + AGX_SHC_HDR + 12, 0x142);                  /* record length not a multiple of 0x40 */
    p32(c + 0x14, agx_shc_crc32(c + AGX_SHC_HDR, len - AGX_SHC_HDR));
    CHECK(agx_shc_open(&sc, c, len) != 0);
    memcpy(c, b, len); p32(c + AGX_SHC_HDR + 12, 0x4040);                 /* too long */
    p32(c + 0x14, agx_shc_crc32(c + AGX_SHC_HDR, len - AGX_SHC_HDR));
    CHECK(agx_shc_open(&sc, c, len) != 0);
    memcpy(c, b, len); c[AGX_SHC_HDR + 16] = 0x80;                        /* the record's own size word disagrees */
    p32(c + 0x14, agx_shc_crc32(c + AGX_SHC_HDR, len - AGX_SHC_HDR));
    CHECK(agx_shc_open(&sc, c, len) != 0);
    memcpy(c, b, len); p32(c + 0x0c, 4);                                  /* count beyond the data */
    p32(c + 0x14, agx_shc_crc32(c + AGX_SHC_HDR, len - AGX_SHC_HDR));
    CHECK(agx_shc_open(&sc, c, len) != 0);
    memcpy(c, b, len); p32(c + 0x0c, 2);                                  /* trailing entry not counted */
    p32(c + 0x14, agx_shc_crc32(c + AGX_SHC_HDR, len - AGX_SHC_HDR));
    CHECK(agx_shc_open(&sc, c, len) != 0);
    CHECK_EQ(agx_shc_open(&sc, b, len), 0);
    free(b);
    free(c);
}

TEST(shc_survives_every_single_byte_corruption)
{
    size_t len;
    uint8_t *b = synth_cache(&len), *c = malloc(len);
    agx_shader_cache sc;
    const uint8_t *rec;
    uint32_t rl;

    for (size_t i = 0; i < len; i++) {
        memcpy(c, b, len);
        c[i] ^= 0xff;
        if (agx_shc_open(&sc, c, len) == 0)
            (void)agx_shc_find(&sc, 1, 0, &rec, &rl);       /* an opened cache must be safe to search */
    }
    CHECK(1);
    free(b);
    free(c);
}

/* ---------- the rig: fake kernel, target, vertex buffer, generator, recorded pass ---------- */
typedef struct inputs {
    float clear[4];
    agx_viewport vp;
    int has_scissor;
    agx_rect scissor;
    uint32_t layout, vcount, stride, vb_size, topology;
    uint8_t vtx[AGX_GEN_TPL_VTX_BYTES];
    uint32_t pso;
    int second_draw;
    uint32_t load;
} inputs;

typedef struct rig {
    agx_kmt *k;
    agx_kmt_alloc rt, vb;
    agx_gen *gen;
    agx_cl cl;
    int err;
} rig;

static void default_inputs(inputs *in)
{
    memset(in, 0, sizeof *in);
    in->clear[0] = 0.25f; in->clear[1] = 0.5f; in->clear[2] = 0.75f; in->clear[3] = 1.0f;
    in->vp.w = 64; in->vp.h = 64; in->vp.zmax = 1.0f;
    in->layout = AGX_LAYOUT_COMPRESSED;
    in->vcount = 3;
    in->stride = AGX_GEN_TPL_VTX_STRIDE;
    in->vb_size = AGX_GEN_TPL_VTX_BYTES;
    in->topology = AGX_TOPO_TRIANGLELIST;
    in->pso = 5;
    in->load = AGX_LOAD_CLEAR;
    for (unsigned i = 0; i < sizeof in->vtx; i++)
        in->vtx[i] = (uint8_t)(0x40 + i);
}

static int rig_open(rig *r, const uint8_t *tpl, size_t tpl_len, const agx_shader_cache *cache, uint64_t rt_va, const inputs *in)
{
    void *cpu = NULL;

    memset(r, 0, sizeof *r);
    r->k = agx_kmt_fake_open();
    if (agx_kmt_alloc_buffer_at(r->k, rt_va, AGX_GEN_TPL_RT_SIZE, AGX_ALLOC_KIND_TARGET, 0, NULL, &r->rt) != 0)
        return -1;
    if (agx_kmt_alloc_buffer(r->k, 0x4000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &r->vb) != 0)
        return -1;
    agx_kmt_lock(r->k, &r->vb, &cpu);
    memcpy(cpu, in->vtx, sizeof in->vtx);
    agx_kmt_unlock(r->k, &r->vb);
    r->gen = agx_gen_create(r->k, tpl, tpl_len, cache, &r->err);
    return r->gen ? 0 : -1;
}

static void rig_record(rig *r, const inputs *in)
{
    agx_target rt;
    agx_pipeline_ref pso = { in->pso, 0, 0 };
    agx_vertex_buffer vb = { 0, r->vb.gpu_va, in->vb_size, in->stride };

    memset(&rt, 0, sizeof rt);
    rt.gpu_va = r->rt.gpu_va; rt.size_bytes = r->rt.size; rt.width = rt.height = 64; rt.pitch_bytes = 256;
    rt.format = AGX_FMT_RGBA8_UNORM; rt.resource_id = 7; rt.layout = in->layout;
    agx_cl_init(&r->cl);
    agx_cl_set_pipeline(&r->cl, &pso);
    agx_cl_set_render_target(&r->cl, &rt);
    agx_cl_set_viewport(&r->cl, &in->vp);
    if (in->has_scissor)
        agx_cl_set_scissor(&r->cl, &in->scissor);
    if (in->load == AGX_LOAD_CLEAR)
        agx_cl_clear_rtv(&r->cl, &rt, in->clear);
    agx_cl_set_topology(&r->cl, (agx_topology)in->topology);
    agx_cl_set_vertex_buffer(&r->cl, &vb);
    agx_cl_draw(&r->cl, in->vcount, 1, 0, 0);
    if (in->second_draw)
        agx_cl_draw(&r->cl, in->vcount, 1, 0, 0);
    agx_cl_close(&r->cl);
}

static int rig_gen(rig *r, agx_pass_gpu *out)
{
    agx_ir_pass p;

    CHECK_EQ(agx_cl_get_pass(&r->cl, 0, &p), 0);
    return agx_gen_pass(r->gen, &p, out);
}

static void rig_close(rig *r)
{
    agx_cl_free(&r->cl);
    agx_gen_destroy(r->gen);
    agx_kmt_close(r->k);
}

static int rig_setup(rig *r, const uint8_t *tpl, size_t tl, const agx_shader_cache *cache, const inputs *in)
{
    if (rig_open(r, tpl, tl, cache, RT_VA, in) != 0)
        return -1;
    if (agx_gen_register_pso(r->gen, in->pso, VS_BYTES, sizeof VS_BYTES, PS_BYTES, sizeof PS_BYTES) != 0)
        return -2;
    if (agx_gen_register_buffer(r->gen, &r->vb) != 0)
        return -3;
    rig_record(r, in);
    return 0;
}

/* the plain template at its own VAs (or the render target moved), for comparisons: stage + offsets */
static uint8_t *plain_stage(const uint8_t *tpl, size_t len, uint64_t rt_va, uint32_t off[AGX_GEN_TPL_NSEG], uint64_t dst[AGX_GEN_TPL_NSEG], uint8_t rec[AGX_USER_BLOCK_BYTES])
{
    struct agx_rpl r;
    uint32_t total = 0;
    uint8_t *st;

    CHECK_EQ(agx_rpl_open(&r, tpl, len), 0);
    for (unsigned i = 0; i < AGX_GEN_TPL_NSEG; i++) {
        dst[i] = i == S_RT ? rt_va : T[i].va;
        off[i] = total;
        total += T[i].size;
    }
    st = malloc(total);
    CHECK_EQ(agx_rpl_apply(&r, dst, off, st, rec, NULL), 0);
    return st;
}

/* bytes of the placed segment i as the "GPU" holds them (read through the fake) */
static const uint8_t *placed_mem(rig *r, unsigned i)
{
    const agx_gen_result *res = agx_gen_last(r->gen);
    agx_kmt_alloc a = res->seg[i].alloc;
    void *cpu = NULL;

    if (!a.handle)
        return NULL;
    agx_kmt_lock(r->k, &a, &cpu);
    agx_kmt_unlock(r->k, &a);
    return cpu;
}

static int listed(const agx_gen_result *res, uint64_t va)
{
    for (uint32_t i = 0; i < res->nover; i++)
        if (va >= res->over[i].va && va < res->over[i].va + res->over[i].len)
            return 1;
    return 0;
}

/* compare everything the generator placed with the plain template: returns the number of differing bytes outside the listed overwrites;
 * *diff_total counts all differences, *unlisted_first the VA of the first unlisted one */
static unsigned diff_vs_plain(rig *r, const uint8_t *stage, const uint32_t *off, unsigned *diff_total, uint64_t *unlisted_first)
{
    const agx_gen_result *res = agx_gen_last(r->gen);
    unsigned unlisted = 0;

    *diff_total = 0;
    *unlisted_first = 0;
    for (uint32_t i = 0; i < res->nseg; i++) {
        const uint8_t *m = placed_mem(r, i);

        if (!m)
            continue;
        for (uint32_t k = 0; k < res->seg[i].size; k++)
            if (m[k] != stage[off[i] + k]) {
                (*diff_total)++;
                if (!listed(res, res->seg[i].va + k)) {
                    if (!unlisted++)
                        *unlisted_first = res->seg[i].va + k;
                }
            }
    }
    return unlisted;
}

/* ---------- tests on the synthetic template ---------- */
TEST(gen_create_refuses_unknown_templates)
{
    size_t tl, cl;
    uint8_t *t = synth_template(&tl), *c = synth_cache(&cl), *m = malloc(tl);
    agx_shader_cache sc;
    agx_kmt *k = agx_kmt_fake_open();
    int err = 0;
    agx_gen *g;

    CHECK_EQ(agx_shc_open(&sc, c, cl), 0);
    g = agx_gen_create(k, t, tl, &sc, &err);
    CHECK(g != NULL);
    CHECK_EQ(err, AGX_GEN_OK);
    agx_gen_destroy(g);

    CHECK(agx_gen_create(k, "AGXRPL01 garbage", 16, &sc, &err) == NULL);
    CHECK_EQ(err, AGX_GEN_E_TEMPLATE);
    CHECK(agx_gen_create(NULL, t, tl, &sc, &err) == NULL);
    CHECK_EQ(err, AGX_GEN_E_ARG);
    CHECK(agx_gen_create(k, t, tl, NULL, &err) == NULL);
    CHECK_EQ(err, AGX_GEN_E_ARG);
    memcpy(m, t, tl); p32(m + 0x10, AGX_GEN_TPL_NSEG - 1);              /* one segment short: the container is still valid, the template is not ours */
    CHECK(agx_gen_create(k, m, tl, &sc, &err) == NULL);
    CHECK_EQ(err, AGX_GEN_E_TEMPLATE);
    memcpy(m, t, tl); p64(m + 0x40 + AGX_USER_BLOCK_BYTES + 32 * 3, 0x30000);   /* a segment at another VA */
    CHECK(agx_gen_create(k, m, tl, &sc, &err) == NULL);
    CHECK_EQ(err, AGX_GEN_E_TEMPLATE);
    memcpy(m, t, tl); p64(m + 0x40, 0x20000);                           /* user stream word names another stream */
    CHECK(agx_gen_create(k, m, tl, &sc, &err) == NULL);
    CHECK_EQ(err, AGX_GEN_E_TEMPLATE);
    memcpy(m, t, tl); p32(m + 0x40 + AGX_USER_OFF_TARGET_WIDTH, 128);   /* another target size */
    CHECK(agx_gen_create(k, m, tl, &sc, &err) == NULL);
    CHECK_EQ(err, AGX_GEN_E_TEMPLATE);
    {   /* framing word of the fragment record slot */
        struct agx_rpl r;
        struct agx_rpl_seg s;

        memcpy(m, t, tl);
        agx_rpl_open(&r, m, tl);
        agx_rpl_seg_get(&r, S_USC, &s);
        m[s.data_off + 0x26c0] = 0x41;
        CHECK(agx_gen_create(k, m, tl, &sc, &err) == NULL);
        CHECK_EQ(err, AGX_GEN_E_TEMPLATE);
    }
    agx_kmt_close(k);
    free(t); free(c); free(m);
}

TEST(gen_instantiates_synthetic_template_and_lists_every_overwrite)
{
    size_t tl, cl;
    uint8_t *t = synth_template(&tl), *c = synth_cache(&cl);
    agx_shader_cache sc;
    rig r;
    inputs in;
    agx_pass_gpu out;
    uint32_t off[AGX_GEN_TPL_NSEG];
    uint64_t dst[AGX_GEN_TPL_NSEG];
    uint8_t rec[AGX_USER_BLOCK_BYTES];
    uint8_t *stage;
    const agx_gen_result *res;
    unsigned diff, unlisted;
    uint64_t first;

    default_inputs(&in);
    CHECK_EQ(agx_shc_open(&sc, c, cl), 0);
    CHECK_EQ(rig_setup(&r, t, tl, &sc, &in), 0);
    CHECK_EQ(rig_gen(&r, &out), AGX_GEN_OK);
    res = agx_gen_last(r.gen);
    CHECK_EQ(res->nseg, AGX_GEN_TPL_NSEG);
    CHECK_EQ(res->nover, 7 + 0);                                   /* vertex, fs, vs, clear x2, viewport x2 */
    CHECK_EQ(res->seg[S_RT].alloc.handle, 0);                      /* the render target is not ours */
    CHECK_EQ(agx_kmt_fake_live_allocs(r.k), 2 + (AGX_GEN_TPL_NSEG - 1));   /* the app's RT and vertex buffer + one allocation per template segment */
    for (unsigned i = 0; i < AGX_GEN_TPL_NSEG; i++) {
        CHECK_EQ(res->seg[i].va, T[i].va);
        if (i != S_RT)
            CHECK_EQ(res->seg[i].alloc.gpu_va, T[i].va);
    }
    stage = plain_stage(t, tl, RT_VA, off, dst, rec);
    unlisted = diff_vs_plain(&r, stage, off, &diff, &first);
    CHECK_EQ(unlisted, 0);                                         /* every byte that differs from the template is in a listed range */
    CHECK(diff > 100);                                             /* the inputs were written (the template holds a pattern) */

    /* the written values */
    {
        const uint8_t *m;
        uint8_t fs[0x140], vs[0x140];

        memset(fs, 0xc2, sizeof fs); fs[0] = 0x40; fs[1] = 0x01;
        memset(vs, 0xc1, sizeof vs); vs[0] = 0x40; vs[1] = 0x01;
        m = placed_mem(&r, S_CONST);
        CHECK_MEM(m, in.vtx, AGX_GEN_TPL_VTX_BYTES);
        CHECK_EQ(m[AGX_GEN_TPL_VTX_BYTES] , stage[off[S_CONST] + AGX_GEN_TPL_VTX_BYTES]);     /* the byte after the vertices is the template's */
        m = placed_mem(&r, S_USC);
        CHECK_MEM(m + 0x26c0, fs, sizeof fs);
        CHECK_MEM(m + 0x2880, vs, sizeof vs);
        m = placed_mem(&r, S_ATTACH);
        CHECK_EQ(g32(m + 0x170), 0x3e800000u);                     /* 0.25f */
        CHECK_EQ(g32(m + 0x174), 0x3f000000u);                     /* 0.5f */
        CHECK_EQ(g32(m + 0x178), 0x3f400000u);                     /* 0.75f */
        CHECK_EQ(g32(m + 0x17c), 0x3f800000u);                     /* 1.0f */
        CHECK_MEM(m + 0x470, m + 0x170, 16);                       /* both sets */
        m = placed_mem(&r, S_CTXSW);
        CHECK_EQ(g32(m + 0x1e80), 0x3000u);                        /* header untouched */
        CHECK_EQ(g32(m + 0x1e84), 0x80000001u);                    /* region clip x: tiles 0..1 */
        CHECK_EQ(g32(m + 0x1e88), 0x00000001u);
        CHECK_EQ(g32(m + 0x1e90), 0x42000000u);                    /* tx = 32.0 */
        CHECK_EQ(g32(m + 0x1e94), 0x42000000u);                    /* sx = 32.0 */
        CHECK_EQ(g32(m + 0x1e98), 0x42000000u);                    /* ty */
        CHECK_EQ(g32(m + 0x1e9c), 0xc2000000u);                    /* sy = -32.0 */
        CHECK_EQ(g32(m + 0x1ea0), 0x00000000u);                    /* tz = znear */
        CHECK_EQ(g32(m + 0x1ea4), 0x3f800000u);                    /* sz = zfar - znear */
    }
    /* the ABI inputs */
    CHECK_EQ(out.vdm_stream.va, T[S_STREAM].va);
    CHECK_EQ(out.vdm_stream.size, 0x8000);
    CHECK_EQ(out.state.va, T[S_STATE].va);
    CHECK_EQ(out.shaders.va, T[S_USC].va);
    CHECK_EQ(out.shaders.size, 0x10000);
    CHECK_EQ(out.utile_w, 32);
    CHECK_MEM(out.user, rec, AGX_USER_BLOCK_BYTES);                // identity placement: the relocated user block equals the plain one
    CHECK_EQ(g64(out.user + 0x3b0), T[16].va);

    /* the whole record validates against the v2 validator */
    {
        uint8_t blob[AGX_SUBMIT_SIZE(1)];
        size_t sz = 0;
        agx_submit_limits lim = { 0, 1ull << 44, USC_BASE, 1, AGX_SUBMIT_SIZE(1), 0 };

        agx_gen_release(r.gen);
        CHECK_EQ(agx_kmt_fake_live_allocs(r.k), 2);                // released: only the app's RT and vertex buffer remain
        CHECK_EQ(agx_submit_from_cl(&r.cl, agx_gen_pass, r.gen, USC_BASE, blob, sizeof blob, &sz, NULL), 0);
        CHECK_EQ(sz, AGX_SUBMIT_SIZE(1));
        CHECK_EQ(agx_submit_validate(blob, sz, &lim), AGX_SUBMIT_OK);
    }
    free(stage);
    rig_close(&r);
    free(t); free(c);
}

TEST(gen_moves_the_render_target_and_every_site_follows)
{
    size_t tl, cl;
    uint8_t *t = synth_template(&tl), *c = synth_cache(&cl);
    agx_shader_cache sc;
    rig r;
    inputs in;
    agx_pass_gpu out;
    const uint64_t new_rt = 0x20000080000ull;       /* 16 KiB aligned, not a template VA */
    uint32_t off[AGX_GEN_TPL_NSEG];
    uint64_t dst[AGX_GEN_TPL_NSEG];
    uint8_t rec[AGX_USER_BLOCK_BYTES], *stage;
    unsigned diff, unlisted;
    uint64_t first, w;

    default_inputs(&in);
    CHECK_EQ(agx_shc_open(&sc, c, cl), 0);
    memset(&r, 0, sizeof r);
    CHECK_EQ(rig_open(&r, t, tl, &sc, new_rt, &in), 0);
    CHECK_EQ(agx_gen_register_pso(r.gen, in.pso, VS_BYTES, sizeof VS_BYTES, PS_BYTES, sizeof PS_BYTES), 0);
    CHECK_EQ(agx_gen_register_buffer(r.gen, &r.vb), 0);
    rig_record(&r, &in);
    CHECK_EQ(rig_gen(&r, &out), AGX_GEN_OK);
    CHECK_EQ(agx_gen_last(r.gen)->seg[S_RT].va, new_rt);
    w = g64(placed_mem(&r, S_ATTACH) + 0x28);
    CHECK_EQ((w & 0xffffffffffull) << 4, new_rt);                 /* the sh4 site follows */
    CHECK_EQ(w >> 40, 0xab);                                      /* the bits above the address are kept */
    stage = plain_stage(t, tl, new_rt, off, dst, rec);            /* the plain template with the moved target gives the same memory except the listed inputs */
    unlisted = diff_vs_plain(&r, stage, off, &diff, &first);
    CHECK_EQ(unlisted, 0);
    free(stage);
    rig_close(&r);
    free(t); free(c);
}

TEST(gen_unknown_shader_hash_is_refused_cleanly)
{
    size_t tl, cl;
    uint8_t *t = synth_template(&tl), *c = synth_cache(&cl);
    agx_shader_cache sc;
    rig r;
    inputs in;
    agx_pass_gpu out;
    const uint32_t live_before = 2;

    default_inputs(&in);
    CHECK_EQ(agx_shc_open(&sc, c, cl), 0);
    CHECK_EQ(rig_open(&r, t, tl, &sc, RT_VA, &in), 0);
    /* registration: the vertex shader, then the pixel shader, are looked up by the hash of their bytes */
    CHECK_EQ(agx_gen_register_pso(r.gen, 5, "some other vertex shader", 24, PS_BYTES, sizeof PS_BYTES), AGX_GEN_E_SHADER_UNKNOWN);
    CHECK(strstr(agx_gen_reason(r.gen), "vertex shader") != NULL);
    CHECK_EQ(agx_gen_register_pso(r.gen, 5, VS_BYTES, sizeof VS_BYTES, "some other pixel shader", 23), AGX_GEN_E_SHADER_UNKNOWN);
    CHECK(strstr(agx_gen_reason(r.gen), "pixel shader") != NULL);
    CHECK_EQ(agx_gen_register_pso(r.gen, 5, PS_BYTES, sizeof PS_BYTES, VS_BYTES, sizeof VS_BYTES), AGX_GEN_E_SHADER_UNKNOWN);   /* swapped stages */
    CHECK_EQ(agx_gen_register_pso(r.gen, 0, VS_BYTES, sizeof VS_BYTES, PS_BYTES, sizeof PS_BYTES), AGX_GEN_E_ARG);
    CHECK_EQ(agx_gen_register_pso(r.gen, 5, NULL, 0, PS_BYTES, sizeof PS_BYTES), AGX_GEN_E_ARG);
    CHECK_EQ(agx_gen_register_buffer(r.gen, &r.vb), 0);
    rig_record(&r, &in);
    /* nothing was registered: the pass is refused as an unregistered pipeline, and nothing was placed */
    CHECK_EQ(rig_gen(&r, &out), AGX_GEN_E_PSO);
    CHECK_EQ(agx_kmt_fake_live_allocs(r.k), live_before);
    CHECK_EQ(agx_gen_last(r.gen)->nseg, 0);
    /* a cached record of the wrong size */
    CHECK_EQ(agx_gen_register_pso(r.gen, 5, VS_BYTES, sizeof VS_BYTES, PS_BYTES, sizeof PS_BYTES), 0);
    CHECK_EQ(rig_gen(&r, &out), AGX_GEN_OK);
    agx_gen_release(r.gen);
    rig_close(&r);
    free(t); free(c);
}

TEST(gen_cached_record_of_another_size_is_refused)
{
    size_t tl, cl;
    uint8_t *t = synth_template(&tl), *c = synth_cache(&cl);
    agx_shader_cache sc;
    rig r;
    inputs in;
    agx_pass_gpu out;

    /* the cache entry 0x1234567890abcdef (fragment, 0x80 bytes): register a pixel shader whose key is that */
    default_inputs(&in);
    CHECK_EQ(agx_shc_open(&sc, c, cl), 0);
    {
        /* build a second cache where the pixel shader key maps to a 0x80-byte record */
        uint8_t *b = calloc(1, 4096);
        size_t off = AGX_SHC_HDR;
        agx_shader_cache sc2;

        off = put_entry(b, off, agx_shader_key(VS_BYTES, sizeof VS_BYTES), AGX_SHC_STAGE_VERTEX, 0x140, 0xc1);
        off = put_entry(b, off, agx_shader_key(PS_BYTES, sizeof PS_BYTES), AGX_SHC_STAGE_FRAGMENT, 0x80, 0xc2);
        shc_seal(b, 2, off);
        CHECK_EQ(agx_shc_open(&sc2, b, off), 0);
        CHECK_EQ(rig_setup(&r, t, tl, &sc2, &in), 0);
        CHECK_EQ(rig_gen(&r, &out), AGX_GEN_E_SHADER_SIZE);
        CHECK_EQ(agx_gen_last(r.gen)->nseg, 0);
        CHECK_EQ(agx_kmt_fake_live_allocs(r.k), 2);
        rig_close(&r);
        free(b);
    }
    free(t); free(c);
}

typedef void (*tweak_fn)(inputs *);
static int refused_with(tweak_fn tweak, int want, const char *needle)
{
    size_t tl, cl;
    uint8_t *t = synth_template(&tl), *c = synth_cache(&cl);
    agx_shader_cache sc;
    rig r;
    inputs in;
    agx_pass_gpu out;
    int rc, ok;

    default_inputs(&in);
    tweak(&in);
    if (agx_shc_open(&sc, c, cl) != 0 || rig_setup(&r, t, tl, &sc, &in) != 0)
        return -1000;
    rc = rig_gen(&r, &out);
    ok = rc == want && (!needle || strstr(agx_gen_reason(r.gen), needle)) && agx_gen_last(r.gen)->nseg == 0 && agx_kmt_fake_live_allocs(r.k) == 2;
    rig_close(&r);
    free(t); free(c);
    return ok ? 0 : rc ? rc : -1;
}

static void tw_layout(inputs *in) { in->layout = AGX_LAYOUT_LINEAR; }
static void tw_load(inputs *in) { in->load = AGX_LOAD_LOAD; }
static void tw_vcount(inputs *in) { in->vcount = 6; }
static void tw_stride(inputs *in) { in->stride = 32; }
static void tw_vbsize(inputs *in) { in->vb_size = 96; }
static void tw_topo(inputs *in) { in->topology = AGX_TOPO_TRIANGLESTRIP; }
static void tw_two_draws(inputs *in) { in->second_draw = 1; }
static void tw_vp_unaligned(inputs *in) { in->vp.w = 48; }
static void tw_vp_empty(inputs *in) { in->vp.x = 100; }
static void tw_vp_nan(inputs *in) { in->vp.w = 0.0f; }
static void tw_scissor(inputs *in) { in->has_scissor = 1; in->scissor.right = 32; in->scissor.bottom = 64; }

TEST(gen_refuses_what_the_template_cannot_express)
{
    CHECK_EQ(refused_with(tw_layout, AGX_GEN_E_UNSUPPORTED, "compressed"), 0);
    CHECK_EQ(refused_with(tw_load, AGX_GEN_E_UNSUPPORTED, "clears"), 0);
    CHECK_EQ(refused_with(tw_vcount, AGX_GEN_E_UNSUPPORTED, "triangle list"), 0);
    CHECK_EQ(refused_with(tw_stride, AGX_GEN_E_UNSUPPORTED, "stride"), 0);
    CHECK_EQ(refused_with(tw_vbsize, AGX_GEN_E_UNSUPPORTED, "stride"), 0);
    CHECK_EQ(refused_with(tw_topo, AGX_GEN_E_UNSUPPORTED, "triangle list"), 0);
    CHECK_EQ(refused_with(tw_two_draws, AGX_GEN_E_UNSUPPORTED, "one draw"), 0);
    CHECK_EQ(refused_with(tw_vp_unaligned, AGX_GEN_E_UNSUPPORTED, "32-pixel"), 0);
    CHECK_EQ(refused_with(tw_vp_empty, AGX_GEN_E_UNSUPPORTED, "intersect"), 0);
    CHECK_EQ(refused_with(tw_vp_nan, AGX_GEN_E_UNSUPPORTED, "empty viewport"), 0);
    CHECK_EQ(refused_with(tw_scissor, AGX_GEN_E_UNSUPPORTED, "scissor"), 0);
}

TEST(gen_target_must_match_the_template)
{
    size_t tl, cl;
    uint8_t *t = synth_template(&tl), *c = synth_cache(&cl);
    agx_shader_cache sc;
    rig r;
    inputs in;
    agx_ir_pass p;
    agx_pass_gpu out;

    default_inputs(&in);
    CHECK_EQ(agx_shc_open(&sc, c, cl), 0);
    CHECK_EQ(rig_setup(&r, t, tl, &sc, &in), 0);
    CHECK_EQ(agx_cl_get_pass(&r.cl, 0, &p), 0);
    p.target.width = 128;
    CHECK_EQ(agx_gen_pass(r.gen, &p, &out), AGX_GEN_E_UNSUPPORTED);
    p.target.width = 64; p.target.height = 32;
    CHECK_EQ(agx_gen_pass(r.gen, &p, &out), AGX_GEN_E_UNSUPPORTED);
    p.target.height = 64; p.target.format = 99;
    CHECK_EQ(agx_gen_pass(r.gen, &p, &out), AGX_GEN_E_UNSUPPORTED);
    p.target.format = AGX_FMT_RGBA8_UNORM; p.target.gpu_va += 0x1000;                       /* not 16 KiB aligned */
    CHECK_EQ(agx_gen_pass(r.gen, &p, &out), AGX_GEN_E_UNSUPPORTED);
    p.target.gpu_va -= 0x1000; p.target.size_bytes = 0x4000;                                /* data plane only */
    CHECK_EQ(agx_gen_pass(r.gen, &p, &out), AGX_GEN_E_UNSUPPORTED);
    CHECK(strstr(agx_gen_reason(r.gen), "0x8000") != NULL);
    p.target.size_bytes = 0x8000;
    CHECK_EQ(agx_gen_pass(r.gen, &p, &out), AGX_GEN_OK);
    CHECK_EQ(agx_gen_reason(r.gen)[0], 0);                                                    /* the reason is cleared by a success */
    agx_gen_release(r.gen);
    rig_close(&r);
    free(t); free(c);
}

TEST(gen_vertex_buffer_must_be_registered_and_readable)
{
    size_t tl, cl;
    uint8_t *t = synth_template(&tl), *c = synth_cache(&cl);
    agx_shader_cache sc;
    rig r;
    inputs in;
    agx_ir_pass p;
    agx_pass_gpu out;

    default_inputs(&in);
    CHECK_EQ(agx_shc_open(&sc, c, cl), 0);
    CHECK_EQ(rig_open(&r, t, tl, &sc, RT_VA, &in), 0);
    CHECK_EQ(agx_gen_register_pso(r.gen, in.pso, VS_BYTES, sizeof VS_BYTES, PS_BYTES, sizeof PS_BYTES), 0);
    rig_record(&r, &in);
    CHECK_EQ(rig_gen(&r, &out), AGX_GEN_E_BUFFER);                          /* not registered */
    CHECK_EQ(agx_gen_register_buffer(r.gen, &r.vb), 0);
    CHECK_EQ(agx_cl_get_pass(&r.cl, 0, &p), 0);
    p.vb.gpu_va += 0x4000 - 0x40;                                           /* the 144 bytes run past the end of the allocation */
    CHECK_EQ(agx_gen_pass(r.gen, &p, &out), AGX_GEN_E_BUFFER);
    p.vb.gpu_va = r.vb.gpu_va;
    CHECK_EQ(agx_gen_pass(r.gen, &p, &out), AGX_GEN_OK);
    CHECK_EQ(agx_gen_register_buffer(r.gen, NULL), AGX_GEN_E_ARG);
    agx_gen_release(r.gen);
    rig_close(&r);
    free(t); free(c);
}

TEST(gen_places_one_pass_per_submit_until_released)
{
    size_t tl, cl;
    uint8_t *t = synth_template(&tl), *c = synth_cache(&cl);
    agx_shader_cache sc;
    rig r;
    inputs in;
    agx_pass_gpu out;

    default_inputs(&in);
    CHECK_EQ(agx_shc_open(&sc, c, cl), 0);
    CHECK_EQ(rig_setup(&r, t, tl, &sc, &in), 0);
    CHECK_EQ(rig_gen(&r, &out), AGX_GEN_OK);
    CHECK_EQ(rig_gen(&r, &out), AGX_GEN_E_BUSY);
    CHECK(strstr(agx_gen_reason(r.gen), "release") != NULL);
    CHECK_EQ(agx_kmt_fake_live_allocs(r.k), 2 + AGX_GEN_TPL_NSEG - 1);      /* the refused call changed nothing */
    agx_gen_release(r.gen);
    agx_gen_release(r.gen);                                                 /* idempotent */
    CHECK_EQ(rig_gen(&r, &out), AGX_GEN_OK);
    rig_close(&r);                                                          /* destroy releases */
    free(t); free(c);
}

TEST(gen_kernel_failure_midway_rolls_everything_back)
{
    size_t tl, cl;
    uint8_t *t = synth_template(&tl), *c = synth_cache(&cl);
    agx_shader_cache sc;
    rig r;
    inputs in;
    agx_pass_gpu out;
    agx_kmt_alloc blocker;

    default_inputs(&in);
    CHECK_EQ(agx_shc_open(&sc, c, cl), 0);
    CHECK_EQ(rig_setup(&r, t, tl, &sc, &in), 0);
    /* someone holds a page in the middle of the scissor segment: that allocation fails after fifteen others succeeded */
    CHECK_EQ(agx_kmt_alloc_buffer_at(r.k, T[16].va + 0x8000, 0x4000, AGX_ALLOC_KIND_BUFFER, 0, NULL, &blocker), 0);
    CHECK_EQ(agx_kmt_fake_live_allocs(r.k), 3);
    CHECK_EQ(rig_gen(&r, &out), AGX_GEN_E_KMT);
    CHECK_EQ(agx_kmt_fake_live_allocs(r.k), 3);                             /* all rolled back */
    CHECK_EQ(agx_gen_last(r.gen)->nseg, 0);
    CHECK(strstr(agx_gen_reason(r.gen), "released") != NULL);
    CHECK_EQ(agx_kmt_free(r.k, &blocker), 0);
    CHECK_EQ(rig_gen(&r, &out), AGX_GEN_OK);                                /* and the generator is usable again */
    rig_close(&r);
    free(t); free(c);
}

TEST(gen_viewport_inside_the_target_changes_only_the_viewport_words)
{
    size_t tl, cl;
    uint8_t *t = synth_template(&tl), *c = synth_cache(&cl);
    agx_shader_cache sc;
    rig r;
    inputs in;
    agx_pass_gpu out;
    const uint8_t *m;

    default_inputs(&in);
    in.vp.x = 32; in.vp.y = 0; in.vp.w = 32; in.vp.h = 64; in.vp.zmin = 0.25f; in.vp.zmax = 0.75f;      /* the right half, tile aligned */
    CHECK_EQ(agx_shc_open(&sc, c, cl), 0);
    CHECK_EQ(rig_setup(&r, t, tl, &sc, &in), 0);
    CHECK_EQ(rig_gen(&r, &out), AGX_GEN_OK);
    m = placed_mem(&r, S_CTXSW);
    CHECK_EQ(g32(m + 0x1e84), 0x80010001u);        /* min_x 1, max_x 1 */
    CHECK_EQ(g32(m + 0x1e88), 0x00000001u);        /* min_y 0, max_y 1 */
    CHECK_EQ(g32(m + 0x1e90), 0x42400000u);        /* tx = 32 + 16 = 48.0 */
    CHECK_EQ(g32(m + 0x1e94), 0x41800000u);        /* sx = 16.0 */
    CHECK_EQ(g32(m + 0x1e98), 0x42000000u);        /* ty = 32.0 */
    CHECK_EQ(g32(m + 0x1e9c), 0xc2000000u);        /* sy = -32.0 */
    CHECK_EQ(g32(m + 0x1ea0), 0x3e800000u);        /* tz = 0.25 */
    CHECK_EQ(g32(m + 0x1ea4), 0x3f000000u);        /* sz = 0.5 */
    agx_gen_release(r.gen);
    rig_close(&r);
    free(t); free(c);
}

TEST(gen_ir_pass_carries_the_state_in_force_at_the_draw)
{
    agx_cl cl;
    agx_target rt;
    agx_ir_pass p;
    agx_viewport vp = { 1, 2, 3, 4, 0.5f, 0.75f };
    agx_rect sc = { 1, 2, 3, 4 };
    agx_vertex_buffer vb = { 0, 0x1000, 144, 48 };
    float red[4] = { 1, 0, 0, 1 };

    memset(&rt, 0, sizeof rt);
    rt.gpu_va = 0x40000; rt.size_bytes = 0x8000; rt.width = rt.height = 64; rt.pitch_bytes = 256; rt.format = AGX_FMT_RGBA8_UNORM; rt.resource_id = 1;
    rt.layout = AGX_LAYOUT_COMPRESSED;
    agx_cl_init(&cl);
    agx_cl_set_render_target(&cl, &rt);
    agx_cl_set_viewport(&cl, &vp);
    agx_cl_set_scissor(&cl, &sc);
    agx_cl_set_vertex_buffer(&cl, &vb);
    agx_cl_set_topology(&cl, AGX_TOPO_TRIANGLESTRIP);
    agx_cl_clear_rtv(&cl, &rt, red);
    agx_cl_draw(&cl, 5, 2, 1, 3);
    agx_cl_close(&cl);
    CHECK_EQ(agx_cl_get_pass(&cl, 0, &p), 0);
    CHECK_EQ(p.has_viewport, 1);
    CHECK_EQ(p.viewport.w, 3.0f);
    CHECK_EQ(p.has_scissor, 1);
    CHECK_EQ(p.scissor.bottom, 4);
    CHECK_EQ(p.has_vb, 1);
    CHECK_EQ(p.vb.stride_bytes, 48);
    CHECK_EQ(p.has_topology, 1);
    CHECK_EQ(p.topology, AGX_TOPO_TRIANGLESTRIP);
    CHECK_EQ(p.draw.vertex_count, 5);
    CHECK_EQ(p.draw.instance_count, 2);
    CHECK_EQ(p.draw.first_vertex, 1);
    CHECK_EQ(p.draw.first_instance, 3);
    CHECK_EQ(p.target.layout, AGX_LAYOUT_COMPRESSED);
    CHECK_EQ(p.has_pipeline, 0);
    agx_cl_free(&cl);
}

TEST(gen_layout_change_of_the_target_ends_the_pass)
{
    agx_cl cl;
    agx_target rt;
    float c[4] = { 0, 0, 0, 1 };

    memset(&rt, 0, sizeof rt);
    rt.gpu_va = 0x40000; rt.size_bytes = 0x8000; rt.width = rt.height = 64; rt.pitch_bytes = 256; rt.format = AGX_FMT_RGBA8_UNORM; rt.resource_id = 1;
    agx_cl_init(&cl);
    agx_cl_set_render_target(&cl, &rt);
    agx_cl_clear_rtv(&cl, &rt, c);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    rt.layout = AGX_LAYOUT_COMPRESSED;               /* same address, other layout: not the same target */
    agx_cl_set_render_target(&cl, &rt);
    agx_cl_draw(&cl, 3, 1, 0, 0);
    agx_cl_close(&cl);
    CHECK_EQ(agx_cl_pass_count(&cl), 2);
    agx_cl_free(&cl);
}

/* ---------- the real template (skips when the data is absent) ---------- */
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
    b = malloc((size_t)n);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(b);
        return NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return b;
}

static const char *envp(const char *name, const char *dflt)
{
    const char *v = getenv(name);

    return v && *v ? v : dflt;
}

/* the scene of s2_r6_both_own as D3D12-side inputs: 64x64 target, clear to (0, 0, 0, 1), viewport 64x64, three vertices of stride 48 (pos4 col4 uv2 pad2) */
static const float s2_vertices[36] = {
    -0.800000011920929f, -0.800000011920929f, 0.5f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f,
    0.800000011920929f, -0.800000011920929f, 0.5f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f,
    0.0f, 0.800000011920929f, 0.5f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0.5f, 0.0f, 0.0f, 0.0f,
};

TEST(gen_real_template_at_its_own_vas_is_byte_identical_to_the_set)
{
    const char *tp = envp("AGXUMD_TEMPLATE", "./scratch/agxgen/s2/s2_r6_both_own.rpl");
    const char *cp = envp("AGXUMD_SHCACHE", "build/shcache_tri.bin");
    const char *vsp = "data/bridge_tri.vs.hlsl", *psp = "data/bridge_tri.ps.hlsl";
    size_t tl = 0, cl = 0, vl = 0, pl = 0;
    uint8_t *t = slurp(tp, &tl), *c = slurp(cp, &cl), *vs = slurp(vsp, &vl), *ps = slurp(psp, &pl);
    agx_shader_cache sc;
    rig r;
    inputs in;
    agx_pass_gpu out;
    uint32_t off[AGX_GEN_TPL_NSEG];
    uint64_t dst[AGX_GEN_TPL_NSEG];
    uint8_t rec[AGX_USER_BLOCK_BYTES], *stage;
    unsigned diff, unlisted, nbytes = 0;
    uint64_t first;
    const agx_gen_result *res;

    if (!t || !c || !vs || !ps) {
        agx_skip(!t ? "template s2_r6_both_own.rpl not readable (AGXUMD_TEMPLATE)" : !c ? "shader cache build/shcache_tri.bin absent (make shcache needs ./scratch/agx3c-build/s2/pair_*.rec.bin)" : "bridge HLSL files missing");
        goto out;
    }
    CHECK_EQ(agx_shc_open(&sc, c, cl), 0);
    default_inputs(&in);
    memcpy(in.vtx, s2_vertices, sizeof in.vtx);
    in.clear[0] = in.clear[1] = in.clear[2] = 0.0f; in.clear[3] = 1.0f;
    memset(&r, 0, sizeof r);
    CHECK_EQ(rig_open(&r, t, tl, &sc, RT_VA, &in), 0);
    CHECK_EQ(agx_gen_register_pso(r.gen, in.pso, vs, vl, ps, pl), 0);       /* the key is the hash of the HLSL stand-in bytes */
    CHECK_EQ(agx_gen_register_buffer(r.gen, &r.vb), 0);
    rig_record(&r, &in);
    CHECK_EQ(rig_gen(&r, &out), AGX_GEN_OK);
    res = agx_gen_last(r.gen);
    CHECK_EQ(res->reloc_unresolved, 0);
    CHECK_EQ(res->reloc_sites, 66);                                         /* the set lists 66 relocation sites */
    stage = plain_stage(t, tl, RT_VA, off, dst, rec);
    for (uint32_t i = 0; i < res->nseg; i++) {
        const uint8_t *m = placed_mem(&r, i);

        if (!m)
            continue;
        for (uint32_t k = 0; k < res->seg[i].size; k++)
            nbytes += m[k] != stage[off[i] + k];
    }
    CHECK_EQ(nbytes, 0);                                                    /* byte-identical staged memory, every segment but the target */
    unlisted = diff_vs_plain(&r, stage, off, &diff, &first);
    CHECK_EQ(unlisted, 0);
    CHECK_EQ(diff, 0);
    CHECK_MEM(out.user, rec, AGX_USER_BLOCK_BYTES);
    CHECK_EQ(res->nover, 7);
    {
        uint8_t blob[AGX_SUBMIT_SIZE(1)];
        size_t sz = 0;
        agx_submit_limits lim = { 0, 1ull << 44, USC_BASE, 1, AGX_SUBMIT_SIZE(1), 0 };

        agx_gen_release(r.gen);
        CHECK_EQ(agx_submit_from_cl(&r.cl, agx_gen_pass, r.gen, USC_BASE, blob, sizeof blob, &sz, NULL), 0);
        CHECK_EQ(agx_submit_validate(blob, sz, &lim), AGX_SUBMIT_OK);
    }
    free(stage);
    rig_close(&r);
out:
    free(t); free(c); free(vs); free(ps);
}

TEST(gen_real_template_other_inputs_differ_only_in_listed_bytes)
{
    const char *tp = envp("AGXUMD_TEMPLATE", "./scratch/agxgen/s2/s2_r6_both_own.rpl");
    const char *cp = envp("AGXUMD_SHCACHE", "build/shcache_tri.bin");
    size_t tl = 0, cl = 0, vl = 0, pl = 0;
    uint8_t *t = slurp(tp, &tl), *c = slurp(cp, &cl), *vs = slurp("data/bridge_tri.vs.hlsl", &vl), *ps = slurp("data/bridge_tri.ps.hlsl", &pl);
    agx_shader_cache sc;
    rig r;
    inputs in;
    agx_pass_gpu out;
    uint32_t off[AGX_GEN_TPL_NSEG];
    uint64_t dst[AGX_GEN_TPL_NSEG];
    uint8_t rec[AGX_USER_BLOCK_BYTES], *stage;
    unsigned diff, unlisted;
    uint64_t first;

    if (!t || !c || !vs || !ps) {
        agx_skip("template or shader cache absent (see the other gen_real_template test)");
        goto out;
    }
    CHECK_EQ(agx_shc_open(&sc, c, cl), 0);
    default_inputs(&in);                                                    /* other clear colour and vertex bytes, a half viewport */
    in.vp.w = 32;
    memset(&r, 0, sizeof r);
    CHECK_EQ(rig_open(&r, t, tl, &sc, RT_VA, &in), 0);
    CHECK_EQ(agx_gen_register_pso(r.gen, in.pso, vs, vl, ps, pl), 0);
    CHECK_EQ(agx_gen_register_buffer(r.gen, &r.vb), 0);
    rig_record(&r, &in);
    CHECK_EQ(rig_gen(&r, &out), AGX_GEN_OK);
    stage = plain_stage(t, tl, RT_VA, off, dst, rec);
    unlisted = diff_vs_plain(&r, stage, off, &diff, &first);
    CHECK_EQ(unlisted, 0);
    CHECK(diff > 20);
    free(stage);
    rig_close(&r);
out:
    free(t); free(c); free(vs); free(ps);
}

TEST(gen_real_template_unknown_hlsl_is_refused)
{
    const char *cp = envp("AGXUMD_SHCACHE", "build/shcache_tri.bin");
    const char *tp = envp("AGXUMD_TEMPLATE", "./scratch/agxgen/s2/s2_r6_both_own.rpl");
    size_t tl = 0, cl = 0, vl = 0;
    uint8_t *t = slurp(tp, &tl), *c = slurp(cp, &cl), *vs = slurp("data/bridge_tri.vs.hlsl", &vl);
    agx_shader_cache sc;
    agx_kmt *k = agx_kmt_fake_open();
    agx_gen *g;
    int err = 0;

    if (!t || !c || !vs) {
        agx_skip("template or shader cache absent");
        goto out;
    }
    CHECK_EQ(agx_shc_open(&sc, c, cl), 0);
    g = agx_gen_create(k, t, tl, &sc, &err);
    CHECK(g != NULL);
    vs[10] ^= 1;                                                            /* one changed byte: another key */
    CHECK_EQ(agx_gen_register_pso(g, 1, vs, vl, vs, vl), AGX_GEN_E_SHADER_UNKNOWN);
    agx_gen_destroy(g);
out:
    agx_kmt_close(k);
    free(t); free(c); free(vs);
}
