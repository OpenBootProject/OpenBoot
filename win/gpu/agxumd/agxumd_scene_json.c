// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_scene_json.c - see agxumd_scene_json.h.  Portable C. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agxumd_cmd.h"
#include "agxumd_gen1.h"
#include "agxumd_scene_json.h"

/* ---- a growing text buffer ---- */
typedef struct sb {
    char *p;
    size_t n, cap;
    int oom;
} sb;

static void sb_put(sb *b, const char *s, size_t n)
{
    if (b->oom)
        return;
    if (b->n + n + 1 > b->cap) {
        size_t nc = b->cap ? b->cap : 4096;
        char *q;

        while (nc < b->n + n + 1)
            nc *= 2;
        q = (char *)realloc(b->p, nc);
        if (!q) {
            b->oom = 1;
            return;
        }
        b->p = q;
        b->cap = nc;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}

static void sb_s(sb *b, const char *s) { sb_put(b, s, strlen(s)); }

static void sb_f(sb *b, const char *fmt, ...)
{
    char t[1024];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    if (n > 0 && (size_t)n < sizeof t)
        sb_put(b, t, (size_t)n);
    else
        b->oom = 1;                                  /* a piece longer than the scratch: never silently shortened */
}

/* a JSON number for a double that was a float32 (or an exact double): shortest round-trip is not needed, 17 digits are exact; always a decimal point or exponent */
static void sb_num(sb *b, double v)
{
    char t[64];
    int n = snprintf(t, sizeof t, "%.17g", v);

    if (n <= 0)
        return;
    if (!strpbrk(t, ".eEni"))                       /* integral: "1" -> "1.0" (nan / inf do not occur: refused earlier) */
        n += snprintf(t + n, sizeof t - (size_t)n, ".0");
    sb_put(b, t, (size_t)n);
}

static int finite_f(float f) { return f == f && f - f == 0.0f; }

static int refuse(char *why, size_t cap, const char *fmt, ...)
{
    va_list ap;

    if (why && cap) {
        va_start(ap, fmt);
        vsnprintf(why, cap, fmt, ap);
        va_end(ap);
    }
    return -1;
}

/* D3D12DDI enum values of the public d3d12umddi.h */
static const char *compare_name(uint32_t f)
{
    static const char *const n[8] = { "never", "less", "equal", "less_equal", "greater", "not_equal", "greater_equal", "always" };

    return f >= 1 && f <= 8 ? n[f - 1] : NULL;
}

static const char *address_name(uint32_t a)
{
    switch (a) {
    case 1: return "repeat";
    case 2: return "mirror_repeat";
    case 3: return "clamp_to_edge";
    case 4: return "clamp_to_border";
    case 5: return "mirror_clamp_to_edge";
    default: return NULL;
    }
}

static const char *color_format_name(uint32_t dxgi)
{
    switch (dxgi) {
    case AGX_DXGI_R8G8B8A8_UNORM: return "rgba8_unorm";
    case AGX_DXGI_B8G8R8A8_UNORM: return "bgra8_unorm";
    case AGX_DXGI_R8G8B8A8_UNORM_SRGB: return "rgba8_unorm_srgb";
    case AGX_DXGI_R8G8B8A8_SNORM: return "rgba8_snorm";
    case AGX_DXGI_R8_UNORM: return "r8_unorm";
    case AGX_DXGI_R8G8_UNORM: return "rg8_unorm";
    case AGX_DXGI_R16G16B16A16_FLOAT: return "rgba16_float";      /* agxgen formats.py names; no name for bgra8 sRGB / bgrx8: the Python generator has none */
    case AGX_DXGI_R16G16_FLOAT: return "rg16_float";
    case AGX_DXGI_R16_FLOAT: return "r16_float";
    case AGX_DXGI_R32_FLOAT: return "r32_float";
    case AGX_DXGI_R32G32B32A32_FLOAT: return "rgba32_float";
    case AGX_DXGI_R10G10B10A2_UNORM: return "rgb10a2_unorm";
    default: return NULL;
    }
}

/* CAPTURE-G-GEN 9: the stencil plane (depth32_float_stencil8) and the names of the state */
static int zs_stencil(const agx_scene *s) { return s->depth.present && agx_gen1_zs_class(s->depth.dxgi_format) == 2; }

static int st_active(const agx_pso_state *st)
{
    const struct agx_stencil_face *f[2] = { &st->stencil_front, &st->stencil_back };

    if (!st->stencil_enable)
        return 0;
    for (int k = 0; k < 2; k++)
        if (f[k]->func != 8 || f[k]->fail_op != 1 || f[k]->depth_fail_op != 1 || f[k]->pass_op != 1)
            return 1;
    return 0;
}

static const char *sop_name(uint32_t op)
{
    static const char *const n[9] = { NULL, "keep", "zero", "replace", "increment_clamp", "decrement_clamp", "invert", "increment_wrap", "decrement_wrap" };

    return op >= 1 && op <= 8 ? n[op] : NULL;
}

/* the pipeline-level facts the format carries */
typedef struct pipe_facts {
    uint64_t vs, ps;
    const char *cull, *front, *fill, *clip;
    const char *dcompare;
    int dwrite;
} pipe_facts;

/* LINES.md: bscene.py primitive names (py rules.PRIMITIVE_ENUM keys) */
static const char *prim_name(uint32_t t)
{
    return t == AGX_TOPO_TRIANGLESTRIP ? "triangle_strip" : t == AGX_TOPO_LINELIST ? "lines" : t == AGX_TOPO_LINESTRIP ? "line_strip" : "triangles";
}

static int facts_of(const agx_scene_pipeline *p, uint32_t idx, pipe_facts *f, const agx_scene *s, char *why, size_t cap)
{
    const agx_pso_state *st = &p->state;
    uint32_t i;

    if (p->topology_type != 3 && p->topology_type != 2)
        return refuse(why, cap, "pipeline %u: topology type %u is not triangle or line (the format has \"triangles\", \"triangle_strip\", \"lines\", \"line_strip\")", idx, p->topology_type);
    if (p->sample_count > 1)
        return refuse(why, cap, "pipeline %u: %u samples (the format has 1 sample)", idx, p->sample_count);
    if (p->num_rt != s->num_rt)
        return refuse(why, cap, "pipeline %u: %u render-target formats, the pass has %u targets", idx, p->num_rt, s->num_rt);
    if (st->alpha_to_coverage)
        return refuse(why, cap, "pipeline %u: alpha to coverage (the format carries none)", idx);
    if (st->have_blend) {
        for (i = 0; i < p->num_rt; i++) {
            const agx_scene_blend_rt *b = &st->blend[st->independent_blend ? i : 0];

            if (b->enable || b->logic_enable)
                return refuse(why, cap, "pipeline %u: blending / logic op on target %u (the format has blend \"off\" only)", idx, i);
            if ((b->write_mask & 15u) != 15u)
                return refuse(why, cap, "pipeline %u: write mask 0x%x on target %u (the format has \"rgba\" only)", idx, b->write_mask & 15u, i);
        }
    }
    if (st->depth_bias != 0 || st->depth_bias_clamp != 0.0f || st->slope_scaled_depth_bias != 0.0f)
        return refuse(why, cap, "pipeline %u: depth bias (the format carries none)", idx);
    if (p->nelem != 3 || p->elem[0].slot != 0 || p->elem[1].slot != 0 || p->elem[2].slot != 0 || p->elem[0].offset != 0 || p->elem[1].offset != 16 || p->elem[2].offset != 32 ||
        p->elem[0].dxgi_format != AGX_DXGI_R32G32B32A32_FLOAT || p->elem[1].dxgi_format != AGX_DXGI_R32G32B32A32_FLOAT || p->elem[2].dxgi_format != AGX_DXGI_R32G32_FLOAT ||
        p->elem[0].per_instance || p->elem[1].per_instance || p->elem[2].per_instance)
        return refuse(why, cap, "pipeline %u: the input layout is not the format's vertex (float4 pos @0, float4 col @16, float2 uv @32, slot 0, per vertex)", idx);
    f->vs = p->vs_key;
    f->ps = p->ps_key;
    f->cull = st->cull_mode == 3 ? "back" : st->cull_mode == 2 ? "front" : st->cull_mode == 1 ? "none" : NULL;
    if (!f->cull)
        return refuse(why, cap, "pipeline %u: cull mode %u", idx, st->cull_mode);
    f->front = st->front_ccw ? "ccw" : "cw";
    f->fill = st->fill_mode == 2 ? "lines" : st->fill_mode == 3 ? "fill" : NULL;
    if (!f->fill)
        return refuse(why, cap, "pipeline %u: fill mode %u", idx, st->fill_mode);
    f->clip = st->depth_clip_enable ? "clip" : "clamp";
    if (st->depth_enable && s->depth.present) {          /* D3D12: without a depth-stencil view the depth test does not exist, whatever the state says */
        f->dcompare = compare_name(st->depth_func);
        if (!f->dcompare)
            return refuse(why, cap, "pipeline %u: depth function %u", idx, st->depth_func);
        f->dwrite = st->depth_write != 0;
    } else {
        f->dcompare = "always";
        f->dwrite = 0;
    }
    return 0;
}

static int tex_rule_ok(const uint8_t *img, uint32_t w, uint32_t h, uint32_t level)
{
    /* bscene.TEX_RULE: r = 0x10 x + 1, g = 0x10 y + 2, b = 0x40 + 0x30 level + (x xor y), a = 0xff (modulo 256), rows tightly packed */
    uint32_t x, y;

    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            const uint8_t *t = img + 4 * ((size_t)y * w + x);

            if (t[0] != (uint8_t)(0x10 * x + 1) || t[1] != (uint8_t)(0x10 * y + 2) || t[2] != (uint8_t)(0x40 + 0x30 * level + (x ^ y)) || t[3] != 0xff)
                return 0;
        }
    return 1;
}

/* py texstate.hash_bytes: byte k of a level image = hash32(k + 977 level) & 0xff (rows tightly packed): the contents of the other sampled formats (the format carries a generator name, not bytes) */
static uint32_t tex_hash32(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

static int tex_hash_ok(const uint8_t *img, size_t n, uint32_t level)
{
    for (size_t k = 0; k < n; k++)
        if (img[k] != (uint8_t)(tex_hash32((uint32_t)k + level * 977u) & 0xff))
            return 0;
    return 1;
}

/* py texstate.level_image bc1_blocks / bc3_blocks: block k (row-major) of a level */
static int tex_blocks_ok(const uint8_t *img, uint32_t dxgi, uint32_t gw, uint32_t gh)
{
    for (uint32_t k = 0; k < gw * gh; k++) {
        uint8_t b[16];
        uint32_t h = tex_hash32(k), n = dxgi == AGX_DXGI_BC1_UNORM ? 8u : 16u;

        memset(b, 0, sizeof b);
        if (dxgi == AGX_DXGI_BC1_UNORM) {
            b[0] = 0x00; b[1] = 0xf8; b[2] = 0x1f; b[3] = 0x00;
            memcpy(b + 4, &h, 4);                       /* little-endian host: the test machines and the Windows targets */
        } else {
            b[0] = 0xff; b[1] = 0x20;
            for (uint32_t i = 2; i < 8; i++)
                b[i] = (uint8_t)(tex_hash32(k * 8 + i) & 0xff);
            b[8] = 0x00; b[9] = 0xf8; b[10] = 0x1f; b[11] = 0x00;
            memcpy(b + 12, &h, 4);
        }
        if (memcmp(img + (size_t)k * n, b, n) != 0)
            return 0;
    }
    return 1;
}

static void put_floats(sb *b, const uint8_t *data, size_t n)      /* n bytes, a multiple of 4: "f32": [exact doubles] */
{
    size_t i;

    sb_s(b, "{\"f32\": [");
    for (i = 0; i < n / 4; i++) {
        uint32_t u = (uint32_t)data[4 * i] | (uint32_t)data[4 * i + 1] << 8 | (uint32_t)data[4 * i + 2] << 16 | (uint32_t)data[4 * i + 3] << 24;
        float f;

        memcpy(&f, &u, 4);
        if (i)
            sb_s(b, ", ");
        sb_num(b, (double)f);
    }
    sb_s(b, "]}");
}

static void put_uints(sb *b, const uint8_t *data, size_t n, unsigned isize)   /* {"u16": [...]} / {"u32": [...]} */
{
    size_t i;

    sb_f(b, "{\"u%u\": [", isize * 8);
    for (i = 0; i < n / isize; i++) {
        uint32_t v = isize == 2 ? (uint32_t)data[2 * i] | (uint32_t)data[2 * i + 1] << 8
                                : (uint32_t)data[4 * i] | (uint32_t)data[4 * i + 1] << 8 | (uint32_t)data[4 * i + 2] << 16 | (uint32_t)data[4 * i + 3] << 24;

        if (i)
            sb_s(b, ", ");
        sb_f(b, "%u", (unsigned)v);
    }
    sb_s(b, "]}");
}

char *agx_scene_to_json(const agx_scene *s, const agx_scene_json_ctx *c, size_t *len, char *why, size_t whycap)
{
    sb b;
    pipe_facts pf0, pf;
    uint32_t i, k;
    const agx_scene_draw *d0;
    uint8_t *vdata = NULL, *idata = NULL;
    uint32_t vsize, isize_bytes = 0, ifmt = AGX_INDEX_NONE;
    const char *vsn, *psn, *cfmt;
    char *result = NULL;
    uint32_t has_tex, has_smp;

    memset(&b, 0, sizeof b);
    if (why && whycap)
        why[0] = 0;
    if (!s || !c || !c->name || !c->read || !c->shader_name) {
        refuse(why, whycap, "bad arguments");
        return NULL;
    }
    if (s->ndraws == 0) {
        refuse(why, whycap, "the pass has no draw (the format needs at least one)");
        return NULL;
    }
    if (s->num_rt != 1 && s->num_rt != 4) {
        refuse(why, whycap, "%u colour targets (the format has 1 or 4)", s->num_rt);
        return NULL;
    }
    /* ---- targets ---- */
    cfmt = color_format_name(s->rt[0].dxgi_format);
    if (!cfmt) {
        refuse(why, whycap, "colour target format %u (the format writer knows RGBA8 / BGRA8)", s->rt[0].dxgi_format);
        return NULL;
    }
    for (i = 0; i < s->num_rt; i++) {
        const agx_scene_target *t = &s->rt[i];

        if (t->dxgi_format != s->rt[0].dxgi_format || (s->num_rt == 4 && t->dxgi_format != AGX_DXGI_R8G8B8A8_UNORM)) {
            refuse(why, whycap, "colour target %u: format %u (several targets: four RGBA8)", i, t->dxgi_format);
            return NULL;
        }
        if (t->width != s->rt[0].width || t->height != s->rt[0].height) {
            refuse(why, whycap, "colour target %u: another extent", i);
            return NULL;
        }
        if (t->load_action != AGX_SCENE_CLEAR && (s->num_rt != 1 || s->depth.present)) {      /* agx-load: one colour target without depth is loaded by the Load pack class (LOAD.md) */
            refuse(why, whycap, "colour target %u is loaded, not cleared (Load is described for one colour target without depth)", i);
            return NULL;
        }
        for (k = 0; k < 4; k++)
            if (!finite_f(t->clear_rgba[k])) {
                refuse(why, whycap, "colour target %u: a clear component is not finite", i);
                return NULL;
            }
    }
    if (s->depth.present) {
        if (!agx_gen1_zs_class(s->depth.dxgi_format)) {
            refuse(why, whycap, "depth format %u (the format has depth32_float)", s->depth.dxgi_format);
            return NULL;
        }
        if (s->depth.depth_load != AGX_SCENE_CLEAR || !finite_f(s->depth.clear_depth)) {
            refuse(why, whycap, "the depth is not cleared (the format has load \"clear\" only)");
            return NULL;
        }
        if (s->depth.width != s->rt[0].width || s->depth.height != s->rt[0].height) {
            refuse(why, whycap, "the depth target has another extent than the colour target");
            return NULL;
        }
        if (!zs_stencil(s) && s->depth.stencil_load == AGX_SCENE_CLEAR && s->depth.clear_stencil != 0) {
            refuse(why, whycap, "a stencil clear (the format carries no stencil)");
            return NULL;
        }
    }
    /* ---- pipelines: one shader pair, one raster state; the depth-stencil state objects are numbered by pipeline object ---- */
    if (s->npipes == 0) {
        refuse(why, whycap, "the pass has no pipeline");
        return NULL;
    }
    for (i = 0; i < s->npipes; i++) {
        if (facts_of(&s->pipes[i], i, i ? &pf : &pf0, s, why, whycap) != 0)
            return NULL;
        if (i && (pf.vs != pf0.vs || pf.ps != pf0.ps || strcmp(pf.cull, pf0.cull) || strcmp(pf.front, pf0.front) || strcmp(pf.fill, pf0.fill) || strcmp(pf.clip, pf0.clip))) {
            refuse(why, whycap, "pipeline %u differs from pipeline 0 in shaders or raster state (the format has one pipeline)", i);
            return NULL;
        }
    }
    vsn = c->shader_name(c->user, pf0.vs, 1);
    psn = c->shader_name(c->user, pf0.ps, 0);
    if (!vsn || !psn) {
        refuse(why, whycap, "shader key 0x%llx has no name in the shader table", (unsigned long long)(!vsn ? pf0.vs : pf0.ps));
        return NULL;
    }
    /* ---- draws: one vertex buffer (slot 0), one index buffer, one viewport / scissor, one texture + sampler ---- */
    d0 = &s->draws[0];
    has_tex = d0->has_texture;
    has_smp = d0->has_sampler;
    if (has_tex != has_smp) {
        refuse(why, whycap, "a texture without a sampler or a sampler without a texture (the format needs both or none)");
        return NULL;
    }
    for (i = 0; i < s->ndraws; i++) {
        const agx_scene_draw *d = &s->draws[i];

        if (d->pipeline == 0xffffffffu) {
            refuse(why, whycap, "draw %u: no pipeline was set", i);
            return NULL;
        }
        if (d->topology < AGX_TOPO_TRIANGLELIST || d->topology > AGX_TOPO_LINESTRIP) {
            refuse(why, whycap, "draw %u: topology %u (the format has \"triangles\", \"triangle_strip\", \"lines\", \"line_strip\")", i, d->topology);
            return NULL;
        }
        if (!(d->vb_mask & 1u) || d->vb[0].stride_bytes != 48) {
            refuse(why, whycap, "draw %u: vertex buffer slot 0 missing or its stride is not 48", i);
            return NULL;
        }
        if (d->vb_mask & ~1u) {
            refuse(why, whycap, "draw %u: vertex buffer slots other than 0 (mask 0x%x; the format has slot 0)", i, d->vb_mask);
            return NULL;
        }
        if (d->vb[0].gpu_va != d0->vb[0].gpu_va || d->vb[0].size_bytes != d0->vb[0].size_bytes) {
            refuse(why, whycap, "draw %u: another vertex buffer than draw 0 (the format has one)", i);
            return NULL;
        }
        if (d->has_viewport != d0->has_viewport || memcmp(&d->viewport, &d0->viewport, sizeof d->viewport) != 0) {
            refuse(why, whycap, "draw %u: another viewport than draw 0 (the format has one)", i);
            return NULL;
        }
        if (d->has_scissor != d0->has_scissor || (d->has_scissor && memcmp(&d->scissor, &d0->scissor, sizeof d->scissor) != 0)) {
            refuse(why, whycap, "draw %u: another scissor rectangle than draw 0 (the format has one)", i);
            return NULL;
        }
        if (d->indexed) {
            if (d->ib.format != AGX_INDEX_U16 && d->ib.format != AGX_INDEX_U32) {
                refuse(why, whycap, "draw %u: indexed without an index buffer", i);
                return NULL;
            }
            if (ifmt == AGX_INDEX_NONE) {
                ifmt = d->ib.format;
                isize_bytes = d->ib.size_bytes;
            } else if (ifmt != d->ib.format || isize_bytes != d->ib.size_bytes) {
                refuse(why, whycap, "draw %u: another index buffer than an earlier draw (the format has one)", i);
                return NULL;
            }
            if (d->ib.gpu_va != d0->ib.gpu_va && d0->indexed) {
                refuse(why, whycap, "draw %u: another index buffer address than draw 0", i);
                return NULL;
            }
        }
        if (d->has_texture != has_tex || d->has_sampler != has_smp || (has_tex && (memcmp(&d->texture, &d0->texture, sizeof d->texture) != 0 || memcmp(&d->sampler, &d0->sampler, sizeof d->sampler) != 0))) {
            refuse(why, whycap, "draw %u: another texture or sampler than draw 0 (the format has one)", i);
            return NULL;
        }
        if (d->count == 0 || d->instance_count == 0) {
            refuse(why, whycap, "draw %u: a count of zero (the format needs count >= 1, instances >= 1)", i);
            return NULL;
        }
        if (!d->indexed && (uint64_t)d->first + d->count > d0->vb[0].size_bytes / 48u) {
            refuse(why, whycap, "draw %u: vertices %u..%u are outside the vertex buffer (%u vertices of 48 bytes)", i, d->first, d->first + d->count - 1, d0->vb[0].size_bytes / 48u);
            return NULL;
        }
    }
    if (!d0->has_viewport) {
        refuse(why, whycap, "no viewport was set (the format needs one)");
        return NULL;
    }
    vsize = d0->vb[0].size_bytes;
    if (vsize == 0 || vsize % 48u) {
        refuse(why, whycap, "the vertex buffer view is %u bytes (not a multiple of 48)", vsize);
        return NULL;
    }
    vdata = (uint8_t *)malloc(vsize);
    if (!vdata || c->read(c->user, d0->vb[0].gpu_va, vsize, vdata) != 0) {
        refuse(why, whycap, "the vertex buffer at 0x%llx (%u bytes) cannot be read", (unsigned long long)d0->vb[0].gpu_va, vsize);
        goto out;
    }
    if (ifmt != AGX_INDEX_NONE) {
        unsigned isz = ifmt == AGX_INDEX_U16 ? 2u : 4u;

        if (isize_bytes == 0 || isize_bytes % isz) {
            refuse(why, whycap, "the index buffer view is %u bytes (not a multiple of %u)", isize_bytes, isz);
            goto out;
        }
        idata = (uint8_t *)malloc(isize_bytes);
        for (i = 0; i < s->ndraws; i++)
            if (s->draws[i].indexed) {
                d0 = &s->draws[i];
                break;
            }
        if (!idata || c->read(c->user, d0->ib.gpu_va, isize_bytes, idata) != 0) {
            refuse(why, whycap, "the index buffer at 0x%llx (%u bytes) cannot be read", (unsigned long long)d0->ib.gpu_va, isize_bytes);
            goto out;
        }
        d0 = &s->draws[0];
    }

    /* ---- the text ---- */
    sb_f(&b, "{\n \"format\": \"agxgen-buildscene\",\n \"version\": 1,\n \"name\": \"%s\",\n \"why\": ", c->name);
    if (c->why)
        sb_f(&b, "\"%s\"", c->why);
    else
        sb_s(&b, "null");
    sb_f(&b, ",\n \"target\": {\"width\": %u, \"height\": %u, \"color\": [", s->rt[0].width, s->rt[0].height);
    for (i = 0; i < s->num_rt; i++) {
        sb_f(&b, "%s{\"format\": \"%s\", \"load\": \"%s\", \"store\": \"store\", \"clear\": [", i ? ", " : "", color_format_name(s->rt[i].dxgi_format), s->rt[i].load_action == AGX_SCENE_CLEAR ? "clear" : "load");
        for (k = 0; k < 4; k++) {
            if (k)
                sb_s(&b, ", ");
            sb_num(&b, (double)s->rt[i].clear_rgba[k]);
        }
        sb_s(&b, "]}");
    }
    sb_s(&b, "], \"depth\": ");
    if (s->depth.present) {
        sb_f(&b, "{\"format\": \"%s\", \"load\": \"clear\", \"store\": \"store\", \"clear\": ", zs_stencil(s) ? "depth32_float_stencil8" : agx_gen1_zs_class(s->depth.dxgi_format) == 3 ? "depth16_unorm" : "depth32_float");
        sb_num(&b, (double)s->depth.clear_depth);
        if (zs_stencil(s)) {                 /* the generator's rule: a stencil not cleared by this pass is clear + don't care (never loaded) */
            const int stored = s->depth.stencil_load == AGX_SCENE_CLEAR;

            sb_f(&b, ", \"stencil\": {\"load\": \"clear\", \"store\": \"%s\", \"clear\": %u}", stored ? "store" : "dontcare", stored ? s->depth.clear_stencil & 0xffu : 0u);
        }
        sb_s(&b, "}");
    } else {
        sb_s(&b, "null");
    }
    sb_f(&b, "},\n \"pipeline\": {\"vs\": \"%s\", \"fs\": \"%s\", \"depth_states\": [", vsn, psn);
    for (i = 0; i < s->npipes; i++) {
        facts_of(&s->pipes[i], i, &pf, s, why, whycap);
        sb_f(&b, "%s{\"compare\": \"%s\", \"write\": %s", i ? ", " : "", pf.dcompare, pf.dwrite ? "true" : "false");
        if (zs_stencil(s) && st_active(&s->pipes[i].state)) {
            const agx_pso_state *st = &s->pipes[i].state;
            const struct agx_stencil_face *f[2] = { &st->stencil_front, &st->stencil_back };

            for (k = 0; k < 2; k++) {
                if (!compare_name(f[k]->func) || !sop_name(f[k]->fail_op) || !sop_name(f[k]->depth_fail_op) || !sop_name(f[k]->pass_op)) {
                    refuse(why, whycap, "pipeline %u: a stencil face outside D3D12's values", i);
                    goto out;
                }
                sb_f(&b, ", \"%s\": {\"compare\": \"%s\", \"fail_op\": \"%s\", \"depth_fail_op\": \"%s\", \"pass_op\": \"%s\", \"read_mask\": %u, \"write_mask\": %u}", k ? "back_stencil" : "front_stencil",
                     compare_name(f[k]->func), sop_name(f[k]->fail_op), sop_name(f[k]->depth_fail_op), sop_name(f[k]->pass_op), st->stencil_read_mask & 0xffu, st->stencil_write_mask & 0xffu);
            }
        }
        sb_s(&b, "}");
    }
    sb_f(&b, "], \"cull\": \"%s\", \"front_face\": \"%s\", \"fill\": \"%s\", \"depth_clip\": \"%s\", \"blend\": \"off\", \"write_mask\": \"rgba\"},\n", pf0.cull, pf0.front, pf0.fill, pf0.clip);
    sb_s(&b, " \"viewport\": {\"x\": ");
    sb_num(&b, d0->viewport.x);
    sb_s(&b, ", \"y\": ");
    sb_num(&b, d0->viewport.y);
    sb_s(&b, ", \"w\": ");
    sb_num(&b, d0->viewport.w);
    sb_s(&b, ", \"h\": ");
    sb_num(&b, d0->viewport.h);
    sb_s(&b, ", \"znear\": ");
    sb_num(&b, d0->viewport.zmin);
    sb_s(&b, ", \"zfar\": ");
    sb_num(&b, d0->viewport.zmax);
    sb_s(&b, "},\n \"scissor\": ");
    if (d0->has_scissor)
        sb_f(&b, "{\"x\": %d, \"y\": %d, \"w\": %d, \"h\": %d}", d0->scissor.left, d0->scissor.top, d0->scissor.right - d0->scissor.left, d0->scissor.bottom - d0->scissor.top);
    else
        sb_s(&b, "null");
    sb_s(&b, ",\n \"vertex_buffer\": {\"slot\": 0, \"data\": [");
    put_floats(&b, vdata, vsize);
    sb_s(&b, "]},\n \"index_buffer\": ");
    if (idata) {
        sb_f(&b, "{\"type\": \"%s\", \"data\": [", ifmt == AGX_INDEX_U16 ? "u16" : "u32");
        put_uints(&b, idata, isize_bytes, ifmt == AGX_INDEX_U16 ? 2u : 4u);
        sb_s(&b, "]}");
    } else {
        sb_s(&b, "null");
    }
    sb_s(&b, ",\n \"texture\": ");
    if (has_tex) {
        const agx_scene_texture *t = &d0->texture;
        const agx_scene_sampler *sm = &d0->sampler;
        const char *amode[3];
        uint32_t f = sm->filter;
        const char *cmp;
        const char *bc;
        const agx_gen1_texfmt *tf;

        tf = agx_gen1_tex_format(t->dxgi_format);
        if (!tf || (t->view_format != AGX_DXGI_UNKNOWN && t->view_format != t->dxgi_format)) {
            refuse(why, whycap, "texture format %u / view %u (the format has the sampled 8-bit formats of agx_gen1_tex_format)", t->dxgi_format, t->view_format);
            goto out;
        }
        if (t->most_detailed_mip != 0 || t->mip_levels == 0) {
            refuse(why, whycap, "texture view: most detailed mip %u, %u levels", t->most_detailed_mip, t->mip_levels);
            goto out;
        }
        if (t->mip_levels > AGX_SCENE_MAX_MIPS) {
            refuse(why, whycap, "%u mip levels (at most %u are tracked)", t->mip_levels, AGX_SCENE_MAX_MIPS);
            goto out;
        }
        for (uint32_t lv = 0; lv < t->mip_levels; lv++) {   /* the bytes of every level, row by row through the footprint pitch, against the rule */
            const agx_scene_mip_upload *m = &t->mip_up[lv];
            uint32_t lw = t->width >> lv ? t->width >> lv : 1u, lh = t->height >> lv ? t->height >> lv : 1u, y;
            uint8_t *img, *row;
            int ok;

            if (!m->present || m->format != t->dxgi_format || m->width != lw || m->height != lh) {
                refuse(why, whycap, "mip level %u of the texture was not uploaded by one CopyTextureRegion of the whole level (the format's contents are the generator rule)", lv);
                goto out;
            }
            {
                const uint32_t rowb = agx_gen1_tex_row_bytes(tf, lw), nrows = agx_gen1_tex_rows(tf, lh);

                img = (uint8_t *)malloc((size_t)rowb * nrows);
                row = (uint8_t *)malloc((size_t)rowb);
                ok = img && row;
                for (y = 0; ok && y < nrows; y++) {
                    ok = c->read(c->user, m->va + (uint64_t)y * m->row_pitch, (size_t)rowb, row) == 0;
                    if (ok)
                        memcpy(img + (size_t)y * rowb, row, (size_t)rowb);
                }
                if (tf->bw > 1)
                    ok = ok && (tf->dxgi == AGX_DXGI_BC1_UNORM || tf->dxgi == AGX_DXGI_BC3_UNORM) && tex_blocks_ok(img, tf->dxgi, rowb / tf->bpp, nrows);
                else
                    ok = ok && (tf->dxgi == AGX_DXGI_R8G8B8A8_UNORM ? tex_rule_ok(img, lw, lh, lv) : tex_hash_ok(img, (size_t)lw * lh * tf->bpp, lv));
            }
            free(img);
            free(row);
            if (!ok) {
                refuse(why, whycap, "the uploaded bytes of mip level %u are not readable or not the rule's pattern (texel8_pattern for rgba8_unorm, hash_bytes for the other formats)", lv);
                goto out;
            }
        }
        if (f & 0x40u) {
            refuse(why, whycap, "an anisotropic filter (0x%x)", f);
            goto out;
        }
        if (f & 0x80u)
            cmp = compare_name(sm->compare_func);
        else
            cmp = "never";                                   /* no comparison filter: the compare function is not used, the format's value is "never" */
        amode[0] = address_name(sm->addr_u);
        amode[1] = address_name(sm->addr_v);
        amode[2] = address_name(sm->addr_w);
        if (!cmp || !amode[0] || !amode[1] || !amode[2]) {
            refuse(why, whycap, "sampler address mode / compare function not nameable (%u %u %u / %u)", sm->addr_u, sm->addr_v, sm->addr_w, sm->compare_func);
            goto out;
        }
        if (sm->mip_lod_bias != 0.0f) {
            refuse(why, whycap, "a mip LOD bias (the format carries none)");
            goto out;
        }
        if (sm->border[0] == 0.0f && sm->border[1] == 0.0f && sm->border[2] == 0.0f && sm->border[3] == 0.0f)
            bc = "transparent_black";
        else if (sm->border[0] == 0.0f && sm->border[1] == 0.0f && sm->border[2] == 0.0f && sm->border[3] == 1.0f)
            bc = "opaque_black";
        else if (sm->border[0] == 1.0f && sm->border[1] == 1.0f && sm->border[2] == 1.0f && sm->border[3] == 1.0f)
            bc = "opaque_white";
        else {
            refuse(why, whycap, "a border colour that is none of the three the format has");
            goto out;
        }
        if (!finite_f(sm->min_lod) || sm->max_anisotropy < 1) {
            refuse(why, whycap, "sampler min LOD / anisotropy");
            goto out;
        }
        sb_f(&b, "{\"slot\": 0, \"format\": \"%s\", \"width\": %u, \"height\": %u, \"mip_levels\": %u, \"contents\": \"%s\"},\n \"sampler\": ", tf->name, t->width, t->height, t->mip_levels,
             tf->dxgi == AGX_DXGI_R8G8B8A8_UNORM ? "texel8_pattern" : tf->dxgi == AGX_DXGI_BC1_UNORM ? "bc1_blocks" : tf->dxgi == AGX_DXGI_BC3_UNORM ? "bc3_blocks" : "hash_bytes");
        sb_f(&b, "{\"slot\": 0, \"min_filter\": \"%s\", \"mag_filter\": \"%s\", \"mip_filter\": \"%s\", \"address_s\": \"%s\", \"address_t\": \"%s\", \"address_r\": \"%s\", \"max_anisotropy\": %u, \"lod_min_clamp\": ",
             (f & 0x10u) ? "linear" : "nearest", (f & 0x04u) ? "linear" : "nearest", (f & 0x01u) ? "linear" : "none", amode[0], amode[1], amode[2], sm->max_anisotropy);
        sb_num(&b, (double)sm->min_lod);
        sb_s(&b, ", \"lod_max_clamp\": ");
        sb_num(&b, (double)sm->max_lod);
        sb_f(&b, ", \"compare\": \"%s\", \"border_color\": \"%s\", \"normalized_coordinates\": true}", cmp, bc);
    } else {
        sb_s(&b, "null,\n \"sampler\": null");
    }
    sb_s(&b, ",\n \"draws\": [");
    for (i = 0; i < s->ndraws; i++) {
        const agx_scene_draw *d = &s->draws[i];

        sb_s(&b, i ? ",\n  " : "\n  ");
        if (!d->indexed) {
            sb_f(&b, "{\"kind\": \"draw\", \"primitive\": \"%s\", \"depth_state\": %u, \"first\": %u, \"count\": %u, \"instances\": %u, \"base_instance\": %u", prim_name(d->topology), d->pipeline, d->first, d->count,
                 d->instance_count, d->first_instance);
        } else {
            unsigned isz = ifmt == AGX_INDEX_U16 ? 2u : 4u;

            sb_f(&b, "{\"kind\": \"indexed\", \"primitive\": \"%s\", \"depth_state\": %u, \"index_offset\": %llu, \"count\": %u, \"base_vertex\": %d, \"instances\": %u, \"base_instance\": %u, \"primitive_restart\": true",
                 prim_name(d->topology), d->pipeline, (unsigned long long)d->first * isz, d->count, d->base_vertex, d->instance_count, d->first_instance);
        }
        if (zs_stencil(s))
            sb_f(&b, ", \"stencil_ref\": %u", d->stencil_ref & 0xffu);
        sb_s(&b, "}");
    }
    sb_s(&b, "\n ]\n}\n");
    if (b.oom) {
        refuse(why, whycap, "out of memory");
        goto out;
    }
    if (len)
        *len = b.n;
    result = b.p;
    b.p = NULL;
out:
    free(b.p);
    free(vdata);
    free(idata);
    return result;
}
