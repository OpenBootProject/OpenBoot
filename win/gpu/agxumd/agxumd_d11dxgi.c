// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_d11dxgi.c - see agxumd_d11dxgi.h.  D3D11-UMD-NOTES.md N1.7 / N1.8 / N3. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "agxumd_d11dxgi.h"
#include "agxumd_d11state.h"
#include "agxumd_gen1.h"
#include "agxumd_cmd.h"

static agx_d3d11_log_fn g_log;

void agx_d11dxgi_set_log(agx_d3d11_log_fn fn) { g_log = fn; }

#define LOG(...) do { if (g_log) g_log(__VA_ARGS__); } while (0)

static int32_t passthrough_hr(int32_t hr)
{
    /* DXGI_ERROR_DEVICE_REMOVED / HUNG / RESET / DRIVER_INTERNAL_ERROR and D3DDDIERR_DEVICEREMOVED */
    switch ((uint32_t)hr) {
    case 0x887A0005u: case 0x887A0006u: case 0x887A0007u: case 0x887A0020u: case 0x88760870u:
        return 1;
    default:
        return 0;
    }
}

/* ---------------- N1.8: the primary path ---------------- */

/* W3 DisplayExt: an external source (VidPnSourceId 1..4) offers the mode of its monitor (the KMD's child mode: the monitor's native one, core/agx_xdisp.h); the KMD only offers modes it can scan out, so
 * every size dxgkrnl lets DXGI ask for on that source is the source's mode. Its primary is a scan-out primary like the internal one,
 * otherwise DXGI presents by Blt and dxgkrnl refuses it ("destination must be primary", 0xC000000D, DWM marks the device in error). */
static int agx_d11_primary_ext_mode(const agx_d11_primary_in *p)
{
    return p->vidpn_source >= 1u && p->vidpn_source <= 4u && p->width >= 64u && p->height >= 64u;
}

int agx_d11_primary_eligible(const agx_d11_res *r, const agx_d11_primary_in *p, const char **why)
{
    const char *w = "scan-out";
    int ok = 0;

    if (!r || !p)
        w = "no resource";
    else if (r->dim != AGX_D11_DIM_TEXTURE2D || r->mips != 1 || r->array != 1 || r->samples > 1 || !(r->bind & AGX_D11_BIND_PRESENT))
        w = "not a single-sample Texture2D with BIND_PRESENT, mips 1, array 1";
    else if (r->dxgi_format != 87u && r->dxgi_format != 88u && r->dxgi_format != 91u)
        w = "format is not B8G8R8A8 / B8G8R8X8 / B8G8R8A8_SRGB (SHOW format 2)";
    else if (r->width != p->width || r->height != p->height)
        w = "resource size differs from the mode (a scaled mode: DXGI blits)";
    else if (p->panel_w && !agx_d11_primary_ext_mode(p) && (p->width != p->panel_w || p->height != p->panel_h))
        w = "mode is not the whole panel (a slot flip needs the whole panel)";
    else if (p->rotation > AGX_D11_ROTATION_IDENTITY)
        w = "rotated mode (the DCP path has no rotation)";
    else if (p->vidpn_source != 0 && !agx_d11_primary_ext_mode(p))
        w = "VidPnSourceId != 0 and not an external source (1..4)";
    else
        ok = 1;
    if (why)
        *why = w;
    return ok;
}

int agx_d11_primary_alloc_req(const agx_d11_res *r, agx_heap_alloc_in *in, uint32_t *pitch, uint64_t *size)
{
    const agx_gen1_rtfmt *rf = agx_gen1_rt_format(r->dxgi_format);
    uint32_t pt = 0;
    uint64_t sz = 0;

    if (!rf || agx_gen1_linrt_size(rf, r->width, r->height, &pt, &sz) != 0)
        return -1;
    memset(in, 0, sizeof *in);
    in->first.fixed = 1;
    in->first.gpu_va = AGX_GEN1_RT_VA;
    in->first.size = sz;
    in->first.kind = AGX_ALLOC_KIND_TARGET;
    in->first.flags = AGX_KMT_ALLOC_CPU_VISIBLE | AGX_KMT_ALLOC_PRIMARY;
    in->first.layout = AGX_LAYOUT_LINEAR;
    in->first.width = r->width;
    in->first.height = r->height;
    in->first.pitch_bytes = pt;
    in->first.format = agx_gen1_rt_abi(rf);
    in->first.rt_resource = r->rt_resource;
    in->first.vidpn_source = r->vidpn_source;
    in->target = 1;
    in->width = r->width;
    in->height = r->height;
    in->dxgi_format = r->dxgi_format;
    in->layout = AGX_LAYOUT_LINEAR;
    if (pitch)
        *pitch = pt;
    if (size)
        *size = sz;
    return 0;
}

int agx_d11_primary_create(agx_d11_dev *dev, agx_d11_res *r, const agx_d11_primary_in *p, uint32_t *driver_flags_out)
{
    const char *why = "";
    int ok = agx_d11_primary_eligible(r, p, &why);
    agx_heap_alloc_in in;
    uint32_t pitch = 0;
    uint64_t size = 0;
    int rc;

    r->vidpn_source = p->vidpn_source;
    if (ok && agx_d11_primary_alloc_req(r, &in, &pitch, &size) != 0) {
        ok = 0;
        why = "no linear render-target size for the format";
    }
    r->is_primary = ok ? 1u : 0u;                  /* T1's ident_create reads res->is_primary: a LinearRT at the fixed VA, else a normal render target (DXGI presents it by Blt) */
    r->driver_flags = ok ? 0u : AGX_D11_DXGI_PRIMARY_DRIVER_FLAG_NO_SCANOUT;
    if (driver_flags_out)
        *driver_flags_out = r->driver_flags;
    rc = agx_d11_ident_create(dev, r, NULL);
    LOG("d3d11 primary: %ux%u fmt %u bind 0x%x misc 0x%x @%u/%u source %u -> DriverFlags 0x%x (%s%s%s)%s", r->width, r->height, r->dxgi_format, r->bind, r->misc, p->refresh_num, p->refresh_den ? p->refresh_den : 1u, p->vidpn_source,
        r->driver_flags, ok ? "scan-out" : "NO_SCANOUT: ", ok ? "" : why, "", rc ? " identity create FAILED" : "");
    return rc;
}

/* ---------------- N1.7 ---------------- */

int32_t agx_d11_rotate(agx_d11_ctx *ctx, agx_d11_res *const *res, uint32_t n)
{
    static uint32_t seq, warned_mix, warned_shared;
    uint32_t i, prim = 0, shared = 0;

    if (!res || n < 2) {
        LOG("d3d11 Rotate: n %u < 2: E_INVALIDARG", n);
        return AGX_D11_E_INVALIDARG;
    }
    for (i = 0; i < n; i++) {
        const agx_d11_res *a = res[0], *b = res[i];

        if (!b || !b->cur || b->mapped || b->dim != a->dim || b->dxgi_format != a->dxgi_format || b->width != a->width || b->height != a->height || b->mips != a->mips || b->array != a->array) {
            LOG("d3d11 Rotate: resource %u of %u does not match resource 0 (or is mapped): E_INVALIDARG", i, n);
            return AGX_D11_E_INVALIDARG;
        }
        prim += res[i]->is_primary ? 1u : 0u;
        shared += res[i]->shared ? 1u : 0u;
    }
    if (prim && prim != n && !warned_mix) {
        warned_mix = 1;
        LOG("d3d11 Rotate: mixes primary and non-primary resources (%u of %u primary), allowed", prim, n);
    }
    if (shared && !warned_shared) {
        warned_shared = 1;
        LOG("d3d11 Rotate: %u of %u resources are SHARED, allowed", shared, n);
    }
    if (agx_d11_rotate_idents(ctx->d11, res, n) != 0)                 /* T1 body: the pointer move + agx_d11_res_ident_changed per resource */
        return AGX_D11_E_INVALIDARG;
    seq++;
    if (seq <= 32 || seq % 64 == 0) {
        LOG("d3d11 Rotate #%u: n %u: res[0] ident %u handle 0x%x <- res[1] ident %u, last ident %u (ids after)", seq, n, res[0]->cur->id, (unsigned)res[0]->cur->alloc.handle,
            res[1]->cur->id, res[n - 1]->cur->id);
    }
    return AGX_D11_S_OK;
}

/* ---------------- N3.2 SetDisplayMode ---------------- */

int32_t agx_d11_set_display_mode(agx_d11_ctx *c, agx_d11_res *r, uint32_t sub, const agx_d11_dxgi_cb *cb)
{
    uint32_t pdfa = 0;
    int32_t hr;

    if (!c || !r || !r->cur || !cb || !cb->set_display_mode)
        return AGX_D11_E_INVALIDARG;
    if (!r->is_primary || r->driver_flags != 0 || sub != 0) {
        LOG("d3d11 SetDisplayMode: resource %p not a scan-out primary (%s)", (void *)r, !r->is_primary ? "is_primary 0" : r->driver_flags ? "NO_SCANOUT" : "subresource != 0");
        return AGX_D11_DXGI_DDI_ERR_UNSUPPORTED;
    }
    agx_d11_flush(c, AGX_D11_FR_SETMODE);
    hr = cb->set_display_mode(cb->user, r->cur->alloc.handle, &pdfa);
    if (hr >= 0) {
        LOG("d3d11 SetDisplayMode: ident %u handle 0x%x va 0x%llx %ux%u -> 0x%08x", r->cur->id, (unsigned)r->cur->alloc.handle, (unsigned long long)r->cur->va, r->width, r->height, (unsigned)hr);
        return AGX_D11_S_OK;
    }
    LOG("d3d11 SetDisplayMode: ident %u handle 0x%x failed 0x%08x (PrivateDriverFormatAttribute 0x%x)", r->cur->id, (unsigned)r->cur->alloc.handle, (unsigned)hr, pdfa);
    return passthrough_hr(hr) ? hr : AGX_D11_DXGI_DDI_ERR_UNSUPPORTED;
}

/* RIBBON-SYNC SYNCTOKEN (RE-ANSWER-RIBBON-SYNC section 2): pfnAcquireResource / pfnReleaseResource of a WDDM 2.1.2 sync token.  The runtime turns the callbacks into a GPU wait (Acquire: before the
 * next submission) or signal (Release: after the submission of the preceding work) on its tracked fence: so the open list is flushed first in both cases (Acquire: the wait then lands after
 * everything recorded so far and before everything recorded later; Release: the signal follows the preceding work), then the callback names this device's render context.  0, or the negative kmt result. */
int32_t agx_d11_sync_token(agx_d11_ctx *c, void *token, int release)
{
    static uint32_t n;

    if (!c || !token)
        return AGX_D11_E_INVALIDARG;
    agx_d11_flush(c, AGX_D11_FR_FENCE);
    {
        int rc = agx_kmt_sync_token(c->k, agx_kmt_ctx_os_handle(c->kctx), token, release);

        if (n < 16 || (agx_gg_bits() & AGX_GG_LOGREG)) {
            n++;
            LOG("d3d11 %sResource: token %p -> %d", release ? "Release" : "Acquire", token, rc);
        }
        return rc;
    }
}

/* ---------------- N3.3 Present ---------------- */

int32_t agx_d11_present_ex(agx_d11_ctx *c, const agx_d11_present_in *in, const agx_d11_dxgi_cb *cb)
{
    static uint32_t seq, warned_blt;
    agx_d11_present_args a;
    agx_d11_res *src, *dst;
    uint32_t ops;
    uint64_t waited = 0;
    int32_t hr;

    if (!c || !in || !in->src || !in->src->cur || !cb || !cb->present)
        return AGX_D11_E_INVALIDARG;
    src = in->src;
    dst = in->dst;
    if (in->sub != 0) {
        LOG("d3d11 Present: subresource %u of ident %u: E_INVALIDARG", in->sub, src->cur->id);
        return AGX_D11_E_INVALIDARG;
    }
    ops = c->ops_since_flush;
    agx_d11_flush(c, AGX_D11_FR_PRESENT);
    if (dst && !warned_blt) {
        warned_blt = 1;
        LOG("d3d11 Present: blt present to dst %p (on the blt-present context, KFIX.md)", (void *)dst);
    }
    memset(&a, 0, sizeof a);
    a.src_handle = src->cur->alloc.handle;
    a.dst_handle = dst && dst->cur ? dst->cur->alloc.handle : 0;
    a.ctx_os_handle = agx_kmt_ctx_os_handle(c->kctx);
    if ((in->flags & AGX_D11_PRESENT_FLAG_BLT) && !(in->flags & AGX_D11_PRESENT_FLAG_FLIP)) {
        /* KFIX.md: a Blt present goes to the device's non-VA present context: dxgkrnl takes a DMA buffer for it from the context's pool, which VidMm cannot build for a GPU-VA context
         * here (bugcheck 0x3B in dxgmms2 rva bf5e8). The KMD copies with the CPU inside DxgkDdiPresent, so the source's GPU writes are waited for first (the other context is not ordered
         * after this one's work). No present context: the Present fails instead of reaching the bugcheck. */
        void *pc = agx_kmt_present_ctx(c->k);

        if (!pc) {
            LOG("d3d11 Present: Blt present refused: no blt-present context (DXGI_ERROR_UNSUPPORTED)");
            return AGX_D11_DXGI_DDI_ERR_UNSUPPORTED;
        }
        waited = src->cur->wfence;
        if (agx_gg_bits() & AGX_GG_PRESENTALL) {
            /* RE-ANSWER-RIBBON-SYNC (PRESENTALL): the composition token (PresentCompositionBuffers, N surfaces) is released when this present retires on the non-VA present context, which is NOT
             * ordered after the render context: wait for every write this device submitted (the last fence the flush above stamped), not only src[0]'s */
            uint64_t wf = agx_d3d11_dev_fence_mark(c->dev);

            if (wf > waited)
                waited = wf;
        }
        if (waited != 0)
            (void)agx_kmt_wait_fence(c->k, waited);
        a.ctx_os_handle = pc;
    }
    a.dxgi_ctx = in->dxgi_ctx;
    a.flags = in->flags;
    a.interval = in->interval;
    hr = cb->present(cb->user, &a);
    if (in->n_surfaces > 0 && in->srcs && (agx_gg_bits() & AGX_GG_LOGREG)) {   /* RIBBON-SYNC: how many surfaces a composition present carries, and what was waited */
        char ids[160] = "", wfs[200] = "";
        uint32_t i, n = in->n_surfaces < 8 ? in->n_surfaces : 8, il = 0, wl = 0;

        for (i = 0; i < n; i++) {
            const agx_d11_res *r = in->srcs[i];

            if (il < sizeof ids - 24)
                il += (uint32_t)snprintf(ids + il, sizeof ids - il, "%s%u", i ? "," : "", r && r->cur ? r->cur->id : 0u);
            if (wl < sizeof wfs - 24)
                wl += (uint32_t)snprintf(wfs + wl, sizeof wfs - wl, "%s%llu", i ? "," : "", (unsigned long long)(r && r->cur ? r->cur->wfence : 0));
        }
        LOG("d3d11 Present1: n %u idents %s wfences %s waited %llu (%s)", in->n_surfaces, ids, wfs, (unsigned long long)waited, (in->flags & AGX_D11_PRESENT_FLAG_BLT) && !(in->flags & AGX_D11_PRESENT_FLAG_FLIP) ? "Blt" : "other");
    }
    seq++;
    if (seq <= 64 || seq % 64 == 0 || (agx_gg_bits() & AGX_GG_LOGREG))   /* LOGREG (DESK3): every Present (the ghost pointers: back buffer order, interval, dirty rects) */
        LOG("d3d11 Present #%u: res %p ident %u handle 0x%x va 0x%llx %ux%u fmt %u linrt %u primary %u driverflags 0x%x, dst 0x%x, flags 0x%x%s, interval %u, rotation %u, dirty %u, context %p, flush %u ops -> 0x%08x",
            seq, (void *)src, src->cur->id, (unsigned)src->cur->alloc.handle, (unsigned long long)src->cur->va, src->width, src->height, src->dxgi_format, src->cur->linrt, src->is_primary,
            src->driver_flags, (unsigned)a.dst_handle, in->flags, (in->flags & AGX_D11_PRESENT_FLAG_FLIP) ? " (Flip)" : (in->flags & AGX_D11_PRESENT_FLAG_BLT) ? " (Blt)" : "", in->interval,
            in->rotation, in->dirty, a.ctx_os_handle, ops, (unsigned)hr);
    return hr;
}

int32_t agx_d11_present(agx_d11_ctx *c, agx_d11_res *src, uint32_t sub, agx_d11_res *dst, void *dxgi_ctx, uint32_t flags, uint32_t interval, const agx_d11_dxgi_cb *cb)
{
    agx_d11_present_in in;

    memset(&in, 0, sizeof in);
    in.src = src; in.sub = sub; in.dst = dst; in.dxgi_ctx = dxgi_ctx; in.flags = flags; in.interval = interval; in.n_surfaces = 1;
    return agx_d11_present_ex(c, &in, cb);
}

/* ---------------- N3.5 Blt ---------------- */

static agx_target blt_target(const agx_d11_ident *id, uint32_t dxgi)
{
    const agx_gen1_rtfmt *rf = agx_gen1_rt_format(dxgi);
    agx_target t;

    memset(&t, 0, sizeof t);
    t.gpu_va = id->va;
    t.size_bytes = id->size;
    t.width = id->width;
    t.height = id->height;
    t.pitch_bytes = id->pitch;
    t.format = rf ? agx_gen1_rt_abi(rf) : 0;
    t.resource_id = id->id;
    t.layout = id->layout;
    t.dxgi_format = dxgi;
    t.linrt = id->linrt;
    return t;
}

static agx_srv blt_srv(const agx_d11_ident *id, uint32_t dxgi)
{
    agx_srv s;

    memset(&s, 0, sizeof s);
    s.resource_id = id->id;
    s.gpu_va = id->va;
    s.size_bytes = id->size;
    s.width = id->width;
    s.height = id->height;
    s.pitch_bytes = id->pitch;
    s.dxgi_format = s.view_format = dxgi;
    s.layout = id->layout;
    s.mip_levels = 1;
    s.swizzle = 0x1688u;
    s.res_mips = id->mips;
    s.linrt = id->linrt;
    return s;
}

int32_t agx_d11_blt(agx_d11_ctx *c, const agx_d11_blt_args *a)
{
    static uint32_t seq;
    agx_d11_res *src, *dst;
    agx_d11_ident *si, *di;
    agx_rect sr, dr;
    int gpu_dst, same_size, same_fmt;
    const char *route;
    int32_t sw, sh, dw, dh;

    if (!c || !a || !a->src || !a->dst || !a->src->cur || !a->dst->cur)
        return AGX_D11_E_INVALIDARG;
    src = a->src;
    dst = a->dst;
    si = src->cur;
    di = dst->cur;
    if (a->rotate > AGX_D11_ROTATION_IDENTITY) {
        LOG("d3d11 Blt: rotation %u not implemented (E_NOTIMPL)", a->rotate);
        return AGX_D11_E_NOTIMPL;
    }
    if (a->src_sub != 0 || a->dst_sub != 0) {
        LOG("d3d11 Blt: subresource src %u dst %u not implemented (E_NOTIMPL)", a->src_sub, a->dst_sub);
        return AGX_D11_E_NOTIMPL;
    }
    sr.left = a->has_src_rect ? a->sl : 0;
    sr.top = a->has_src_rect ? a->st : 0;
    sr.right = a->has_src_rect ? a->sr : (int32_t)si->width;
    sr.bottom = a->has_src_rect ? a->sb : (int32_t)si->height;
    dr.left = a->dl; dr.top = a->dt; dr.right = a->dr; dr.bottom = a->db;
    sw = sr.right - sr.left; sh = sr.bottom - sr.top;
    dw = dr.right - dr.left; dh = dr.bottom - dr.top;
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0 || sr.left < 0 || sr.top < 0 || sr.right > (int32_t)si->width || sr.bottom > (int32_t)si->height ||
        dr.left < 0 || dr.top < 0 || dr.right > (int32_t)di->width || dr.bottom > (int32_t)di->height) {
        LOG("d3d11 Blt: rect src %d,%d-%d,%d (%ux%u) dst %d,%d-%d,%d (%ux%u) is empty or outside its surface: E_INVALIDARG", sr.left, sr.top, sr.right, sr.bottom, si->width, si->height,
            dr.left, dr.top, dr.right, dr.bottom, di->width, di->height);
        return AGX_D11_E_INVALIDARG;
    }
    same_size = sw == dw && sh == dh;
    same_fmt = si->dxgi_format == di->dxgi_format;
    gpu_dst = di->layout == AGX_LAYOUT_COMPRESSED || di->linrt;
    if (!same_size || !same_fmt) {
        agx_target t;
        agx_srv s;
        int rc;

        if (!gpu_dst) {
            LOG("d3d11 Blt: stretch / convert into a plain texture (ident %u) not implemented (E_NOTIMPL)", di->id);
            return AGX_D11_E_NOTIMPL;
        }
        agx_d11_set_kind(c, AGX_D11_KIND_RENDER);
        agx_d11_touch(c, si, AGX_D11_A_GR);
        agx_d11_touch(c, di, AGX_D11_A_GW);
        agx_d11_set_kind(c, AGX_D11_KIND_RENDER);
        t = blt_target(di, di->dxgi_format);
        s = blt_srv(si, si->dxgi_format);
        rc = agx_flist_blit(&c->list, &s, &sr, &t, &dr, (a->flags & AGX_D11_BLT_STRETCH) ? 1 : 0);
        if (rc != 0) {
            LOG("d3d11 Blt: the blit pass refused src ident %u fmt %u -> dst ident %u fmt %u (E_NOTIMPL)", si->id, si->dxgi_format, di->id, di->dxgi_format);
            return AGX_D11_E_NOTIMPL;
        }
        c->ops_since_flush++;
        c->passes_since_flush++;
        route = (a->flags & AGX_D11_BLT_STRETCH) ? "blit pass (linear)" : "blit pass (point)";
    } else {
        agx_copy_resource cp;
        int post, isblit;

        memset(&cp, 0, sizeof cp);
        cp.dst_resource_id = di->id;
        cp.src_resource_id = si->id;
        cp.dst_va = di->va;
        cp.src_va = si->va;
        cp.width = si->width;
        cp.height = si->height;
        cp.format = si->dxgi_format;
        cp.dst_width = di->width;
        cp.dst_height = di->height;
        cp.dst_format = di->dxgi_format;
        cp.src_pitch = si->pitch;
        cp.dst_pitch = di->pitch;
        cp.src_layout = si->layout;
        cp.dst_layout = di->layout;
        cp.dst_x = (uint32_t)dr.left;
        cp.dst_y = (uint32_t)dr.top;
        if (sr.left != 0 || sr.top != 0 || sw != (int32_t)si->width || sh != (int32_t)si->height) {
            cp.has_box = 1;
            cp.box[0] = sr.left; cp.box[1] = sr.top; cp.box[2] = 0; cp.box[3] = sr.right; cp.box[4] = sr.bottom; cp.box[5] = 1;
        }
        cp.src_linrt = si->linrt;
        cp.dst_mips = di->mips;
        cp.src_bytes = si->size;
        cp.dst_bytes = di->size;
        cp.src_mips = si->mips;
        cp.dst_linrt = di->linrt;
        if (gpu_dst && agx_gen1_rt_format(di->dxgi_format)) {
            cp.dst_rt = blt_target(di, di->dxgi_format);
            cp.dst_rt_ok = 1;
        }
        isblit = agx_front_copy_is_blit(c->front, &cp);
        post = agx_front_copy_is_post(&cp);
        if (isblit) {
            agx_d11_set_kind(c, AGX_D11_KIND_RENDER);
            agx_d11_touch(c, si, AGX_D11_A_GR);
            agx_d11_touch(c, di, AGX_D11_A_GW);
            agx_d11_set_kind(c, AGX_D11_KIND_RENDER);
            c->passes_since_flush++;
            route = "copy pass";
        } else {
            agx_d11_touch(c, si, post ? AGX_D11_A_POST_R : AGX_D11_A_PRE_R);
            agx_d11_touch(c, di, post ? AGX_D11_A_POST_W : AGX_D11_A_PRE_W);
            route = post ? "cpu copy (post)" : "cpu copy (pre)";
        }
        agx_flist_copy_resource(&c->list, &cp);
        c->ops_since_flush++;
    }
    seq++;
    if (seq <= 32)
        LOG("d3d11 Blt: src ident %u %ux%u fmt %u rect %d,%d-%d,%d -> dst ident %u %ux%u fmt %u rect %d,%d-%d,%d flags 0x%x route %s", si->id, si->width, si->height, si->dxgi_format,
            sr.left, sr.top, sr.right, sr.bottom, di->id, di->width, di->height, di->dxgi_format, dr.left, dr.top, dr.right, dr.bottom, a->flags, route);
    return AGX_D11_S_OK;
}

/* ---------------- VIDGPU: the video processor blit as a render pass ---------------- */

/* the sampled view of one NV12 plane: the plane is a resource of its own (R8_UINT / R8G8_UINT, NV12PLANES), read through the UNORM view of the same storage like an application's plane SRV.  NULL = unusable */
static const agx_srv *vid_plane_srv(agx_d11_view *v, agx_d11_res *plane, uint32_t view_fmt)
{
    agx_d11_view_desc d;
    const agx_srv *s;

    if (!plane || !plane->cur)
        return NULL;
    memset(&d, 0, sizeof d);
    d.kind = AGX_D11_VK_SRV;
    d.format = view_fmt;
    d.nmips = 1;
    d.nslices = 1;
    d.vdim = AGX_D11_DIM_TEX2D;
    agx_d11_view_init(v, plane, &d);
    s = agx_d11_view_srv(v);
    if (!s || s->desc_valid || s->null_view || s->dxgi_format != view_fmt || s->view_format != view_fmt || s->is_array || s->layers > 1u)
        return NULL;
    return s;
}

int32_t agx_d11_video_blt(agx_d11_ctx *c, agx_d11_res *src, agx_d11_res *dst, const agx_video_blit *vb)
{
    static unsigned logged;
    agx_d11_res *py, *pc;
    agx_d11_ident *yi, *ci, *di;
    agx_d11_view vy, vc;
    const agx_srv *ys, *cs;
    agx_vid_gpu_consts k;
    agx_vid_rect tg;
    agx_target t;
    agx_rect tr;
    const char *why = NULL;

    if (!(agx_gg_bits() & AGX_GG_VIDGPU) || !c || !src || !dst || !vb || src->planar != 1u || dst->planar || !dst->cur)
        return -1;
    py = agx_d11_nv12_plane(src, 0);
    pc = agx_d11_nv12_plane(src, 1);
    if (!py || !pc || !py->cur || !pc->cur || dst->dim != AGX_D11_DIM_TEX2D || dst->mips > 1u || dst->array > 1u || dst->samples > 1u)
        return -1;
    yi = py->cur; ci = pc->cur; di = dst->cur;
    if (!(di->layout == AGX_LAYOUT_COMPRESSED || di->linrt) || !agx_gen1_rt_format(di->dxgi_format) || di->dxgi_format != vb->dst.format || di->width != vb->dst.width || di->height != vb->dst.height ||
        src->width != vb->src.width || src->height != vb->src.height) {
        why = "the output is not a GPU-written texture of the blit's format and size";
        goto no;
    }
    if (yi->va == di->va || ci->va == di->va || yi->va == ci->va) {      /* planes that share the output's VA (render-target planes at the layout VA) cannot be told apart by the generator */
        why = "a plane shares the output's GPU address";
        goto no;
    }
    if (agx_vid_gpu_params(vb, &k, &tg, &why) != 0)
        goto no;
    ys = vid_plane_srv(&vy, py, 61u);
    cs = ys ? vid_plane_srv(&vc, pc, 49u) : NULL;
    if (!ys || !cs) {
        why = "a plane has no sampled form";
        goto no;
    }
    t = blt_target(di, di->dxgi_format);
    t.nocomp = di->nocomp;
    tr.left = tg.left; tr.top = tg.top; tr.right = tg.right; tr.bottom = tg.bottom;
    {   /* the constants: b0 at the 256-aligned start of a stage block, b1 256 bytes behind it (one CPU-written block, read by this pass only) */
        uint8_t blk[256 + sizeof k.c];
        agx_d11_ident *stage = NULL;
        uint32_t off = 0;
        int rc;

        memset(blk, 0, sizeof blk);
        memcpy(blk, k.g, sizeof k.g);
        memcpy(blk + 256, k.c, sizeof k.c);
        if (agx_d11_stage_bytes(c->d11, blk, (uint32_t)sizeof blk, 256u, &stage, &off) != 0) {
            why = "no stage block for the constants";
            goto no;
        }
        agx_d11_set_kind(c, AGX_D11_KIND_RENDER);
        agx_d11_touch(c, yi, AGX_D11_A_GR);
        agx_d11_touch(c, ci, AGX_D11_A_GR);
        agx_d11_touch(c, di, AGX_D11_A_GW);
        agx_d11_touch(c, stage, AGX_D11_A_GR);
        if (stage->kind == AGX_D11_ID_SUB && stage->chunk)
            agx_d11_touch_chunk(c, stage->chunk);            /* the chunk belongs to the list that reads it */
        agx_d11_set_kind(c, AGX_D11_KIND_RENDER);
        /* the touches may have flushed and renamed: the views read the planes' current identities (the srv caches follow res->cur) */
        ys = vid_plane_srv(&vy, py, 61u);
        cs = ys ? vid_plane_srv(&vc, pc, 49u) : NULL;
        if (!ys || !cs) {
            agx_d11_dev_retire(c->d11, stage);
            why = "a plane lost its sampled form after the touches";
            goto no;
        }
        rc = agx_flist_video_blit(&c->list, ys, cs, &t, &tr, stage->va + off, (uint32_t)sizeof k.g, stage->va + off + 256u, (uint32_t)sizeof k.c);
        agx_d11_dev_retire(c->d11, stage);
        if (rc != 0) {
            why = "the video pass refused the planes";
            goto no;
        }
    }
    c->ops_since_flush++;
    c->passes_since_flush++;
    if (logged++ < 8)
        LOG("d3d11 VideoProcessorBlt: GPU pass %ux%u NV12 -> %ux%u fmt %u target %d,%d-%d,%d (VIDGPU)", (unsigned)src->width, (unsigned)src->height, (unsigned)dst->width, (unsigned)dst->height,
            (unsigned)dst->dxgi_format, tr.left, tr.top, tr.right, tr.bottom);
    return 0;
no:
    if (logged++ < 8)
        LOG("d3d11 VideoProcessorBlt: no GPU pass (%s): the CPU path runs", why ? why : "?");
    return -1;
}

/* ---------------- N3.6 ---------------- */

int32_t agx_d11_resolve_shared(agx_d11_ctx *c, agx_d11_res *r)
{
    if (!c || !r || !r->cur)
        return AGX_D11_E_INVALIDARG;
    if (r->cur->use_list == c->list_id)
        agx_d11_flush(c, AGX_D11_FR_RESOLVE);
    return AGX_D11_S_OK;
}

void agx_d11_gamma_caps_get(agx_d11_gamma_caps *out)
{
    out->scale_offset = 0;
    out->max_converted = 1.0f;
    out->min_converted = 0.0f;
    out->npoints = 0;
}

uint32_t agx_d11_scanout_flags(const agx_d11_res *r, uint32_t sub, uint32_t vidpn_source, uint32_t plane)
{
    static uint32_t n;

    if (++n <= 8)
        LOG("d3d11 QueryScanoutCaps #%u: ident %u sub %u source %u plane %u primary %u driverflags 0x%x -> flags 0x0 (no transformation)", n, r && r->cur ? r->cur->id : 0u, sub,
            vidpn_source, plane, r ? r->is_primary : 0u, r ? r->driver_flags : 0u);
    return 0u;   /* D3DWDDM2_6DDI_SCANOUT_FLAG_NONE */
}

void agx_d11_present_duration(uint32_t *smaller, uint32_t *larger)
{
    *smaller = 0;
    *larger = 0;
}

void agx_d11_reclaim_ok(uint32_t n, int *discarded)
{
    uint32_t i;

    for (i = 0; discarded && i < n; i++)
        discarded[i] = 0;
}

void agx_d11_reclaim1_ok(uint32_t n, uint32_t *results)
{
    uint32_t i;

    for (i = 0; results && i < n; i++)
        results[i] = 0;
}

uint32_t agx_d11_residency(void) { return 1u; }
