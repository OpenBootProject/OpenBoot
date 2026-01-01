// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* scene_drive.c - see scene_drive.h */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "scene_drive.h"

static void on_err(void *user, int err) { (void)user; (void)err; }

static const agx_front_elem vtx_layout[3] = {
    { 0, 0, AGX_DXGI_R32G32B32A32_FLOAT, 0, 0, 0 }, { 0, 16, AGX_DXGI_R32G32B32A32_FLOAT, 0, 1, 0 }, { 0, 32, AGX_DXGI_R32G32_FLOAT, 0, 2, 0 },
};

static int fail(sd_fixture *fx, const char *fmt, const char *a)
{
    snprintf(fx->why, sizeof fx->why, fmt, a);
    return -1;
}

static uint32_t tex_hash32(uint32_t x)
{
    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
    return x;
}

/* the sampled texture of the fixture: format / size / levels (sd_tex or the batch's 16x16 RGBA8, 5 levels) and the bytes per texel */
static void tex_params(uint32_t *dxgi, uint32_t *w, uint32_t *h, uint32_t *nlv, uint32_t *bpp)
{
    *dxgi = sd_tex.on ? sd_tex.dxgi : AGX_DXGI_R8G8B8A8_UNORM;
    *w = sd_tex.on ? sd_tex.w : 16; *h = sd_tex.on ? sd_tex.h : 16; *nlv = sd_tex.on ? sd_tex.levels : 5;
    {
        const agx_gen1_texfmt *tf = agx_gen1_tex_format(*dxgi);

        *bpp = tf ? tf->bpp : agx_front_format_bytes(*dxgi);              /* a block format: bytes per BLOCK */
    }
}

/* py texstate.level_image: the block generators of the description (bc1_blocks, bc3_blocks) */
static void bc_block(uint32_t dxgi, uint32_t k, uint8_t *b)
{
    if (dxgi == AGX_DXGI_BC1_UNORM) {
        uint32_t h = tex_hash32(k);

        b[0] = 0x00; b[1] = 0xf8; b[2] = 0x1f; b[3] = 0x00;
        b[4] = (uint8_t)h; b[5] = (uint8_t)(h >> 8); b[6] = (uint8_t)(h >> 16); b[7] = (uint8_t)(h >> 24);
    } else {
        uint32_t h = tex_hash32(k);

        memset(b, 0, 16);
        b[0] = 0xff; b[1] = 0x20;
        for (uint32_t i = 2; i < 8; i++)
            b[i] = (uint8_t)(tex_hash32(k * 8 + i) & 0xff);
        b[8] = 0x00; b[9] = 0xf8; b[10] = 0x1f; b[11] = 0x00;
        b[12] = (uint8_t)h; b[13] = (uint8_t)(h >> 8); b[14] = (uint8_t)(h >> 16); b[15] = (uint8_t)(h >> 24);
    }
}

/* the footprint's row pitch of a level: 256-byte aligned (D3D12_TEXTURE_DATA_PITCH_ALIGNMENT), at least 256 */
static uint32_t level_pitch(uint32_t lw, uint32_t bpp)
{
    uint32_t p = (lw * bpp + 255u) & ~255u;

    return p ? p : 256u;
}

static int make_shader(sd_fixture *fx, agx_shader_stage st, const char *text, agx_front_shader *out)
{
    size_t n = strlen(text);

    if (agx_front_has_generator(fx->front) || agx_front_has_gen1(fx->front))
        return agx_front_shader_create(fx->front, st, text, n, out) == 0 ? 0 : fail(fx, "CreateShader of %s refused", text);
    memset(out, 0, sizeof *out);                          /* no generator = no cache: the front keeps the description whatever the shaders are */
    out->stage = st;
    out->code = (uint8_t *)malloc(n);
    memcpy(out->code, text, n);
    out->size = n;
    out->key = agx_shader_key(text, n);
    return 0;
}

sd_target_override sd_override;
const agx_rtview *sd_rtv;
int sd_pitch0;     /* RTVGEN: the target's pitch as the d3d11 path described an rtview target in package 195 (0), not the bridge convention (width * bpp) */
int sd_load;
int sd_mrt, sd_mrt_vary;
uint64_t sd_mrt_va[8];
sd_depth_override sd_depth;
int sd_topology, sd_topology2;
int sd_front_ccw;
int sd_idx_split;
sd_tex_override sd_tex;

int sd_open(sd_fixture *fx, const s3_scene_def *def, const agx_front_config *cfg, uint64_t rt_va, uint64_t depth_va)
{
    uint32_t i, vb_bytes = def->nvb_words * 4, ib_bytes = def->nidx * def->index_bytes, heap_bytes;
    void *cpu = NULL;
    agx_viewport vp;
    agx_front_pso_desc d;
    agx_pso_state pst;
    agx_vertex_buffer vbv;
    uint32_t cur_pso = 0;
    const uint32_t tw = sd_override.width, th = sd_override.height, tdxgi = sd_override.dxgi_format;

    memset(fx, 0, sizeof *fx);
    fx->def = def;
    fx->sc = (agx_scene *)malloc(sizeof *fx->sc);
    fx->k = agx_kmt_fake_open();
    fx->front = agx_front_create(fx->k, cfg);
    if (!fx->front || !fx->sc || !fx->k)
        return fail(fx, "%s", "cannot open the fixture");
    /* the application's resources */
    {
        const agx_gen1_rtfmt *rf = agx_gen1_rt_format(tw ? tdxgi : AGX_DXGI_R8G8B8A8_UNORM);
        agx_gen1_rtsize rs, ds;

        if (!rf || agx_gen1_rt_size(rf, tw ? tw : 64, th ? th : 64, &rs) != 0 || agx_gen1_depth_size(tw ? tw : 64, th ? th : 64, &ds) != 0)
            return fail(fx, "%s", "target size / format");
        if (tw && depth_va == AGX_GEN1_DEPTH_VA)
            depth_va = agx_gen1_depth_va(rs.alloc);
        if (agx_kmt_alloc_buffer_at(fx->k, rt_va, sd_rtv ? (uint32_t)sd_rtv->alloc_bytes : tw ? rs.alloc : 0x8000, AGX_ALLOC_KIND_TARGET, 0, NULL, &fx->rt) != 0)
            return fail(fx, "%s", "render target allocation");
        memset(&fx->tgt, 0, sizeof fx->tgt);
        if (sd_rtv)
            fx->tgt.rtv = *sd_rtv;                                      /* RTVFIX: the target is that view of its allocation (sd_override gives the level's extent) */
        fx->tgt.gpu_va = fx->rt.gpu_va; fx->tgt.size_bytes = fx->rt.size; fx->tgt.width = tw ? tw : 64; fx->tgt.height = th ? th : 64;
        fx->tgt.pitch_bytes = fx->tgt.width * rf->bpp;                  /* the bridge convention (rpl2bridge: width * bpp) */
        if (sd_pitch0)
            fx->tgt.pitch_bytes = 0;
        fx->tgt.format = rf->abi; fx->tgt.resource_id = 1; fx->tgt.layout = AGX_LAYOUT_COMPRESSED; fx->tgt.dxgi_format = rf->dxgi;
        fx->tgts[0] = fx->tgt;
        for (i = 1; sd_mrt > 1 && i < (uint32_t)sd_mrt && i < 8; i++) {
            const uint64_t va = sd_mrt_va[i] ? sd_mrt_va[i] : rt_va + 0x10000ull * i;

            if (agx_kmt_alloc_buffer_at(fx->k, va, tw ? rs.alloc : 0x8000, AGX_ALLOC_KIND_TARGET, 0, NULL, &fx->rtx[i - 1]) != 0)
                return fail(fx, "%s", "colour target allocation (sd_mrt)");
            fx->tgts[i] = fx->tgt;
            fx->tgts[i].gpu_va = fx->rtx[i - 1].gpu_va;
            fx->tgts[i].size_bytes = fx->rtx[i - 1].size;
            fx->tgts[i].resource_id = 10 + i;
        }
        if (def->depth) {
            agx_gen1_zls zl;
            const uint32_t zdx = sd_depth.dsv_dxgi ? sd_depth.dsv_dxgi : AGX_DXGI_D32_FLOAT;

            if (agx_gen1_zls_size(zdx, tw ? tw : 64, th ? th : 64, &zl) != 0)
                zl.alloc = 0x8000;
            if (agx_kmt_alloc_buffer_at(fx->k, depth_va, (tw || agx_gen1_zs_class(zdx) == 2) ? zl.alloc : 0x8000, AGX_ALLOC_KIND_TARGET, 0, NULL, &fx->dep) != 0)
                return fail(fx, "%s", "depth target allocation");
            memset(&fx->dsv, 0, sizeof fx->dsv);
            fx->dsv.gpu_va = fx->dep.gpu_va; fx->dsv.size_bytes = fx->dep.size; fx->dsv.width = tw ? tw : 64; fx->dsv.height = th ? th : 64; fx->dsv.pitch_bytes = fx->dsv.width * 4;
            fx->dsv.format = AGX_FMT_RGBA8_UNORM; fx->dsv.resource_id = 2; fx->dsv.layout = AGX_LAYOUT_COMPRESSED; fx->dsv.dxgi_format = sd_depth.dsv_dxgi ? sd_depth.dsv_dxgi : AGX_DXGI_D32_FLOAT;
            fx->dsv.ro_depth = (uint32_t)sd_depth.ro_depth;      /* G4A S3: a read-only depth view */
        }
    }
    heap_bytes = (vb_bytes + 0xff) & ~0xffu;
    heap_bytes = (heap_bytes + ib_bytes + 0x3fff) & ~0x3fffu;
    if (agx_kmt_alloc_buffer(fx->k, heap_bytes ? heap_bytes : 0x4000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &fx->heap) != 0 || agx_kmt_lock(fx->k, &fx->heap, &cpu) != 0)
        return fail(fx, "%s", "heap allocation");
    memcpy(cpu, def->vb, vb_bytes);
    if (ib_bytes) {
        uint8_t *p = (uint8_t *)cpu + ((vb_bytes + 0xff) & ~0xffu);

        for (i = 0; i < def->nidx; i++) {
            if (def->index_bytes == 2) { p[2 * i] = (uint8_t)def->ib[i]; p[2 * i + 1] = (uint8_t)(def->ib[i] >> 8); }
            else memcpy(p + 4 * i, &def->ib[i], 4);
        }
        fx->ib_va = fx->heap.gpu_va + ((vb_bytes + 0xff) & ~0xffu);
    }
    agx_kmt_unlock(fx->k, &fx->heap);
    agx_front_heap_register(fx->front, &fx->heap);
    /* the texture of the textured rungs: a 16x16 RGBA8 texture of 5 mip levels uploaded level by level from an upload heap (CopyTextureRegion with a D3D12 footprint: rows at 256-byte
     * pitch, levels at 512-byte aligned placements) with the batch's rule pattern; the sampler is point / clamp (bscene.TEX_RULE) */
    if (def->texture) {
        uint32_t lv, y, x, place = 0, w0, h0, nlv, bpp, txfmt;
        uint8_t *up;
        void *cpu2 = NULL;
        tex_params(&txfmt, &w0, &h0, &nlv, &bpp);
        agx_kmt_alloc_buffer(fx->k, 0x8000, AGX_ALLOC_KIND_BUFFER, 0, NULL, &fx->tex);
        if (agx_kmt_alloc_buffer(fx->k, 0x10000, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &fx->upload) != 0 || agx_kmt_lock(fx->k, &fx->upload, &cpu2) != 0)
            return fail(fx, "%s", "texture upload heap");
        up = (uint8_t *)cpu2;
        memset(up, 0, fx->upload.size);
        for (lv = 0; lv < nlv; lv++) {
            uint32_t lw = w0 >> lv ? w0 >> lv : 1u, lh = h0 >> lv ? h0 >> lv : 1u;
            const agx_gen1_texfmt *tf = agx_gen1_tex_format(txfmt);
            const uint32_t gw = tf && tf->bw > 1 ? (lw + tf->bw - 1) / tf->bw : lw, gh = tf && tf->bh > 1 ? (lh + tf->bh - 1) / tf->bh : lh;      /* the block grid of a BC level */

            for (y = 0; y < gh; y++)
                for (x = 0; x < gw; x++) {
                    uint8_t *t = up + place + y * level_pitch(gw, bpp) + bpp * x;

                    if (tf && tf->bw > 1) {            /* py texstate.level_image bc1_blocks / bc3_blocks: block k in row-major order of the grid */
                        bc_block(txfmt, y * gw + x, t);
                    } else if (txfmt == AGX_DXGI_R8G8B8A8_UNORM) {
                        t[0] = (uint8_t)(0x10 * x + 1); t[1] = (uint8_t)(0x10 * y + 2); t[2] = (uint8_t)(0x40 + 0x30 * lv + (x ^ y)); t[3] = 0xff;
                    } else {                           /* py texstate hash_bytes: byte k of the tightly packed level image */
                        for (uint32_t b = 0; b < bpp; b++)
                            t[b] = (uint8_t)(tex_hash32((y * lw + x) * bpp + b + lv * 977u) & 0xff);
                    }
                }
            place += (gh * level_pitch(gw, bpp) + 511) & ~511u;
        }
        agx_kmt_unlock(fx->k, &fx->upload);
        agx_front_heap_register(fx->front, &fx->upload);
    }
    /* shaders and pipelines: one pipeline object per depth-state object of the pass */
    if (make_shader(fx, AGX_STAGE_VERTEX, def->vsn, &fx->svs) != 0 || make_shader(fx, AGX_STAGE_PIXEL, def->psn, &fx->sps) != 0)
        return -1;
    for (i = 0; i < def->npso; i++) {
        memset(&d, 0, sizeof d);
        d.id = 1 + i; d.num_rt = sd_mrt > 1 ? (uint32_t)sd_mrt : 1u; d.rtv_format = tw ? tdxgi : AGX_DXGI_R8G8B8A8_UNORM;
        d.topology_is_triangle = sd_topology != AGX_TOPO_LINELIST && sd_topology != AGX_TOPO_LINESTRIP; d.have_layout = 1; d.nelem = 3; d.elem = vtx_layout; d.topology_type = d.topology_is_triangle ? 3u : 2u;
        for (uint32_t k = 0; k < d.num_rt && k < AGX_SCENE_MAX_RT; k++)
            d.rtv_formats[k] = d.rtv_format;
        d.dsv_format = def->depth ? (sd_depth.dsv_dxgi ? sd_depth.dsv_dxgi : AGX_DXGI_D32_FLOAT) : 0;
        agx_front_default_state(&pst);
        pst.have_raster = 1; pst.cull_mode = 1; pst.front_ccw = (uint32_t)sd_front_ccw;                           /* the application's rasterizer state: solid, no culling */
        if (def->depth) {
            pst.have_depth = 1; pst.depth_enable = 1; pst.depth_write = 1; pst.depth_func = 2;   /* LESS, write */
            if (sd_depth.on && i < 4) {
                pst.depth_enable = sd_depth.enable[i]; pst.depth_write = sd_depth.write[i]; pst.depth_func = sd_depth.func[i];
            }
            if (sd_depth.stencil) {
                pst.stencil_enable = 1;
                if (i < 4) {
                    struct agx_stencil_face *ff[2] = { &pst.stencil_front, &pst.stencil_back };

                    for (int k = 0; k < 2; k++)
                        if (sd_depth.face[i][k][0]) {
                            ff[k]->func = sd_depth.face[i][k][0]; ff[k]->fail_op = sd_depth.face[i][k][1]; ff[k]->depth_fail_op = sd_depth.face[i][k][2]; ff[k]->pass_op = sd_depth.face[i][k][3];
                        }
                    if (sd_depth.rmask[i]) pst.stencil_read_mask = sd_depth.rmask[i];
                    if (sd_depth.wmask[i]) pst.stencil_write_mask = sd_depth.wmask[i];
                }
            }
        }
        d.state = &pst;
        if (agx_front_pso_create(fx->front, &d, &fx->svs, &fx->sps) != 0)
            return fail(fx, "CreatePipelineState %s refused", def->name);
    }
    /* the command list */
    agx_flist_init(&fx->fl, fx->front, on_err, NULL);
    fx->fl_live = 1;
    vp.x = def->viewport[0] * (tw ? tw / 64.0f : 1.0f); vp.y = def->viewport[1] * (th ? th / 64.0f : 1.0f); vp.w = def->viewport[2] * (tw ? tw / 64.0f : 1.0f); vp.h = def->viewport[3] * (th ? th / 64.0f : 1.0f); vp.zmin = def->viewport[4]; vp.zmax = def->viewport[5];
    if (def->texture) {                                                /* the upload comes first: a copy never lies inside a render pass (it would end the pass the clear opens) */
        uint32_t lv, place = 0, w0, h0, nlv, bpp, txfmt;

        tex_params(&txfmt, &w0, &h0, &nlv, &bpp);
        for (lv = 0; lv < nlv; lv++) {                                 /* CopyTextureRegion per subresource: the upload path */
            uint32_t lw = w0 >> lv ? w0 >> lv : 1u, lh = h0 >> lv ? h0 >> lv : 1u;
            const agx_gen1_texfmt *tf = agx_gen1_tex_format(txfmt);
            const uint32_t gw = tf && tf->bw > 1 ? (lw + tf->bw - 1) / tf->bw : lw, gh = tf && tf->bh > 1 ? (lh + tf->bh - 1) / tf->bh : lh;
            agx_copy_texture c;

            memset(&c, 0, sizeof c);
            c.dst_resource_id = 3; c.dst_subresource = lv; c.dst_width = lw; c.dst_height = lh; c.dst_format = txfmt;
            c.src_va = fx->upload.gpu_va + place; c.src_format = txfmt; c.src_width = lw; c.src_height = lh; c.src_depth = 1;
            c.src_row_pitch = level_pitch(gw, bpp); c.src_slice_pitch = c.src_row_pitch * gh;
            agx_flist_copy_texture(&fx->fl, &c);
            place += (gh * level_pitch(gw, bpp) + 511) & ~511u;
        }
    }
    agx_flist_set_render_targets(&fx->fl, sd_mrt > 1 ? (uint32_t)sd_mrt : 1u, fx->tgts, def->depth ? &fx->dsv : NULL);
    if (!sd_load)                                                      /* agx-load: no clear = the pass loads the colour target (loadAction = Load) */
        agx_flist_clear_rtv(&fx->fl, &fx->tgt, def->clear, 0);
    for (i = 1; sd_mrt > 1 && i < (uint32_t)sd_mrt && i < 8; i++) {
        float c[4] = { def->clear[0] + (sd_mrt_vary ? 0.125f * (float)i : 0.0f), def->clear[1], def->clear[2], def->clear[3] };

        agx_flist_clear_rtv(&fx->fl, &fx->tgts[i], c, 0);
    }
    if (def->depth && !sd_depth.no_clear)
        agx_flist_clear_dsv(&fx->fl, &fx->dsv, AGX_CLEAR_DEPTH | (sd_depth.clear_stencil ? AGX_CLEAR_STENCIL : 0u), def->depth_clear, sd_depth.sclear, 0);
    if (def->texture) {
        agx_srv srv;
        agx_sampler_desc smp;
        uint32_t w0, h0, nlv, bpp, txfmt;

        tex_params(&txfmt, &w0, &h0, &nlv, &bpp);
        memset(&srv, 0, sizeof srv);
        srv.resource_id = 3; srv.gpu_va = fx->tex.gpu_va; srv.size_bytes = fx->tex.size; srv.width = w0; srv.height = h0; srv.pitch_bytes = (agx_gen1_tex_format(txfmt) && agx_gen1_tex_format(txfmt)->bw > 1) ? agx_gen1_tex_row_bytes(agx_gen1_tex_format(txfmt), w0) : w0 * bpp;
        srv.dxgi_format = txfmt; srv.view_format = txfmt; srv.layout = AGX_LAYOUT_LINEAR; srv.mip_levels = nlv; srv.swizzle = 0x1688;
        agx_flist_set_srv(&fx->fl, 0, &srv);
        memset(&smp, 0, sizeof smp);
        smp.filter = sd_tex.on ? sd_tex.filter : 0; smp.addr_u = smp.addr_v = smp.addr_w = sd_tex.on ? sd_tex.addr : 3; smp.max_anisotropy = 1; smp.compare_func = 8;
        smp.min_lod = 0.0f; smp.max_lod = 3.4028234663852886e+38f;
        agx_flist_set_sampler(&fx->fl, 0, &smp);
    }
    agx_flist_set_viewports(&fx->fl, 1, &vp);
    agx_flist_set_topology(&fx->fl, sd_topology ? sd_topology : AGX_TOPO_TRIANGLELIST);
    vbv.slot = 0; vbv.gpu_va = fx->heap.gpu_va; vbv.size_bytes = vb_bytes; vbv.stride_bytes = 48;
    agx_flist_set_vertex_buffers(&fx->fl, 0, 1, &vbv);
    if (ib_bytes)
        agx_flist_set_index_buffer(&fx->fl, fx->ib_va, ib_bytes, def->index_bytes == 2 ? 57u : 42u);
    for (i = 0; i < def->ndraws; i++) {
        const s3_draw *dr = &def->draws[i];

        if (dr->pso + 1 != cur_pso) {
            cur_pso = dr->pso + 1;
            agx_flist_set_pipeline(&fx->fl, cur_pso);
        }
        if (sd_depth.stencil && i < 8)
            agx_flist_set_stencil_ref(&fx->fl, sd_depth.sref[i]);
        if (i == 1 && sd_topology2)
            agx_flist_set_topology(&fx->fl, sd_topology2);
        if (dr->indexed && sd_idx_split && dr->count == 6) {          /* the draw's six indices as two draws of three: 1 = the second reads its own view of the buffer (+6 bytes), 2 = the same buffer */
            const uint32_t fmt = def->index_bytes == 2 ? 57u : 42u;

            agx_flist_draw_indexed(&fx->fl, 3, dr->instances, 0, (int32_t)dr->base_vertex, dr->first_instance);
            if (sd_idx_split == 1)
                agx_flist_set_index_buffer(&fx->fl, fx->ib_va + 6, ib_bytes - 6, fmt);
            agx_flist_draw_indexed(&fx->fl, 3, dr->instances, sd_idx_split == 1 ? 0 : 3, (int32_t)dr->base_vertex, dr->first_instance);
        } else if (dr->indexed)
            agx_flist_draw_indexed(&fx->fl, dr->count, dr->instances, dr->first, (int32_t)dr->base_vertex, dr->first_instance);
        else
            agx_flist_draw(&fx->fl, dr->count, dr->instances, dr->first, dr->first_instance);
    }
    agx_flist_barrier(&fx->fl, 0, 0, 0);
    if (agx_flist_close(&fx->fl) != 0)
        return fail(fx, "the list %s was refused at recording", def->name);
    if (agx_front_scene(fx->front, &fx->fl, 0, fx->sc, fx->why, sizeof fx->why) != 0)
        return -1;
    fx->ok = 1;
    return 0;
}

void sd_close(sd_fixture *fx)
{
    if (fx->fl_live)
        agx_flist_free(&fx->fl);
    agx_front_shader_free(&fx->svs);
    agx_front_shader_free(&fx->sps);
    if (fx->front)
        agx_front_destroy(fx->front);
    if (fx->k)
        agx_kmt_close(fx->k);
    free(fx->sc);
    memset(fx, 0, sizeof *fx);
}

static int sd_read_from(sd_fixture *fx, const agx_kmt_alloc *a, uint64_t va, size_t len, void *out)
{
    void *cpu = NULL;
    agx_kmt_alloc t = *a;

    if (!a->handle || va < a->gpu_va || va + len > a->gpu_va + a->size || agx_kmt_lock(fx->k, &t, &cpu) != 0 || !cpu)
        return -1;
    memcpy(out, (const uint8_t *)cpu + (va - a->gpu_va), len);
    agx_kmt_unlock(fx->k, &t);
    return 0;
}

static int sd_read(void *u, uint64_t va, size_t len, void *out)
{
    sd_fixture *fx = (sd_fixture *)u;

    return sd_read_from(fx, &fx->heap, va, len, out) == 0 || sd_read_from(fx, &fx->upload, va, len, out) == 0 ? 0 : -1;
}

static const char *sd_name(void *u, uint64_t key, int is_vertex)
{
    sd_fixture *fx = (sd_fixture *)u;

    if (is_vertex && key == fx->svs.key)
        return fx->def->vsn;
    if (!is_vertex && key == fx->sps.key)
        return fx->def->psn;
    return NULL;
}

void sd_json_ctx(sd_fixture *fx, agx_scene_json_ctx *jc)
{
    memset(jc, 0, sizeof *jc);
    jc->name = fx->def->name;
    jc->why = fx->def->why;
    jc->user = fx;
    jc->read = sd_read;
    jc->shader_name = sd_name;
}
