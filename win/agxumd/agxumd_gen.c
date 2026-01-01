// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_gen.c - pass generator v0, a template instantiator (see agxumd_gen.h: NOT the ported generator).
 *
 * Links the core's agx_render_replay.c unchanged (agx_rpl_open / agx_rpl_apply do the placement and the relocation); agx_rpl_knobs needs agx_rnd_cfg_set,
 * which this file never calls.
 *
 * Slot table of the one known template s2_r6_both_own (offsets inside the segment named by its VA):
 *   CONST_TABLE  0x10000018000 +0x000        vertex data, 3 x 48 bytes (CONST[0:0x800) is "inline buffer data of the scene": agxgen BLOBS.md, scene/ctable)
 *   USC_HEAP     0x10000000000 +0x26c0       fragment code record, 0x140 bytes  (the shdr sites of ESL_F name +0x2740 = record + 0x80)
 *                              +0x2880       vertex code record, 0x140 bytes    (the shdr site of ESL_V names +0x2900 = record + 0x80)
 *   ATTACH       0x10000118000 +0x170,+0x470 clear colour, 4 floats, of attachment set 0 and set 1 (agx3_desc.xml AttachSet1.clear_colour at +0x170, sets at +0 / +0x300)
 *   CTXSW        0x000000068000 +0x1e80      PppViewport record (agx3_cmd.xml): +0 header 0x3000, +4 region clip x, +8 region clip y, +0x10 six floats
 * The record offsets inside the USC heap were found by searching the template for the compiler's .rec.bin; the other three by the agxgen build rules.
 */
#include <stdlib.h>
#include <string.h>
#include "agxumd_gen.h"
#include "agx_render_replay.h"

/* ------------------------------------------------------------------------------------------------ */
/* hash, crc, cache                                                                                   */
/* ------------------------------------------------------------------------------------------------ */

uint64_t agx_shader_key(const void *bytes, size_t len)
{
    const uint8_t *b = (const uint8_t *)bytes;
    uint64_t h = 0xcbf29ce484222325ull;

    for (size_t i = 0; i < len; i++) {
        h ^= b[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

uint32_t agx_shc_crc32(const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    uint32_t crc = 0xffffffffu;

    for (size_t i = 0; i < n; i++) {
        crc ^= b[i];
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static uint32_t ld32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t ld64(const uint8_t *p) { return ld32(p) | (uint64_t)ld32(p + 4) << 32; }
static void st32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static void stf(uint8_t *p, double d)
{
    float f = (float)d;
    uint32_t u;

    memcpy(&u, &f, 4);
    st32(p, u);
}

int agx_shc_open(agx_shader_cache *c, const void *img, size_t len)
{
    static const char magic[8] = { 'A', 'G', 'X', 'S', 'H', 'C', '0', '1' };
    const uint8_t *b = (const uint8_t *)img;
    size_t off;

    if (!c || !img || len < AGX_SHC_HDR || len > 0x7fffffffu)
        return -1;
    if (memcmp(b, magic, 8) != 0 || ld32(b + 8) != 1 || ld32(b + 0x10) != len)
        return -1;
    for (int i = 0x18; i < 0x20; i++)
        if (b[i])
            return -1;
    if (agx_shc_crc32(b + AGX_SHC_HDR, len - AGX_SHC_HDR) != ld32(b + 0x14))
        return -1;
    off = AGX_SHC_HDR;
    for (uint32_t i = 0; i < ld32(b + 0x0c); i++) {
        uint32_t stage, rl;

        if (len - off < 16)
            return -1;
        stage = ld32(b + off + 8);
        rl = ld32(b + off + 12);
        if (stage > AGX_SHC_STAGE_FRAGMENT || rl < 0x40 || rl > AGX_SHC_MAX_REC || (rl & 0x3f))
            return -1;
        if (len - off - 16 < rl)
            return -1;
        if ((uint32_t)(b[off + 16] | b[off + 17] << 8) != rl)       /* the record's own size word */
            return -1;
        off += 16 + rl;
        off = (off + 7) & ~(size_t)7;
        if (off > len)
            return -1;
    }
    if (off != len)
        return -1;
    c->img = b;
    c->len = len;
    c->count = ld32(b + 0x0c);
    return 0;
}

int agx_shc_find(const agx_shader_cache *c, uint64_t key, uint32_t stage, const uint8_t **rec, uint32_t *rec_len)
{
    size_t off = AGX_SHC_HDR;

    if (!c || !c->img)
        return -1;
    for (uint32_t i = 0; i < c->count; i++) {
        uint32_t rl = ld32(c->img + off + 12);

        if (ld64(c->img + off) == key && ld32(c->img + off + 8) == stage) {
            if (rec)
                *rec = c->img + off + 16;
            if (rec_len)
                *rec_len = rl;
            return 0;
        }
        off = (off + 16 + rl + 7) & ~(size_t)7;
    }
    return -1;
}

/* ------------------------------------------------------------------------------------------------ */
/* the template                                                                                       */
/* ------------------------------------------------------------------------------------------------ */

static const struct { uint64_t va; uint32_t size, kind; } tpl_segs[AGX_GEN_TPL_NSEG] = {
    { 0x0ull, 0x10000, AGX_RPL_SEG_DATA },            /* VA0 table */
    { 0x18000ull, 0x8000, AGX_RPL_SEG_DATA },         /* STREAM (VDM control stream) */
    { 0x28000ull, 0x8000, AGX_RPL_SEG_ZERO },         /* SCRATCH_LOW0 */
    { 0x38000ull, 0x8000, AGX_RPL_SEG_ZERO },         /* SCRATCH_LOW1 */
    { 0x48000ull, 0x8000, AGX_RPL_SEG_DATA },         /* DRAWREC */
    { 0x58000ull, 0x8000, AGX_RPL_SEG_DATA },         /* STATE */
    { 0x68000ull, 0xc000, AGX_RPL_SEG_DATA },         /* CTXSW */
    { 0x10000000000ull, 0x10000, AGX_RPL_SEG_HEAP },  /* USC_HEAP */
    { 0x10000018000ull, 0x10000, AGX_RPL_SEG_DATA },  /* CONST_TABLE */
    { 0x10000040000ull, 0x10000, AGX_RPL_SEG_DATA },  /* ETAB */
    { AGX_GEN_TPL_RT_VA, AGX_GEN_TPL_RT_SIZE, AGX_RPL_SEG_RT },
    { 0x10000090000ull, 0x70000, AGX_RPL_SEG_HEAP },  /* PIPE_HEAP */
    { 0x10000108000ull, 0x8000, AGX_RPL_SEG_DATA },   /* DESC */
    { 0x10000118000ull, 0x8000, AGX_RPL_SEG_DATA },   /* ATTACH */
    { 0x10000128000ull, 0x8000, AGX_RPL_SEG_DATA },   /* ESL_V */
    { 0x10000138000ull, 0x8000, AGX_RPL_SEG_DATA },   /* ESL_F */
    { 0x10000148000ull, 0x10000, AGX_RPL_SEG_DATA },  /* SCISSOR */
    { 0x10000250000ull, 0x8000, AGX_RPL_SEG_DATA },   /* BIND */
    { 0x10000260000ull, 0x8000, AGX_RPL_SEG_ZERO },
    { 0x10000270000ull, 0x8000, AGX_RPL_SEG_ZERO },
    { 0x10000280000ull, 0x8000, AGX_RPL_SEG_ZERO },
    { 0x10000290000ull, 0x8000, AGX_RPL_SEG_ZERO },
    { 0x100002a0000ull, 0x10000, AGX_RPL_SEG_ZERO },  /* DEPTHBIAS */
};
#define SEG_STREAM 1
#define SEG_STATE 5
#define SEG_CTXSW 6
#define SEG_USC 7
#define SEG_CONST 8
#define SEG_RT 10
#define SEG_ATTACH 13

#define OFF_FS_REC 0x26c0u
#define OFF_VS_REC 0x2880u
#define OFF_CLEAR0 0x170u
#define OFF_CLEAR1 0x470u
#define OFF_VIEWPORT 0x1e80u
#define TPL_W 64u
#define TPL_H 64u

struct pso_entry { uint32_t id; uint64_t vs_key, ps_key; };

struct agx_gen {
    agx_kmt *kmt;
    struct agx_rpl tpl;
    const agx_shader_cache *cache;
    struct pso_entry pso[8];
    uint32_t npso;
    agx_kmt_alloc *buf;                /* CPU-visible allocations the generator can read, grown on demand up to AGX_GEN_MAX_BUFS */
    uint32_t nbuf, bufcap;
    int placed;
    agx_gen_result last;
    char reason[160];
};

static int refuse(agx_gen *g, int code, const char *text)
{
    size_t n = strlen(text);

    if (n >= sizeof g->reason)
        n = sizeof g->reason - 1;
    memcpy(g->reason, text, n);
    g->reason[n] = 0;
    return code;
}

agx_gen *agx_gen_create(agx_kmt *kmt, const void *template_rpl, size_t len, const agx_shader_cache *cache, int *err)
{
    agx_gen *g;
    int dummy;
    const uint8_t *rec;

    if (!err)
        err = &dummy;
    *err = AGX_GEN_E_ARG;
    if (!kmt || !template_rpl || !cache)
        return NULL;
    g = (agx_gen *)calloc(1, sizeof *g);
    if (!g) {
        *err = AGX_GEN_E_NOMEM;
        return NULL;
    }
    *err = AGX_GEN_E_TEMPLATE;
    if (agx_rpl_open(&g->tpl, template_rpl, len) != AGX_OK)
        goto bad;
    if (g->tpl.nseg != AGX_GEN_TPL_NSEG || g->tpl.rec_len != AGX_USER_BLOCK_BYTES)
        goto bad;
    for (unsigned i = 0; i < AGX_GEN_TPL_NSEG; i++) {
        struct agx_rpl_seg s;

        agx_rpl_seg_get(&g->tpl, i, &s);
        if (s.gpu != tpl_segs[i].va || s.size != tpl_segs[i].size || s.kind != tpl_segs[i].kind)
            goto bad;
    }
    /* framing words of the slots, in the unrelocated template (none of them is a relocation site) */
    {
        struct agx_rpl_seg s;
        const uint8_t *d;

        agx_rpl_seg_get(&g->tpl, SEG_USC, &s);
        d = g->tpl.img + s.data_off;
        if (s.data_start != 0 || s.data_len < OFF_VS_REC + AGX_GEN_TPL_REC_BYTES)
            goto bad;
        if ((d[OFF_FS_REC] | d[OFF_FS_REC + 1] << 8) != (int)AGX_GEN_TPL_REC_BYTES || (d[OFF_VS_REC] | d[OFF_VS_REC + 1] << 8) != (int)AGX_GEN_TPL_REC_BYTES)
            goto bad;
        agx_rpl_seg_get(&g->tpl, SEG_CTXSW, &s);
        if (s.data_start != OFF_VIEWPORT || s.data_len < 0x28)
            goto bad;
        d = g->tpl.img + s.data_off;
        if (ld32(d) != 0x3000u)
            goto bad;
        agx_rpl_seg_get(&g->tpl, SEG_CONST, &s);
        if (s.data_start != 0 || s.data_len < AGX_GEN_TPL_VTX_BYTES)
            goto bad;
        agx_rpl_seg_get(&g->tpl, SEG_ATTACH, &s);
        if (s.data_start != 0 || s.data_len < OFF_CLEAR1 + 16)
            goto bad;
    }
    rec = agx_rpl_rec(&g->tpl);
    if (ld64(rec + AGX_USER_OFF_STREAM_VA) != tpl_segs[SEG_STREAM].va || ld32(rec + AGX_USER_OFF_TARGET_WIDTH) != TPL_W ||
        ld32(rec + AGX_USER_OFF_TARGET_HEIGHT) != TPL_H)
        goto bad;
    g->kmt = kmt;
    g->cache = cache;
    *err = AGX_GEN_OK;
    return g;
bad:
    free(g);
    return NULL;
}

void agx_gen_release(agx_gen *g)
{
    if (!g || !g->placed)
        return;
    for (uint32_t i = 0; i < g->last.nseg; i++)
        if (g->last.seg[i].alloc.handle)
            (void)agx_kmt_free_keep(g->kmt, &g->last.seg[i].alloc);
    g->placed = 0;
}

void agx_gen_destroy(agx_gen *g)
{
    if (!g)
        return;
    agx_gen_release(g);
    free(g->buf);
    free(g);
}

const char *agx_gen_reason(const agx_gen *g) { return g ? g->reason : ""; }
const agx_gen_result *agx_gen_last(const agx_gen *g) { return g ? &g->last : NULL; }

int agx_gen_register_pso(agx_gen *g, uint32_t pso_id, const void *vs, size_t vs_len, const void *ps, size_t ps_len)
{
    uint64_t vk, pk;
    uint32_t i;

    if (!g || !pso_id || !vs || !vs_len || !ps || !ps_len)
        return AGX_GEN_E_ARG;
    vk = agx_shader_key(vs, vs_len);
    pk = agx_shader_key(ps, ps_len);
    if (agx_shc_find(g->cache, vk, AGX_SHC_STAGE_VERTEX, NULL, NULL) != 0)
        return refuse(g, AGX_GEN_E_SHADER_UNKNOWN, "vertex shader: hash of the shader bytes is not in the shader cache");
    if (agx_shc_find(g->cache, pk, AGX_SHC_STAGE_FRAGMENT, NULL, NULL) != 0)
        return refuse(g, AGX_GEN_E_SHADER_UNKNOWN, "pixel shader: hash of the shader bytes is not in the shader cache");
    for (i = 0; i < g->npso; i++)
        if (g->pso[i].id == pso_id)
            break;
    if (i == g->npso) {
        if (g->npso == 8)
            return AGX_GEN_E_NOMEM;
        g->npso++;
    }
    g->pso[i].id = pso_id;
    g->pso[i].vs_key = vk;
    g->pso[i].ps_key = pk;
    return AGX_GEN_OK;
}

int agx_gen_register_buffer(agx_gen *g, const agx_kmt_alloc *a)
{
    if (!g || !a || !a->handle)
        return AGX_GEN_E_ARG;
    for (uint32_t i = 0; i < g->nbuf; i++)
        if (g->buf[i].handle == a->handle) {
            g->buf[i] = *a;
            return AGX_GEN_OK;
        }
    if (g->nbuf == g->bufcap) {
        uint32_t ncap = g->bufcap ? g->bufcap * 2u : 64u;
        agx_kmt_alloc *nb;

        if (g->nbuf >= AGX_GEN_MAX_BUFS)
            return AGX_GEN_E_NOMEM;
        if (ncap > AGX_GEN_MAX_BUFS)
            ncap = AGX_GEN_MAX_BUFS;
        nb = (agx_kmt_alloc *)realloc(g->buf, (size_t)ncap * sizeof *nb);
        if (!nb)
            return AGX_GEN_E_NOMEM;
        g->buf = nb;
        g->bufcap = ncap;
    }
    g->buf[g->nbuf++] = *a;
    return AGX_GEN_OK;
}

void agx_gen_unregister_buffer(agx_gen *g, uint64_t handle)
{
    if (!g || !handle)
        return;
    for (uint32_t i = 0; i < g->nbuf; i++)
        if (g->buf[i].handle == handle) {
            g->buf[i] = g->buf[--g->nbuf];
            memset(&g->buf[g->nbuf], 0, sizeof g->buf[g->nbuf]);
            return;
        }
}

int agx_gen_placed(const agx_gen *g) { return g && g->placed; }

/* ------------------------------------------------------------------------------------------------ */
/* one pass                                                                                           */
/* ------------------------------------------------------------------------------------------------ */

static void add_over(agx_gen *g, uint64_t va, uint32_t len, const char *what)
{
    agx_gen_overwrite *o = &g->last.over[g->last.nover++];

    o->va = va;
    o->len = len;
    o->what = what;
}

/* the clip rectangle of the viewport on the render area, in whole pixels (agxgen rules.clip_rect without a scissor; int() truncates toward zero) */
static void clip_rect(const agx_viewport *v, int32_t r[4])
{
    int32_t x0 = (int32_t)v->x, y0 = (int32_t)v->y, x1 = (int32_t)(v->x + v->w), y1 = (int32_t)(v->y + v->h);

    r[0] = x0 < 0 ? 0 : x0;
    r[1] = y0 < 0 ? 0 : y0;
    r[2] = x1 > (int32_t)TPL_W ? (int32_t)TPL_W : x1;
    r[3] = y1 > (int32_t)TPL_H ? (int32_t)TPL_H : y1;
}

static const agx_kmt_alloc *find_buffer(const agx_gen *g, uint64_t va, uint64_t len)
{
    for (uint32_t i = 0; i < g->nbuf; i++)
        if (va >= g->buf[i].gpu_va && va - g->buf[i].gpu_va <= g->buf[i].size && len <= g->buf[i].size - (va - g->buf[i].gpu_va))
            return &g->buf[i];
    return NULL;
}

static void rollback(agx_gen *g)
{
    for (uint32_t i = 0; i < g->last.nseg; i++)
        if (g->last.seg[i].alloc.handle)
            (void)agx_kmt_free_keep(g->kmt, &g->last.seg[i].alloc);
    memset(&g->last, 0, sizeof g->last);
    g->placed = 0;
}

int agx_gen_pass(void *user, const agx_ir_pass *p, agx_pass_gpu *out)
{
    agx_gen *g = (agx_gen *)user;
    const struct pso_entry *pso = NULL;
    const uint8_t *vs_rec, *fs_rec;
    uint32_t vs_len, fs_len, total = 0;
    uint64_t dst[AGX_GEN_TPL_NSEG];
    uint32_t off[AGX_GEN_TPL_NSEG];
    uint8_t user_block[AGX_USER_BLOCK_BYTES];
    uint8_t vtx[AGX_GEN_TPL_VTX_BYTES];
    uint8_t *stage = NULL;
    struct agx_rpl_stats st;
    int32_t clip[4];
    int rc;

    if (!g || !p || !out)
        return AGX_GEN_E_ARG;
    g->reason[0] = 0;
    if (g->placed)
        return refuse(g, AGX_GEN_E_BUSY, "a pass is still placed: v0 generates one pass per submit (AGX UNRESOLVED(multi-pass)); call agx_gen_release() first");

    /* ---- what the template can express ---- */
    if (p->draw_count != 1)
        return refuse(g, AGX_GEN_E_UNSUPPORTED, "template has exactly one draw per pass (AGX UNRESOLVED(multi-draw))");
    if (p->load_action != AGX_LOAD_CLEAR)
        return refuse(g, AGX_GEN_E_UNSUPPORTED, "template clears the target (load action LOAD needs another pass program set)");
    if (p->target.layout != AGX_LAYOUT_COMPRESSED || p->target.format != AGX_FMT_RGBA8_UNORM || p->target.width != TPL_W || p->target.height != TPL_H)
        return refuse(g, AGX_GEN_E_UNSUPPORTED, "template target is a 64x64 compressed rgba8 target (AGX UNRESOLVED(other-target-sizes))");
    if (p->target.gpu_va & (AGX_GPU_PAGE_SIZE - 1) || p->target.gpu_va > ~0ull - AGX_GEN_TPL_RT_SIZE || p->target.size_bytes < AGX_GEN_TPL_RT_SIZE)
        return refuse(g, AGX_GEN_E_UNSUPPORTED, "target allocation is not 16 KiB aligned or smaller than the template's 0x8000 bytes (data plane + tag plane)");
    if (!p->has_topology || p->topology != AGX_TOPO_TRIANGLELIST || p->draw.vertex_count != 3 || p->draw.instance_count != 1 || p->draw.first_vertex != 0 ||
        p->draw.first_instance != 0)
        return refuse(g, AGX_GEN_E_UNSUPPORTED, "template draws one triangle list: 3 vertices, 1 instance, first vertex 0");
    if (!p->has_vb || p->vb.slot != 0 || p->vb.stride_bytes != AGX_GEN_TPL_VTX_STRIDE || p->vb.size_bytes < AGX_GEN_TPL_VTX_BYTES)
        return refuse(g, AGX_GEN_E_UNSUPPORTED, "template reads slot 0 with a stride of 48 bytes (position 4 floats, colour 4 floats, 4 more) and 3 vertices");
    if (!p->has_viewport)
        return refuse(g, AGX_GEN_E_UNSUPPORTED, "no viewport set");
    if (p->has_scissor && (p->scissor.left != 0 || p->scissor.top != 0 || p->scissor.right != (int32_t)TPL_W || p->scissor.bottom != (int32_t)TPL_H))
        return refuse(g, AGX_GEN_E_UNSUPPORTED, "scissor other than the whole target: needs a scissor array entry the template does not have (AGX UNRESOLVED(scissor-entry))");
    if (!(p->viewport.w > 0.0f && p->viewport.h > 0.0f))
        return refuse(g, AGX_GEN_E_UNSUPPORTED, "empty viewport");
    clip_rect(&p->viewport, clip);
    if (clip[2] <= clip[0] || clip[3] <= clip[1])
        return refuse(g, AGX_GEN_E_UNSUPPORTED, "viewport does not intersect the render area");
    {   /* agxgen rules.tile_aligned: every edge a multiple of the 32-pixel tile or on the render-area edge, else the draw also needs a scissor entry */
        int32_t e[4] = { clip[0], clip[1], clip[2], clip[3] }, lim[4] = { 0, 0, (int32_t)TPL_W, (int32_t)TPL_H };

        for (int i = 0; i < 4; i++)
            if (e[i] % 32 != 0 && e[i] != lim[i])
                return refuse(g, AGX_GEN_E_UNSUPPORTED, "viewport edge not on a 32-pixel tile: needs a scissor array entry (AGX UNRESOLVED(scissor-entry))");
    }
    if (!p->has_pipeline)
        return refuse(g, AGX_GEN_E_PSO, "no pipeline in force at the draw");
    for (uint32_t i = 0; i < g->npso; i++)
        if (g->pso[i].id == p->pipeline.pso_id)
            pso = &g->pso[i];
    if (!pso)
        return refuse(g, AGX_GEN_E_PSO, "pipeline state was not registered with the generator");
    if (agx_shc_find(g->cache, pso->vs_key, AGX_SHC_STAGE_VERTEX, &vs_rec, &vs_len) != 0 ||
        agx_shc_find(g->cache, pso->ps_key, AGX_SHC_STAGE_FRAGMENT, &fs_rec, &fs_len) != 0)
        return refuse(g, AGX_GEN_E_SHADER_UNKNOWN, "shader hash not in the cache");
    if (vs_len != AGX_GEN_TPL_REC_BYTES || fs_len != AGX_GEN_TPL_REC_BYTES)
        return refuse(g, AGX_GEN_E_SHADER_SIZE, "cached record size differs from the template's 0x140-byte slot (other sizes move every later record: AGX UNRESOLVED(record-resize))");
    {
        const agx_kmt_alloc *b = find_buffer(g, p->vb.gpu_va, AGX_GEN_TPL_VTX_BYTES);
        void *cpu = NULL;
        agx_kmt_alloc tmp;

        if (!b)
            return refuse(g, AGX_GEN_E_BUFFER, "vertex buffer address is not inside a registered allocation");
        tmp = *b;
        if (agx_kmt_lock(g->kmt, &tmp, &cpu) != AGX_KMT_OK || !cpu)
            return refuse(g, AGX_GEN_E_BUFFER, "vertex buffer cannot be locked for reading");
        memcpy(vtx, (const uint8_t *)cpu + (p->vb.gpu_va - b->gpu_va), sizeof vtx);
        if (agx_kmt_unlock(g->kmt, &tmp) != AGX_KMT_OK)
            return refuse(g, AGX_GEN_E_BUFFER, "vertex buffer unlock failed");
    }

    /* ---- plan: every segment keeps its template VA, the target segment moves to the application's allocation ---- */
    for (unsigned i = 0; i < AGX_GEN_TPL_NSEG; i++) {
        struct agx_rpl_seg s;

        agx_rpl_seg_get(&g->tpl, i, &s);
        dst[i] = i == SEG_RT ? p->target.gpu_va : s.gpu;
        off[i] = total;
        total += s.size;     /* sizes are multiples of 0x4000 */
    }
    stage = (uint8_t *)malloc(total);
    if (!stage)
        return refuse(g, AGX_GEN_E_NOMEM, "out of memory");
    if (agx_rpl_apply(&g->tpl, dst, off, stage, user_block, &st) != AGX_OK) {
        free(stage);
        return refuse(g, AGX_GEN_E_TEMPLATE, "agx_rpl_apply refused a relocation site (a target VA the sites cannot encode)");
    }
    memset(&g->last, 0, sizeof g->last);
    g->last.reloc_sites = st.relocs;
    g->last.reloc_unresolved = st.unresolved;
    g->last.vs_key = pso->vs_key;
    g->last.ps_key = pso->ps_key;

    /* ---- the listed overwrites ---- */
    memcpy(stage + off[SEG_CONST], vtx, sizeof vtx);
    add_over(g, dst[SEG_CONST], sizeof vtx, "vertex data: 3 x 48 bytes from the application's vertex buffer");
    memcpy(stage + off[SEG_USC] + OFF_FS_REC, fs_rec, AGX_GEN_TPL_REC_BYTES);
    add_over(g, dst[SEG_USC] + OFF_FS_REC, AGX_GEN_TPL_REC_BYTES, "fragment shader code record from the shader cache");
    memcpy(stage + off[SEG_USC] + OFF_VS_REC, vs_rec, AGX_GEN_TPL_REC_BYTES);
    add_over(g, dst[SEG_USC] + OFF_VS_REC, AGX_GEN_TPL_REC_BYTES, "vertex shader code record from the shader cache");
    for (int k = 0; k < 4; k++) {
        stf(stage + off[SEG_ATTACH] + OFF_CLEAR0 + 4 * k, (double)p->clear_rgba[k]);
        stf(stage + off[SEG_ATTACH] + OFF_CLEAR1 + 4 * k, (double)p->clear_rgba[k]);
    }
    add_over(g, dst[SEG_ATTACH] + OFF_CLEAR0, 16, "clear colour of attachment set 0");
    add_over(g, dst[SEG_ATTACH] + OFF_CLEAR1, 16, "clear colour of attachment set 1");
    {   /* PppViewport (agxgen rules.viewport_record): region clip in 32-pixel tiles, transform tx = x + w/2, sx = w/2, ty = y + h/2, sy = -h/2, tz = znear, sz = zfar - znear */
        uint8_t *r = stage + off[SEG_CTXSW] + OFF_VIEWPORT;
        const agx_viewport *v = &p->viewport;

        st32(r + 4, 0x80000000u | ((uint32_t)(clip[0] / 32) << 16) | (uint32_t)((clip[2] - 1) / 32));
        st32(r + 8, ((uint32_t)(clip[1] / 32) << 16) | (uint32_t)((clip[3] - 1) / 32));
        stf(r + 0x10, (double)v->x + (double)v->w / 2.0);
        stf(r + 0x14, (double)v->w / 2.0);
        stf(r + 0x18, (double)v->y + (double)v->h / 2.0);
        stf(r + 0x1c, -(double)v->h / 2.0);
        stf(r + 0x20, (double)v->zmin);
        stf(r + 0x24, (double)v->zmax - (double)v->zmin);
        add_over(g, dst[SEG_CTXSW] + OFF_VIEWPORT + 4, 8, "viewport record: region clip words");
        add_over(g, dst[SEG_CTXSW] + OFF_VIEWPORT + 0x10, 24, "viewport record: transform floats");
    }

    /* ---- place the segments and copy the staged bytes in (the render target is the application's: nothing is allocated or written for it) ---- */
    for (unsigned i = 0; i < AGX_GEN_TPL_NSEG; i++) {
        struct agx_rpl_seg s;
        agx_gen_seg *gs = &g->last.seg[g->last.nseg];
        void *cpu = NULL;

        agx_rpl_seg_get(&g->tpl, i, &s);
        gs->va = dst[i];
        gs->size = s.size;
        gs->kind = s.kind;
        g->last.nseg++;
        if (i == SEG_RT)
            continue;
        rc = agx_kmt_alloc_buffer_at(g->kmt, dst[i], s.size, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &gs->alloc);
        if (rc != AGX_KMT_OK) {
            gs->alloc.handle = 0;
            goto kmt_fail;
        }
        if (agx_kmt_lock(g->kmt, &gs->alloc, &cpu) != AGX_KMT_OK || !cpu)
            goto kmt_fail;
        memcpy(cpu, stage + off[i], s.size);
        if (agx_kmt_unlock(g->kmt, &gs->alloc) != AGX_KMT_OK)
            goto kmt_fail;
    }
    g->placed = 1;
    free(stage);

    /* ---- the ABI v2 inputs of this pass ---- */
    memset(out, 0, sizeof *out);
    out->vdm_stream.va = ld64(user_block + AGX_USER_OFF_STREAM_VA);
    out->vdm_stream.size = tpl_segs[SEG_STREAM].size;
    out->state.va = dst[SEG_STATE];
    out->state.size = tpl_segs[SEG_STATE].size;
    out->shaders.va = dst[SEG_USC];
    out->shaders.size = tpl_segs[SEG_USC].size;
    out->bg_program_off = 0;           /* AGX UNRESOLVED(bg-eot-offsets): the user block carries the programs */
    out->eot_program_off = 0;
    out->utile_w = ld32(user_block + AGX_USER_OFF_TILE_WIDTH);
    out->utile_h = ld32(user_block + AGX_USER_OFF_TILE_HEIGHT);
    memcpy(out->user, user_block, sizeof user_block);
    return AGX_GEN_OK;

kmt_fail:
    free(stage);
    rollback(g);
    return refuse(g, AGX_GEN_E_KMT, "an allocation at a template VA, a lock or an unlock failed; the pass memory was released");
}
