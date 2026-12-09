// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_scene.c - the serialiser of one pass of the command-list IR into the scene struct (agxumd_scene.h). Portable C. */
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "agxumd_cmd.h"
#include "agxumd_scene.h"
#include "agxumd_kmt.h"
#include "agxumd_gen1.h"
#include "agxumd_gg.h"

static void fail(char *why, size_t cap, const char *fmt, uint32_t a, uint32_t b)
{
    if (why && cap)
        snprintf(why, cap, fmt, a, b);
}

static void fail1(char *why, size_t cap, const char *fmt, uint32_t a)
{
    if (why && cap)
        snprintf(why, cap, fmt, a);
}

static void put_target(agx_scene_target *d, const agx_target *t, uint32_t load, const float clear[4])
{
    d->gpu_va = t->gpu_va;
    d->size_bytes = t->size_bytes;
    d->width = t->width;
    d->height = t->height;
    d->pitch_bytes = t->pitch_bytes;
    d->dxgi_format = t->dxgi_format;
    d->layout = t->layout;
    d->linrt = t->linrt;
    d->nocomp = t->nocomp;
    d->rtv = t->rtv;
    d->ms = t->ms;
    d->resource_id = t->resource_id;
    d->load_action = load;
    if (load == AGX_LOAD_CLEAR)
        memcpy(d->clear_rgba, clear, sizeof d->clear_rgba);
}

static uint32_t pipe_index(agx_scene *out, uint32_t pso_id, agx_pipe_lookup_fn lookup, void *user, char *why, size_t whycap, int *err)
{
    const agx_scene_pipeline *p;
    uint32_t i;

    for (i = 0; i < out->npipes; i++)
        if (out->pipes[i].pso_id == pso_id)
            return i;
    p = lookup ? lookup(user, pso_id) : NULL;
    if (!p) {
        fail1(why, whycap, "pipeline %u is not known to the front (destroyed or never registered)", pso_id);
        *err = 1;
        return 0xffffffffu;
    }
    if (out->npipes == AGX_SCENE_MAX_PIPES) {
        fail1(why, whycap, "more than %u distinct pipelines in one pass", AGX_SCENE_MAX_PIPES);
        *err = 1;
        return 0xffffffffu;
    }
    out->pipes[out->npipes] = *p;
    return out->npipes++;
}

/* where the bytes of a texture came from: the CopyTextureRegions into it recorded before this pass.  The legacy fields hold the last one; mip_up[] the last of each subresource */
static void find_upload(const agx_cl *cl, uint32_t before_op, agx_scene_texture *t)
{
    uint32_t i;
    int last = 0;

    for (i = 0; i < before_op; i++) {
        const agx_op *o = &cl->ops[i];

        if (o->kind == AGX_OP_COPY_TEXTURE && o->u.copy_tex.dst_resource_id == t->resource_id) {
            const agx_copy_texture *c = &o->u.copy_tex;

            t->upload = 1;
            t->upload_va = c->src_va;
            t->upload_row_pitch = c->src_row_pitch;
            t->upload_width = c->src_width;
            t->upload_height = c->src_height;
            t->upload_format = c->src_format;
            last = 1;
            if (c->dst_subresource < AGX_SCENE_MAX_MIPS && (c->has_box || c->dst_x || c->dst_y || c->dst_z || c->src_width != (t->width >> c->dst_subresource ? t->width >> c->dst_subresource : 1u) ||
                                                           c->src_height != (t->height >> c->dst_subresource ? t->height >> c->dst_subresource : 1u))) {
                /* a part of a level (a sub-box, an offset, a smaller footprint): the front's CPU upload wrote it into the allocation's chain, which the generator reads for this level */
                t->mip_up[c->dst_subresource].present = 0;
            } else if (c->dst_subresource < AGX_SCENE_MAX_MIPS) {
                agx_scene_mip_upload *m = &t->mip_up[c->dst_subresource];

                m->present = 1;
                m->va = c->src_va;
                m->row_pitch = c->src_row_pitch;
                m->width = c->src_width;
                m->height = c->src_height;
                m->format = c->src_format;
            }
        }
    }
    (void)last;
}

/* INTEGRATION.md 100: a view of a later level (most_detailed_mip, one-slice chain) or slice (first_slice, one-level array) is the texture that starts there: its address, size, pitch,
 * level-0 size, the uploads by level and the levels the allocation holds move with it (the linear chain of agx_gen1_mip_offset is self-similar: levels m.. of a w x h chain are the chain of a
 * (w >> m) x (h >> m) texture at offset(m)).  view_shift keeps the generator off the in-place twiddled form, whose storage belongs to the whole chain.  Returns 0, or -1 when the view does
 * not rebase (it is then sampled as a NULL view). */
static int view_rebase(agx_scene_texture *t, uint32_t m, uint32_t fs)
{
    const agx_gen1_texfmt *f = agx_gen1_tex_format(t->dxgi_format);
    uint64_t off;

    if (!m && !fs)
        return 0;
    if (!f || t->layout != AGX_LAYOUT_LINEAR || t->linrt)
        return -1;
    if (m) {
        const uint32_t res = t->res_mips ? t->res_mips : 1u;

        if (m >= res || m >= AGX_SCENE_MAX_MIPS || fs)
            return -1;
        off = agx_gen1_mip_offset(f, t->width, t->height, m);
        t->pitch_bytes = agx_gen1_mip_pitch(f, t->width, m);
        t->width = t->width >> m ? t->width >> m : 1u;
        t->height = t->height >> m ? t->height >> m : 1u;
        t->res_mips = res - m;
        memmove(&t->mip_up[0], &t->mip_up[m], (AGX_SCENE_MAX_MIPS - m) * sizeof t->mip_up[0]);
        memset(&t->mip_up[AGX_SCENE_MAX_MIPS - m], 0, m * sizeof t->mip_up[0]);
    } else {
        off = (uint64_t)fs * t->height * t->pitch_bytes;
        memset(t->mip_up, 0, sizeof t->mip_up);     /* the recorded uploads are slice 0's: the slice is read from the allocation */
    }
    if (t->size_bytes && off >= t->size_bytes)
        return -1;
    t->gpu_va += off;
    if (t->size_bytes)
        t->size_bytes -= off;
    t->upload = 0;
    t->most_detailed_mip = 0;
    t->view_shift = 1;
    return 0;
}

/* D.25: set k of the pass holds exactly these registers (masks and views) */
static int ps_set_equal(const agx_scene *out, uint32_t k, uint64_t tmask, uint64_t tmask_hi, uint64_t smask, const agx_scene_texture *tex, const agx_scene_sampler *smp)
{
    const uint32_t n = agx_cl_tex_limit();
    const uint32_t ns = agx_cl_smp_limit();       /* registers past the served count are never written: only the served ones are compared (G7IMPLB3: 16 without AGX_GG_HIRES, as before) */

    if (k == 0)
        return out->ps_tex_mask == tmask && out->ps_tex_mask_hi == tmask_hi && out->ps_smp_mask == smask && !memcmp(out->ps_tex, tex, n * sizeof *tex) && !memcmp(out->ps_smp, smp, ns * sizeof *smp);
    return out->ps_xsets[k - 1].tex_mask == tmask && out->ps_xsets[k - 1].tex_mask_hi == tmask_hi && out->ps_xsets[k - 1].smp_mask == smask && !memcmp(out->ps_xsets[k - 1].tex, tex, n * sizeof *tex) &&
           !memcmp(out->ps_xsets[k - 1].smp, smp, ns * sizeof *smp);
}


/* P9HANG round 28: a pipeline whose render target 0 blends with BLEND_FACTOR / INV_BLEND_FACTOR (or the alpha-factor pair) reads the blend constant */
static int scene_reads_blend_factor(const agx_pso_state *st)
{
    const agx_scene_blend_rt *b = &st->blend[0];
    const uint32_t f[4] = { b->src, b->dst, b->src_alpha, b->dst_alpha };
    int k;

    if (!st->have_blend || !b->enable)
        return 0;
    for (k = 0; k < 4; k++)
        if (f[k] == 14u || f[k] == 15u || f[k] == 20u || f[k] == 21u)
            return 1;
    return 0;
}

int agx_scene_build(const agx_cl *cl, uint32_t pass_index, agx_pipe_lookup_fn lookup, void *user, agx_scene *out, char *why, size_t whycap)
{
    agx_ir_pass p;
    uint32_t i, j;
    int err = 0;
    /* state in force */
    uint32_t pso = 0, topo = AGX_TOPO_UNDEFINED, vb_mask = 0;
    agx_scene_vb vb[AGX_SCENE_MAX_VB];
    agx_scene_ib ib;
    int has_vp = 0, has_sc = 0, has_tex = 0, has_smp = 0;
    agx_scene_viewport vp = {0};
    agx_scene_rect sc = {0};
    agx_scene_viewport vpa[16] = {{0}};     /* GG4U2 P.2; zeroed: an indexed set leaves the slots below it as they are, and nvp slots are copied */
    agx_scene_rect sca[16] = {{0}};
    uint32_t nvp = 0, nsc = 0;
    agx_scene_texture tex;
    agx_scene_sampler smp;
    agx_scene_texture xtex[AGX_SCENE_MAX_TEX];      /* t / s registers in force (the general pixel texture path) */
    agx_scene_sampler xsmp[AGX_SCENE_MAX_SMP];
    uint64_t xtex_mask = 0, xtex_mask_hi = 0, xsmp_mask = 0;
    agx_scene_texture vtex[AGX_SCENE_MAX_VTEX];      /* CAPIMPL2: vertex elements in force */
    agx_scene_sampler vsmp[AGX_SCENE_MAX_VTEX];
    uint64_t vtex_mask = 0, vsmp_mask = 0;
    /* PERF.md section 8 (GenFast bit 3): the t / s registers are compared with draw 0's only when a SET_SRV / SET_SAMPLER came since the last draw (unchanged registers give the last draw's
     * answer again, and ps_varies stays set once set): the 10.5 KiB compare per draw goes (many_draws_10k: 100 MiB a pass) */
    static int ps_fast = -1;
    int ps_dirty = 1;
    int has_bf = 0;
    uint32_t sref = 0;
    uint32_t occl_slot1 = 0;
    uint64_t occl_va = 0;
    float bf[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    uint64_t cbv_va[3] = { 0, 0, 0 }, pcbv_va[3] = { 0, 0, 0 };
    agx_psimg pimg[AGX_CL_MAX_PSIMG] = { { 0 } };                    /* CAPIMPL5: pixel RW textures in force (AGX_OP_SET_PSIMG) */
    uint32_t pimg_mask = 0;
    uint64_t xcbv_va[14] = { 0 }, xpcbv_va[14] = { 0 };            /* BINDLIM: vertex b3..b13 / pixel b2..b13 (AGX_CBV_VSX / AGX_CBV_PSX) */      /* vertex-stage / pixel-stage b0.. (a slot of both stages sets both) */
    struct { uint64_t va; uint32_t size; } srvb[AGX_SCENE_MAX_TEX];      /* root SRV buffers t<n> in force (AGX_OP_SET_SRV_BUF) */
    uint64_t srvb_mask = 0, srvb_mask_hi = 0;
    uint32_t rc_n[3] = { 0, 0, 0 }, rc_w[3][16];
    agx_bind_layout all_cbv;                 /* the DDI resolved every recorded CBV to its b register already: all three slots are served */

    if (ps_fast < 0)
        ps_fast = (agx_kmt_knob("AGXUMD_GENFAST", "GenFast", AGXUMD_DEF_GENFAST) >> 3) & 1;
    memset(&all_cbv, 0, sizeof all_cbv);
    memset(rc_w, 0, sizeof rc_w);
    memset(srvb, 0, sizeof srvb);
    all_cbv.cbv_param[0] = all_cbv.cbv_param[1] = all_cbv.cbv_param[2] = 0;
    memset(out, 0, offsetof(agx_scene, ps_xsets));   /* P-3: draws[] (10240 entries) is cleared one draw at a time; D.25: a set of ps_xsets is written whole when it is added */
    if (why && whycap)
        why[0] = 0;
    if (agx_cl_get_pass(cl, pass_index, &p) != 0) {
        fail(why, whycap, "pass %u does not exist (the list has %u)", pass_index, agx_cl_pass_count(cl));
        return -1;
    }
    memset(vb, 0, sizeof vb);
    memset(&ib, 0, sizeof ib);
    memset(&vp, 0, sizeof vp);
    memset(&sc, 0, sizeof sc);
    memset(&tex, 0, sizeof tex);
    memset(&smp, 0, sizeof smp);
    memset(xtex, 0, sizeof xtex);
    memset(xsmp, 0, sizeof xsmp);
    memset(vtex, 0, sizeof vtex);
    memset(vsmp, 0, sizeof vsmp);

    out->pass_index = pass_index;
    out->num_rt = p.ex.num_rt;
    for (i = 0; i < p.ex.num_rt; i++)
        put_target(&out->rt[i], &p.ex.rt[i], p.ex.rt_load[i], p.ex.rt_clear[i]);
    if (p.ex.has_dsv) {
        const agx_target *t = &p.ex.dsv;

        out->depth.present = 1;
        out->depth.gpu_va = t->gpu_va;
        out->depth.size_bytes = t->size_bytes;
        out->depth.width = t->width;
        out->depth.height = t->height;
        out->depth.pitch_bytes = t->pitch_bytes;
        out->depth.dxgi_format = t->dxgi_format;
        out->depth.layout = t->layout;
        out->depth.resource_id = t->resource_id;
        out->depth.depth_load = p.ex.depth_load;
        out->depth.stencil_load = p.ex.stencil_load;
        out->depth.clear_depth = p.ex.depth_clear;
        out->depth.clear_stencil = p.ex.stencil_clear;
        out->depth.zv = t->zv;
        out->depth.read_only = t->ro_depth;
        out->depth.samples = t->ms.samples;     /* MSDEPTH */
    }

    for (j = p.first_op + 1; j < cl->count && cl->ops[j].kind != AGX_OP_END_PASS; j++) {
        const agx_op *o = &cl->ops[j];

        switch (o->kind) {
        case AGX_OP_SET_PIPELINE: pso = o->u.pipeline.pso_id; break;
        case AGX_OP_SET_TOPOLOGY: topo = (uint32_t)o->u.topology; break;
        case AGX_OP_SET_VERTEX_BUFFER:
            if (o->u.vb.slot < AGX_SCENE_MAX_VB) {
                vb[o->u.vb.slot].gpu_va = o->u.vb.gpu_va;
                vb[o->u.vb.slot].size_bytes = o->u.vb.size_bytes;
                vb[o->u.vb.slot].stride_bytes = o->u.vb.stride_bytes;
                vb_mask |= 1u << o->u.vb.slot;
            }
            break;
        case AGX_OP_SET_INDEX_BUFFER:
            ib.gpu_va = o->u.ib.gpu_va;
            ib.size_bytes = o->u.ib.size_bytes;
            ib.format = o->u.ib.format;
            break;
        case AGX_OP_SET_VIEWPORT:
            has_vp = 1;
            vp.x = o->u.viewport.x; vp.y = o->u.viewport.y; vp.w = o->u.viewport.w; vp.h = o->u.viewport.h;
            vp.zmin = o->u.viewport.zmin; vp.zmax = o->u.viewport.zmax;
            vpa[0] = vp;
            nvp = 1;
            break;
        case AGX_OP_SET_VIEWPORT_N:
            if (o->u.vpn.index > 0 && o->u.vpn.index < 16) {
                agx_scene_viewport *q = &vpa[o->u.vpn.index];

                q->x = o->u.vpn.vp.x; q->y = o->u.vpn.vp.y; q->w = o->u.vpn.vp.w; q->h = o->u.vpn.vp.h; q->zmin = o->u.vpn.vp.zmin; q->zmax = o->u.vpn.vp.zmax;
                if (nvp <= o->u.vpn.index)
                    nvp = o->u.vpn.index + 1;
            }
            break;
        case AGX_OP_SET_SCISSOR_N:
            if (o->u.scn.index > 0 && o->u.scn.index < 16) {
                agx_scene_rect *q = &sca[o->u.scn.index];

                q->left = o->u.scn.rc.left; q->top = o->u.scn.rc.top; q->right = o->u.scn.rc.right; q->bottom = o->u.scn.rc.bottom;
                if (nsc <= o->u.scn.index)
                    nsc = o->u.scn.index + 1;
            }
            break;
        case AGX_OP_SET_SCISSOR:
            has_sc = 1;
            sc.left = o->u.scissor.left; sc.top = o->u.scissor.top; sc.right = o->u.scissor.right; sc.bottom = o->u.scissor.bottom;
            sca[0] = sc;
            nsc = 1;
            break;
        case AGX_OP_SET_SRV: {
            const agx_srv *s = &o->u.srv.srv;
            const uint32_t vk = o->u.srv.reg & ~AGX_CL_VS_REG;
            const int vs = (o->u.srv.reg & AGX_CL_VS_REG) && vk < AGX_SCENE_MAX_VTEX;
            agx_scene_texture *t = vs ? &vtex[vk] : &xtex[o->u.srv.reg < AGX_SCENE_MAX_TEX ? o->u.srv.reg : 0];

            if (!vs && o->u.srv.reg >= AGX_SCENE_MAX_TEX)
                break;
            memset(t, 0, sizeof *t);
            t->resource_id = s->resource_id;
            t->gpu_va = s->gpu_va;
            t->size_bytes = s->size_bytes;
            t->width = s->width;
            t->height = s->height;
            t->pitch_bytes = s->pitch_bytes;
            t->dxgi_format = s->dxgi_format;
            t->view_format = s->view_format;
            t->layout = s->layout;
            t->linrt = s->linrt;
            t->nocomp = s->nocomp;
            t->mip_levels = s->mip_levels;
            t->most_detailed_mip = s->most_detailed_mip;
            t->swizzle = s->swizzle;
            t->layers = s->layers;
            t->res_mips = s->res_mips;
            t->is_array = s->is_array;
            t->null_view = s->null_view;
            t->desc_valid = s->desc_valid;
            if (t->desc_valid)
                memcpy(t->desc, s->desc, sizeof t->desc);
            if (!t->null_view && !t->desc_valid) {
                find_upload(cl, p.first_op, t);
                if (view_rebase(t, s->most_detailed_mip, s->first_slice) != 0) {
                    agx_scene_texture z;

                    memset(&z, 0, sizeof z);
                    z.null_view = 1;
                    z.is_array = t->is_array;
                    z.layers = t->layers;
                    z.mip_levels = 1;
                    z.swizzle = t->swizzle;
                    *t = z;
                }
            }
            if (vs) {
                vtex_mask |= 1ull << vk;
                break;
            }
            if (o->u.srv.reg < 64u)
                xtex_mask |= 1ull << o->u.srv.reg;
            else
                xtex_mask_hi |= 1ull << (o->u.srv.reg - 64u);
            ps_dirty = 1;
            if (o->u.srv.reg == 0) {
                has_tex = 1;
                tex = *t;
            }
            break;
        }
        case AGX_OP_SET_CBV:
            if (o->u.cbv.slot < 3) {
                uint32_t s = o->u.cbv.slot, n = o->u.cbv.nwords > 16 ? 16 : o->u.cbv.nwords;

                cbv_va[s] = pcbv_va[s] = n ? 0 : o->u.cbv.gpu_va;
                rc_n[s] = n;
                memcpy(rc_w[s], o->u.cbv.w, n * sizeof(uint32_t));
            } else if (o->u.cbv.slot >= 8 && o->u.cbv.slot < 11) {          /* AGX_CBV_VS(n): the vertex stage only */
                cbv_va[o->u.cbv.slot - 8] = o->u.cbv.gpu_va;
                rc_n[o->u.cbv.slot - 8] = 0;
            } else if (o->u.cbv.slot >= 16 && o->u.cbv.slot < 18) {         /* AGX_CBV_PS(n): the pixel stage only */
                pcbv_va[o->u.cbv.slot - 16] = o->u.cbv.gpu_va;
            } else if (o->u.cbv.slot >= AGX_CBV_VSX(3) && o->u.cbv.slot < AGX_CBV_VSX(AGX_CBV_NB)) {
                xcbv_va[o->u.cbv.slot - AGX_CBV_VSX(0)] = o->u.cbv.gpu_va;
            } else if (o->u.cbv.slot >= AGX_CBV_PSX(2) && o->u.cbv.slot < AGX_CBV_PSX(AGX_CBV_NB)) {
                xpcbv_va[o->u.cbv.slot - AGX_CBV_PSX(0)] = o->u.cbv.gpu_va;
            }
            break;
        case AGX_OP_SET_SRV_BUF:
            if (o->u.srvb.reg < AGX_SCENE_MAX_TEX) {
                srvb[o->u.srvb.reg].va = o->u.srvb.gpu_va;
                srvb[o->u.srvb.reg].size = o->u.srvb.size_bytes;
                if (o->u.srvb.reg < 64u)
                    srvb_mask |= 1ull << o->u.srvb.reg;
                else
                    srvb_mask_hi |= 1ull << (o->u.srvb.reg - 64u);
            }
            break;
        case AGX_OP_SET_STENCIL_REF:
            sref = o->u.stencil_ref;
            break;
        case AGX_OP_SET_OCCL:
            occl_slot1 = o->u.occl.slot1;
            occl_va = o->u.occl.va;
            break;
        case AGX_OP_SET_PSIMG:
            if (o->u.psimg.k < AGX_CL_MAX_PSIMG) {
                pimg[o->u.psimg.k] = o->u.psimg;
                pimg_mask |= 1u << o->u.psimg.k;
            }
            break;
        case AGX_OP_SET_BLEND_FACTOR:
            has_bf = 1;
            memcpy(bf, o->u.blend_factor, sizeof bf);
            break;
        case AGX_OP_SET_SAMPLER:
            if ((o->u.sampler.reg & AGX_CL_VS_REG) && (o->u.sampler.reg & ~AGX_CL_VS_REG) < AGX_SCENE_MAX_VTEX) {      /* CAPIMPL2: a vertex element */
                vsmp[o->u.sampler.reg & ~AGX_CL_VS_REG] = o->u.sampler.smp;
                vsmp_mask |= 1ull << (o->u.sampler.reg & ~AGX_CL_VS_REG);
                break;
            }
            if (o->u.sampler.reg >= AGX_SCENE_MAX_SMP)
                break;
            xsmp[o->u.sampler.reg] = o->u.sampler.smp;
            xsmp_mask |= 1ull << o->u.sampler.reg;
            ps_dirty = 1;
            if (o->u.sampler.reg == 0) {
                has_smp = 1;
                smp = o->u.sampler.smp;
            }
            break;
        case AGX_OP_DRAW:
        case AGX_OP_DRAW_INDEXED: {
            agx_scene_draw *d;

            if (out->ndraws == AGX_SCENE_MAX_DRAWS) {
                fail1(why, whycap, "more than %u draws in one pass", AGX_SCENE_MAX_DRAWS);
                out->fail_kind = AGX_G1F_SPLIT;
                out->fail_draw = out->ndraws;
                return -1;
            }
            d = &out->draws[out->ndraws++];
            memset(d, 0, sizeof *d);
            d->indexed = o->kind == AGX_OP_DRAW_INDEXED;
            d->topology = o->u.draw.topology;
            d->count = o->u.draw.vertex_count;
            d->instance_count = o->u.draw.instance_count;
            d->first = o->u.draw.first_vertex;
            d->base_vertex = o->u.draw.base_vertex;
            d->first_instance = o->u.draw.first_instance;
            d->pipeline = pso ? pipe_index(out, pso, lookup, user, why, whycap, &err) : 0xffffffffu;
            if (err) {
                out->fail_kind = out->npipes == AGX_SCENE_MAX_PIPES && pso ? AGX_G1F_SPLIT : AGX_G1F_DRAW;   /* a full pipeline table: the next pass starts at this draw; an unknown pipeline: this draw goes */
                out->fail_draw = out->ndraws - 1;
                return -1;
            }
            d->vb_mask = vb_mask;
            /* D3D11 keeps every binding until it is replaced: a slot another pipeline's layout used (D2D / DWM bind slot 1 for instance data) stays bound while a pipeline that reads slot 0 only draws.  The draw's
             * vertex buffers are the slots its pipeline's layout names; a pipeline without a layout (the base captures, vertex-ID draws) keeps the mask as recorded. */
            if (d->pipeline != 0xffffffffu && out->pipes[d->pipeline].vs_no_fetch)
                d->vb_mask = 0;                  /* a vertex-ID program fetches nothing: whatever was left bound is not its input (an SRV pull sets its cell below) */
            else if (d->pipeline != 0xffffffffu && out->pipes[d->pipeline].nelem) {
                const agx_scene_pipeline *pp = &out->pipes[d->pipeline];
                uint32_t used = 0, e;

                for (e = 0; e < pp->nelem && e < AGX_SCENE_MAX_ELEMS; e++)
                    if (pp->elem[e].slot < 32u)
                        used |= 1u << pp->elem[e].slot;
                d->vb_mask &= used;
            }
            /* SMALLS (combined_clip_and_cull_distances: the test's 9-element layout, slot 1 left bound, then draw_color_quad's position-only program): a program whose compile read no slot but 0 (no slot-1 fetch,
             * no slot table) has no use for the other slots of its layout, so they leave the mask (the generator refuses "vertex buffers in slot mask 0x3: only slot 0 is read" otherwise) */
            if (d->pipeline != 0xffffffffu && !out->pipes[d->pipeline].vt.n)
                d->vb_mask &= out->pipes[d->pipeline].vs_stride1 ? 3u : 1u;
            memcpy(d->vb, vb, sizeof d->vb);
            if (d->pipeline != 0xffffffffu && out->pipes[d->pipeline].vt.n) {
                /* GG4U2 V.2: the slot pointer table of the draw, entry i = the i-th used slot.  The IASetVertexBuffers offset is already in gpu_va; a per-instance slot starts at StartInstanceLocation (SR_INSTID counts
                 * from 0).  A used slot with no buffer leaves its entry 0 (the generator refuses the draw by name) */
                const agx_scene_vtab *vt = &out->pipes[d->pipeline].vt;
                uint32_t q;

                d->vtab_n = vt->n;
                for (q = 0; q < vt->n; q++) {
                    const uint32_t s = vt->slot[q];

                    d->vtab[q] = (d->vb_mask >> s & 1u) && vb[s].gpu_va ? vb[s].gpu_va + (vt->step[q] ? (uint64_t)d->first_instance * vb[s].stride_bytes : 0u) : 0u;
                }
            }
            if (d->pipeline != 0xffffffffu && out->pipes[d->pipeline].vs_srv) {
                uint32_t r = out->pipes[d->pipeline].vs_srv - 1;       /* the vertex shader pulls from t<r>: that root buffer is the vertex buffer 0 cell (U0/8) of this draw, stride 0 = pulled */

                if (r < AGX_SCENE_MAX_TEX && ((r < 64u ? srvb_mask >> r : srvb_mask_hi >> (r - 64u)) & 1ull)) {
                    d->vb[0].gpu_va = srvb[r].va;
                    d->vb[0].size_bytes = srvb[r].size;
                    d->vb[0].stride_bytes = 0;
                    d->vb_mask = (d->vb_mask & ~1u) | 1u;
                } else {
                    fail1(why, whycap, "the vertex shader of the pipeline pulls from the root SRV t%u, which is not set in the pass", r);
                    out->fail_kind = AGX_G1F_DRAW;
                    out->fail_draw = out->ndraws - 1;
                    return -1;
                }
            }
            d->ib = ib;
            d->has_viewport = has_vp;
            d->viewport = vp;
            d->has_scissor = has_sc;
            d->scissor = sc;
            d->nvp = has_vp ? nvp : 0;
            d->nsc = has_sc ? nsc : 0;
            if (nvp > 1)
                memcpy(d->vp, vpa, nvp * sizeof vpa[0]);
            if (nsc > 1)
                memcpy(d->sc, sca, nsc * sizeof sca[0]);
            d->has_texture = has_tex;
            d->texture = tex;
            d->has_sampler = has_smp;
            d->sampler = smp;
            /* a program of the template texture path samples THE texture whatever register its HLSL names (gpubench: t2 / s3): when only one t / s register is bound it is the template's t0 / s0 */
            if (!has_tex && xtex_mask && !xtex_mask_hi && !(xtex_mask & (xtex_mask - 1))) {
                uint32_t r = 0;

                while (!(xtex_mask >> r & 1ull)) r++;
                d->has_texture = 1;
                d->texture = xtex[r];
            }
            if (!has_smp && xsmp_mask && !(xsmp_mask & (xsmp_mask - 1))) {
                uint32_t r = 0;

                while (!(xsmp_mask >> r & 1ull)) r++;
                d->has_sampler = 1;
                d->sampler = xsmp[r];
            }
            if (out->ndraws == 1) {
                out->ps_img_mask = pimg_mask;
                memcpy(out->ps_img, pimg, sizeof pimg);
            } else if (pimg_mask != out->ps_img_mask || memcmp(pimg, out->ps_img, sizeof pimg))
                out->ps_img_varies = 1;
            if (out->ndraws == 1) {
                out->vs_tex_mask = vtex_mask;
                out->vs_smp_mask = vsmp_mask;
                memcpy(out->vs_tex, vtex, sizeof vtex);
                memcpy(out->vs_smp, vsmp, sizeof vsmp);
            } else if ((vtex_mask | vsmp_mask) && (vtex_mask != out->vs_tex_mask || vsmp_mask != out->vs_smp_mask || memcmp(vtex, out->vs_tex, sizeof vtex) || memcmp(vsmp, out->vs_smp, sizeof vsmp)))
                out->vs_varies = 1;
            if (out->ndraws == 1) {
                out->ps_tex_mask = xtex_mask;
                out->ps_tex_mask_hi = xtex_mask_hi;
                out->ps_smp_mask = xsmp_mask;
                memcpy(out->ps_tex, xtex, agx_cl_tex_limit() * sizeof xtex[0]);
                memcpy(out->ps_smp, xsmp, agx_cl_smp_limit() * sizeof xsmp[0]);
                out->ps_nsets = 1;
                d->ps_set = 0;
            } else if (!ps_dirty) {
                d->ps_set = out->draws[out->ndraws - 2].ps_set;
            } else {
                /* D.25: the draw's register set: the last draw's, an earlier one, or a new one (a later draw rebinds other views: DWM's mask + content quads, per-draw samplers) */
                uint32_t k = out->draws[out->ndraws - 2].ps_set, n;

                if (!ps_set_equal(out, k, xtex_mask, xtex_mask_hi, xsmp_mask, xtex, xsmp)) {
                    for (k = 0; k < out->ps_nsets && !ps_set_equal(out, k, xtex_mask, xtex_mask_hi, xsmp_mask, xtex, xsmp); k++)
                        ;
                    if (k == out->ps_nsets) {
                        n = out->ps_nsets;
                        if (n == AGX_SCENE_MAX_PSSETS) {
                            if (!out->ps_sets_over)
                                out->fail_draw = out->ndraws - 1;   /* GG3L: the first draw over the limit (read by the generator's refusal, fail_kind stays 0 on a built scene) */
                            out->ps_sets_over = 1;
                            k = n - 1;
                        } else {
                            agx_scene_psset *x = &out->ps_xsets[n - 1];

                            x->tex_mask = xtex_mask;
                            x->tex_mask_hi = xtex_mask_hi;
                            x->smp_mask = xsmp_mask;
                            memcpy(x->tex, xtex, agx_cl_tex_limit() * sizeof xtex[0]);
                            memcpy(x->smp, xsmp, agx_cl_smp_limit() * sizeof xsmp[0]);
                            out->ps_nsets = n + 1;
                        }
                    }
                }
                d->ps_set = k;
                if (k != 0)
                    out->ps_varies = 1;
            }
            ps_dirty = !ps_fast;
            d->has_blend_factor = has_bf;
            memcpy(d->blend_factor, bf, sizeof bf);
            d->stencil_ref = sref;
            if (occl_slot1 && (!out->vis_va || out->vis_va == occl_va)) {      /* G7IMPLA2 / G7DECA 6: one buffer per pass, the slot is the draw's query_index; a second buffer in one pass counts nothing */
                d->vis = 1;
                d->vis_slot = occl_slot1 - 1u;
                out->vis_va = occl_va;
            }
            memcpy(d->rc_n, rc_n, sizeof rc_n);
            memcpy(d->rc_w, rc_w, sizeof rc_w);
            agx_bind_vs_uniforms(&all_cbv, (d->vb_mask & 1u) ? d->vb[0].gpu_va : 0, cbv_va, d->indexed ? (uint32_t)d->base_vertex : d->first, d->first_instance, d->vs_uni);
            if (d->pipeline != 0xffffffffu && out->pipes[d->pipeline].vs_stride1 && (d->vb_mask & 2u)) {
                /* P9HANG round 23: vertex buffer slot 1 in the CBV b2 cell (the program does not read b2: refused at CreatePipelineState otherwise); per instance it starts at the base instance
                 * (SR_INSTID counts from 0, D3D fetches instance data from StartInstanceLocation) */
                const agx_scene_pipeline *pp1 = &out->pipes[d->pipeline];
                uint64_t va1 = d->vb[1].gpu_va + (pp1->vs_inst1 ? (uint64_t)d->first_instance * pp1->vs_stride1 : 0u);

                d->vs_uni[6] = (uint32_t)va1;
                d->vs_uni[7] = (uint32_t)(va1 >> 32);
            }
            agx_bind_ps_uniforms(&all_cbv, pcbv_va, d->fs_uni);
            {   /* BINDLIM: vertex b3..b13 = U10/8..U30/8, pixel b2..b13 = U8/8..U30/8 (agx3_binding.h AGX3_BL_*) */
                uint32_t n;

                memset(d->vs_unix, 0, sizeof d->vs_unix);
                memset(d->fs_unix, 0, sizeof d->fs_unix);
                for (n = 3; n < AGX_CBV_NB; n++) {
                    d->vs_unix[2 * (n + 2) - 10] = (uint32_t)xcbv_va[n];
                    d->vs_unix[2 * (n + 2) - 9] = (uint32_t)(xcbv_va[n] >> 32);
                }
                for (n = 2; n < AGX_CBV_NB; n++) {
                    d->fs_unix[2 * (n + 2) - 8] = (uint32_t)xpcbv_va[n];
                    d->fs_unix[2 * (n + 2) - 7] = (uint32_t)(xpcbv_va[n] >> 32);
                }
            }
            if (d->pipeline != 0xffffffffu && scene_reads_blend_factor(&out->pipes[d->pipeline].state)) {
                /* P9HANG round 28 (oracle bc_tex*): the blend constant is U4..U7 (r, g, b, a) of the pixel window, clamped to [0, 1] (the saturation of Apple's preamble); a program that reads it
                 * reads no CBV (refused at CreatePipelineState), so the window words are free.  The r_bl_const block loads U7 from here too (alpha), a window block all four */
                uint32_t q;

                for (q = 0; q < 4; q++) {
                    float v = has_bf ? bf[q] : 1.0f;

                    v = !(v > 0.0f) ? 0.0f : v > 1.0f ? 1.0f : v;
                    memcpy(&d->fs_uni[4 + q], &v, 4);
                }
            }
            break;
        }
        default:
            break;
        }
    }
    (void)topo;
    if (out->depth.present && out->num_rt > 0 && !out->depth.zv.on && !out->depth.read_only &&
        out->depth.depth_load == AGX_SCENE_LOAD && out->depth.stencil_load == AGX_SCENE_LOAD) {
        /* S1-W1 DROPZ (Wine clear_during_render section 3): a pass whose depth target is only Loaded and no draw tests / writes depth or stencil (DepthEnable FALSE, StencilEnable FALSE,
         * or no pipeline state) is built with no depth attachment: the colour Clear + depth Load pair of the generator has no capture (refused whole by the KMD, E_USER_VALUE), the plain colour
         * pass does.  A Load + Store of a plane no draw touches leaves the memory as it was, so nothing is lost */
        uint32_t k, use = 0;

        for (k = 0; k < out->ndraws && !use; k++) {
            const agx_scene_draw *dk = &out->draws[k];

            if (dk->pipeline != 0xffffffffu) {
                const agx_pso_state *st = &out->pipes[dk->pipeline].state;

                use = st->depth_enable || st->stencil_enable;
            }
        }
        if (!use) {
            out->depth.present = 0;
            memset(&out->depth, 0, sizeof out->depth);
        }
    }
    return 0;
}
