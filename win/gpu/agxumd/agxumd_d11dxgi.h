// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_d11dxgi.h - the portable half of the DXGI DDI of the native D3D11 UMD: primary eligibility (N1.8), RotateResourceIdentities (N1.7), SetDisplayMode / Present / Blt / ResolveSharedResource (N3),
 * the trivial DXGI answers (N3.6).  D3D11-UMD-NOTES.md N1.7 / N1.8 / N3.  Portable: no Windows header; the WDK wrapper (agxumd_ddi_d3d11.c) fills the callback table with thunks to
 * pfnSetDisplayModeCb / pfnPresentCb.  Built on the day-0 headers (agxumd_d11res.h / agxumd_d11ctx.h); T1 owns identity create, T2 the tracker and flush. */
#ifndef AGXUMD_D11DXGI_H
#define AGXUMD_D11DXGI_H

#include <stdint.h>
#include <stddef.h>
#include "agxumd_d11res.h"
#include "agxumd_d11ctx.h"
#include "agxumd_video.h"
#include "agxumd_d3d11.h"

/* HRESULTs the portable half returns (the same bit patterns as winerror.h / dxgiddi.h) */
#define AGX_D11_S_OK                   0
#define AGX_D11_E_NOTIMPL              ((int32_t)0x80004001u)
#define AGX_D11_DXGI_DDI_ERR_UNSUPPORTED ((int32_t)0x887B0003u)

#define AGX_D11_DXGI_PRIMARY_DRIVER_FLAG_NO_SCANOUT 0x1u
#define AGX_D11_PANEL_W 3456u               /* the M5 Pro 16" panel (the only scan-out size agxkmd serves: a slot flip needs the whole panel, N3.4) */
#define AGX_D11_PANEL_H 2234u
#define AGX_D11_BIND_PRESENT 0x80u          /* D3D10_DDI_BIND_PRESENT */
#define AGX_D11_DIM_TEXTURE2D 3u            /* D3D10DDIRESOURCE_TEXTURE2D */
#define AGX_D11_PRESENT_FLAG_BLT 0x1u       /* DXGI_DDI_PRESENT_FLAGS.Value bits */
#define AGX_D11_PRESENT_FLAG_FLIP 0x2u
#define AGX_D11_ROTATION_IDENTITY 1u        /* DXGI_DDI_MODE_ROTATION: UNSPECIFIED 0, IDENTITY 1 */

/* the line logger of this half (printf style, the UMD's agx_log); NULL = no logging.  Process wide. */
void agx_d11dxgi_set_log(agx_d3d11_log_fn fn);

/* ---- N1.8: the primary path ---- */
typedef struct agx_d11_primary_in {      /* DXGI_DDI_PRIMARY_DESC without DriverFlags */
    uint32_t flags, vidpn_source;
    uint32_t width, height, format, rotation, refresh_num, refresh_den;     /* ModeDesc */
    uint32_t panel_w, panel_h;           /* the panel the mode must match, 0 = not known (the resource-equals-mode rule of step 1 only) */
} agx_d11_primary_in;
/* step 1: 1 = the resource can be scanned out as a legacy primary.  *why names the first failing condition (or "scan-out"). */
int agx_d11_primary_eligible(const agx_d11_res *res, const agx_d11_primary_in *p, const char **why);
/* step 2: the allocation request of an eligible primary (LinearRT, pitch = align(w * 4, 64), PRIMARY | CPU_VISIBLE, fixed at AGX_GEN1_RT_VA, rt_resource = res->rt_resource).  The identity create (T1)
 * hands it to agx_heap_alloc.  0, or -1 (a size agx_gen1_linrt_size refuses) */
int agx_d11_primary_alloc_req(const agx_d11_res *res, agx_heap_alloc_in *in, uint32_t *pitch, uint64_t *size);
/* CreateResource with pPrimaryDesc: decides, sets res->is_primary / vidpn_source / driver_flags, fills `initial` (kind TARGET, layout, pitch, size, linrt, primary) and calls agx_d11_ident_create.
 * *driver_flags_out = DXGI_DDI_PRIMARY_DESC.DriverFlags (0 or NO_SCANOUT).  0, or the negative result of the identity create */
int agx_d11_primary_create(agx_d11_dev *dev, agx_d11_res *res, const agx_d11_primary_in *p, uint32_t *driver_flags_out);

/* ---- N1.7 ---- */
int32_t agx_d11_rotate(agx_d11_ctx *ctx, agx_d11_res *const *res, uint32_t n);

/* ---- N3.8: the DXGI callbacks, as a table of C callbacks ---- */
typedef struct agx_d11_present_args { uint64_t src_handle, dst_handle; void *ctx_os_handle; void *dxgi_ctx; uint32_t flags, interval; } agx_d11_present_args;
typedef struct agx_d11_dxgi_cb {
    int32_t (*set_display_mode)(void *user, uint64_t kmt_handle, uint32_t *pdfa_out);
    int32_t (*present)(void *user, const agx_d11_present_args *a);
    void *user;
} agx_d11_dxgi_cb;
int32_t agx_d11_set_display_mode(agx_d11_ctx *c, agx_d11_res *r, uint32_t sub, const agx_d11_dxgi_cb *cb);
int32_t agx_d11_present(agx_d11_ctx *c, agx_d11_res *src, uint32_t sub, agx_d11_res *dst, void *dxgi_ctx, uint32_t flags, uint32_t interval, const agx_d11_dxgi_cb *cb);
/* Present1: the same body with the extra fields the log line carries; n_surfaces > 1 (stereo / LDA, or a DWM composition token) presents [0] */
typedef struct agx_d11_present_in { agx_d11_res *src; uint32_t sub; agx_d11_res *dst; uint32_t dst_sub; void *dxgi_ctx; uint32_t flags, interval, rotation, dirty, n_surfaces; agx_d11_res *const *srcs; } agx_d11_present_in;   /* srcs: the n_surfaces resources (LOGREG line only; may be NULL) */
int32_t agx_d11_present_ex(agx_d11_ctx *c, const agx_d11_present_in *in, const agx_d11_dxgi_cb *cb);
/* RIBBON-SYNC SYNCTOKEN: flush the open list, then pfnAcquireResourceCb (release 0) / pfnReleaseResourceCb (release 1) for the token on this device's render context */
int32_t agx_d11_sync_token(agx_d11_ctx *c, void *token, int release);

/* ---- N3.5: Blt / Blt1 (pfnBlt has no source rect: has_src_rect = 0 takes the whole source) ---- */
#define AGX_D11_BLT_RESOLVE 0x1u
#define AGX_D11_BLT_CONVERT 0x2u
#define AGX_D11_BLT_STRETCH 0x4u
#define AGX_D11_BLT_PRESENT 0x8u
typedef struct agx_d11_blt_args {
    agx_d11_res *dst, *src;
    uint32_t dst_sub, src_sub;
    int32_t dl, dt, dr, db;
    int32_t sl, st, sr, sb;
    int has_src_rect;
    uint32_t flags, rotate;
} agx_d11_blt_args;
int32_t agx_d11_blt(agx_d11_ctx *c, const agx_d11_blt_args *a);
/* VIDGPU (AGX_GG_VIDGPU): the D3D11 video processor's NV12 -> RGB blit as one render pass (agxumd_d11dxgi.c).  src = a planar DEFAULT NV12 resource, dst = a GPU-written RGB texture (compressed or linear render
 * target); vb = the blit the DDI collected (rectangles, colour spaces, background; src / dst format and size filled).  0 = recorded, -1 = not served (nothing recorded: the caller's CPU path runs) */
int32_t agx_d11_video_blt(agx_d11_ctx *c, agx_d11_res *src, agx_d11_res *dst, const agx_video_blit *vb);

/* ---- N3.6 ---- */
int32_t agx_d11_resolve_shared(agx_d11_ctx *c, agx_d11_res *r);
typedef struct agx_d11_gamma_caps { int scale_offset; float max_converted, min_converted; uint32_t npoints; } agx_d11_gamma_caps;
void agx_d11_gamma_caps_get(agx_d11_gamma_caps *out);
void agx_d11_present_duration(uint32_t *smaller, uint32_t *larger);
void agx_d11_reclaim_ok(uint32_t n, int *discarded);                       /* pDiscarded[i] = FALSE */
void agx_d11_reclaim1_ok(uint32_t n, uint32_t *results);                   /* pResults[i] = D3DDDI_RECLAIM_RESULT_OK (0) */
uint32_t agx_d11_residency(void);                                          /* DXGI_DDI_RESIDENCY_FULLY_RESIDENT (1) */
/* pfnQueryScanoutCaps (WDDM 2.6, D3D11-SUBMIT-PRESENT.md): the D3DWDDM2_6DDI_SCANOUT_FLAGS for a resource DXGI may scan out on VidPnSourceId / PlaneIdx.  Always NONE (0): the DCP scans our
 * linear BGRA primary as it is (SHOW, N1.8), so no PrepareScanoutTransformation is ever needed; a NO_SCANOUT resource is never flipped (DXGI blts it).  Never a device error: the stub's E_NOTIMPL
 * made d3d11.dll remove DWM's device before its first frame (agx-int-150). */
uint32_t agx_d11_scanout_flags(const agx_d11_res *r, uint32_t sub, uint32_t vidpn_source, uint32_t plane);

#endif /* AGXUMD_D11DXGI_H */
