// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_d11res.c - the resource identity model of the native D3D11 UMD (D3D11-UMD-NOTES.md N1.3 - N1.6, N1.9, N1.10; task T1).  Portable: no Windows header, host-tested with the kmt fake
 * (tests/agxumd_host/test_d3d11res.c).  The immediate context (T2: touch / flush / list ids) and the state shadow (T3: res_ident_changed) are reached only through the entry points of agxumd_d11ctx.h.
 * UNPROVEN on hardware.  Unclear bits of the notes are decided in the project notes (deviations). */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "agxumd_skip.h"
#include "agxumd_ledger.h"
#include "agx_submit_abi.h"
#include "agxumd_d11ctx.h"
#include "agxumd_d11dxgi.h"
#include "agxumd_d3d11.h"
#include "agxumd_gen1.h"
#include "agxumd_fmt.h"
#include "agxumd_fmt_hw.h"
#include "agxumd_gg.h"
#include "agxumd_texdesc.h"
#include "agxumd_front.h"
#include "agx_fbc.h"

#define LOG(d, ...) do { if ((d)->log) (d)->log(__VA_ARGS__); } while (0)
#define PAGE AGX_GPU_PAGE_SIZE
#define ALIGN_UP(v, a) (((v) + (a) - 1) & ~((uint64_t)(a) - 1))
#define SUB_ALIGN 256u
#define SUB_BINDS (AGX_D11_BIND_VB | AGX_D11_BIND_IB | AGX_D11_BIND_CB | AGX_D11_BIND_SRV)

/* ------------------------------------------------------------------------------------------------ */
/* device */

static agx_d11_ctx *dctx(agx_d11_dev *d) { return d->ctx; }
static int32_t mem_update(agx_d11_dev *d, agx_d11_res *res, uint32_t sub, const agx_d11_box *box, const void *src, uint32_t row_pitch, uint32_t depth_pitch);

int agx_d11_fence_done(agx_d11_dev *d, uint64_t f)
{
    return f == 0 || agx_kmt_completed_fence(d->k) >= f;
}

static void wait_fence(agx_d11_dev *d, uint64_t f)
{
    if (!agx_d11_fence_done(d, f))
        (void)agx_d3d11_dev_wait(d->dev, f);
}

int agx_d11_ident_idle(agx_d11_dev *d, const agx_d11_ident *id)
{
    return id->use_list != d->open_list && agx_d11_fence_done(d, id->busy_fence);
}

void agx_d11_dev_init(agx_d11_dev *d, agx_d3d11_dev *dev, agx_front *front, agx_kmt *k, agx_kmt_ctx *kctx, agx_d3d11_log_fn log)
{
    memset(d, 0, sizeof *d);
    d->dev = dev;
    d->front = front;
    d->k = k;
    d->kctx = kctx;
    d->log = log;
    d->ident_counter = 0;
    d->open_list = 1;                    /* agx_d11_ctx.list_id starts at 1 */
}

/* ------------------------------------------------------------------------------------------------ */
/* identity structs */

static agx_d11_ident *ident_new(agx_d11_dev *d)
{
    agx_d11_ident *id = d->free_idents;

    if (id) {
        d->free_idents = id->next;
        d->nfree_idents--;
        memset(id, 0, sizeof *id);
    } else if (!(id = (agx_d11_ident *)calloc(1, sizeof *id))) {
        return NULL;
    }
    d->nlive_idents++;
    return id;
}

static void ident_give_back(agx_d11_dev *d, agx_d11_ident *id)
{
    if (id->kind == AGX_D11_ID_SUB && id->chunk && id->chunk->live)
        id->chunk->live--;
    id->next = d->free_idents;
    d->free_idents = id;
    d->nfree_idents++;
    d->nlive_idents--;
}

static uint32_t next_id(agx_d11_dev *d)
{
    if (++d->ident_counter == 0) {
        LOG(d, "d3d11 res: identity counter wrapped (ids repeat from now on)");
        d->ident_counter = 1;
    }
    return d->ident_counter;
}

/* ------------------------------------------------------------------------------------------------ */
/* the layout / size rules */

/* GG1: the layout of a memory-only texture: agx_layout's LINEAR form over the D3D11 description.  A cube's ArraySize is its face count (a multiple of 6; anything else is taken as a count of cubes) */
static int mem_layout_ex(const agx_d11_res *r, agx_layout *lay, uint32_t tiling, int chain_all)
{
    agx_layout_in in;
    uint32_t layers = r->array ? r->array : 1u;

    memset(&in, 0, sizeof in);
    if (r->dim == AGX_D11_DIM_CUBE && (layers % 6u) != 0)
        layers *= 6u;
    in.dim = r->dim;
    in.w = r->width;
    in.h = r->dim == AGX_D11_DIM_TEX1D ? 1u : r->height;
    in.depth = r->dim == AGX_D11_DIM_TEX3D ? (r->depth ? r->depth : 1u) : layers;
    in.mips = r->mips ? r->mips : 1u;
    in.samples = r->samples ? r->samples : 1u;
    in.fmt = agx_fmt_get(r->dxgi_format);
    in.tiling = tiling;
    in.chain_all = chain_all;
    return agx_layout_make(&in, lay);
}

static int mem_layout_t(const agx_d11_res *r, agx_layout *lay, uint32_t tiling)
{
    return mem_layout_ex(r, lay, tiling, 0);
}

static int mem_layout(const agx_d11_res *r, agx_layout *lay)
{
    return mem_layout_t(r, lay, AGX_TILING_LINEAR);
}

/* GG2C3 (AGX_GG_TEXGPU): a DEFAULT / IMMUTABLE texture that is only sampled (SRV, no target / UAV / stream bind), no MSAA, not shared, of a format family that has a hardware texture code (agx_fmt_hw: a typeless
 * resource qualifies when a typed member of its family has one: the views pick it, C.4), and whose shape the layout module covers, gets its own GPU-tiled allocation (agx_layout AGX_TILING_GPU, uncompressed, no tag plane).
 * Only a shape that would otherwise be memory-only is taken: the old linear / twiddled classes keep their path (GG2SPEC C.3 "until their parity is shown") */
static int tex_gpu_eligible(const agx_d11_res *r)
{
    const agx_fmt *f;
    unsigned i;

    if (r->dim != AGX_D11_DIM_TEX1D && r->dim != AGX_D11_DIM_TEX2D && r->dim != AGX_D11_DIM_TEX3D && r->dim != AGX_D11_DIM_CUBE)
        return 0;
    if (r->usage != AGX_D11_USAGE_DEFAULT && r->usage != AGX_D11_USAGE_IMMUTABLE)
        return 0;
    /* S6-W2 (AGX_GG_PSATOM + PSUAVF, G7DECB P3): a one-level one-slice 2-D UAV texture of a 32-bit one-channel format (R32 SINT / UINT / FLOAT, the shapes the pixel image atomics and RW reads use) is the uncompressed GPU-tiled form the
     * pixel RW-texture states are built for (psimg_of serves only that); the compute UAV tests keep the linear UAVTEX form */
    const int psatom_uav = (r->bind & AGX_D11_BIND_UAV) && !(r->bind & ~(AGX_D11_BIND_UAV | AGX_D11_BIND_SRV)) &&
                           r->dim == AGX_D11_DIM_TEX2D && ((r->array ? r->array : 1u) == 1u || ((agx_gg_bits() & AGX_GG_PSUAVTILE) && r->array <= 16u)) && (r->mips ? r->mips : 1u) == 1u &&   /* PSIMGRO + PSUAVTILE: RW 2-D arrays of up to 16 slices are the GPU-tiled uncompressed array allocation the SRV array states read (UAV2-DECODE 3.2 item 1, g9_psimg_texarr) */
                           (r->dxgi_format == 41u || r->dxgi_format == 42u || r->dxgi_format == 43u ||   /* DXGI_FORMAT_R32_FLOAT 41, R32_UINT 42, R32_SINT 43 */
                            (r->dxgi_format >= 2u && r->dxgi_format <= 4u));   /* PSUAVFMT (UAVCS P3, vkd3d uav-rwtexture u2): R32G32B32A32 FLOAT / UINT / SINT: the state words are format generic (agx_gen1_tiled2d_states) */
    if (!psatom_uav && r->bind != 0 &&                                        /* LAYOUT3D: a texture with no bind flags (only copied) is GPU-tiled too */
        (!(r->bind & AGX_D11_BIND_SRV) || (r->bind & ~AGX_D11_BIND_SRV)))
        return 0;
    if (r->samples > 1 || r->shared || r->opened || r->is_primary)
        return 0;
    if (!(f = agx_fmt_get(r->dxgi_format)))
        return 0;
    if (agx_fmt_hw_get(r->dxgi_format))
        return 1;
    for (i = 0; i < agx_fmt_hw_count(); i++) {
        const agx_fmt_hw *h = agx_fmt_hw_row(i);
        const agx_fmt *g = h && h->valid ? agx_fmt_get(h->dxgi) : NULL;

        if (g && g->family == f->family && g->bytes == f->bytes)
            return 1;
    }
    return 0;
}

/* GG5SPEC T.4 (AGX_GG_UAVTEX): a DEFAULT texture with BIND_UNORDERED_ACCESS (no MSAA, not shared) of a shape the old rules made memory-only (1-D / 2-D / array / 3-D / cube-as-array, any mips) in a format that has a hardware texture code
 * (a typeless format qualifies when a typed member of its family has one: the view supplies the real one): a GPU allocation in agx_layout's LINEAR form (the layout of the hardware-passed image-store kernels), CPU visible so
 * the CPU clears / uploads / readbacks stay valid.  A UAV texture that is also a render target keeps the RTVIEW rule first (this one is the fallback).  *size = the allocation, 1 = taken */
static int uav_tex_ok(const agx_d11_res *r, uint64_t *size)
{
    const agx_fmt *f;
    agx_layout lay;
    unsigned i;
    int hw = 0;

    /* the compute state builder (agx_cfront_run: the linear rows swizzled into the slot's shadow) serves the plain 2-D single-level single-slice texture only: that is the shape taken here.  1-D / array / 3-D / mipped
     * UAV textures stay memory-only (their CPU paths keep working: maps, clears, readbacks) until the image state of those shapes is built (GG5T.md open item 1); the compiler's 1-D / 3-D stores are ready */
    if (r->dim != AGX_D11_DIM_TEX2D || (r->array ? r->array : 1u) != 1u || (r->mips ? r->mips : 1u) != 1u)
        return 0;
    if (r->usage != AGX_D11_USAGE_DEFAULT || !(r->bind & AGX_D11_BIND_UAV) || (r->bind & AGX_D11_BIND_DS) || r->samples > 1 || r->shared || r->opened || r->is_primary)
        return 0;
    if (!(f = agx_fmt_get(r->dxgi_format)))
        return 0;
    if (agx_fmt_hw_get(r->dxgi_format))
        hw = 1;
    for (i = 0; !hw && i < agx_fmt_hw_count(); i++) {
        const agx_fmt_hw *h = agx_fmt_hw_row(i);
        const agx_fmt *g = h && h->valid ? agx_fmt_get(h->dxgi) : NULL;

        if (g && g->family == f->family && g->bytes == f->bytes)
            hw = 1;
    }
    if (!hw || mem_layout_t(r, &lay, AGX_TILING_LINEAR) != 0)
        return 0;
    *size = ALIGN_UP(lay.size, PAGE);
    return 1;
}

/* GG3SPEC R.1 (AGX_GG_RTVIEW): a DEFAULT render-target texture of a shape the old rule made memory-only (mips, an array, a cube, 3-D) whose format has a render-target row and no depth / UAV / MSAA / sharing:
 * a compressed GPU allocation of its own (agx_rtview_make: the whole chain, then the tag plane).  *size = the allocation.  1 = taken, 0 = the old rules */
static int rtview_eligible(const agx_d11_res *r, uint64_t *size)
{
    const uint32_t layers = r->dim == AGX_D11_DIM_TEX3D ? (r->depth ? r->depth : 1u) : (r->array ? r->array : 1u) * (r->dim == AGX_D11_DIM_CUBE && (r->array % 6u) != 0 ? 6u : 1u);
    const uint32_t mips = r->mips ? r->mips : 1u;
    agx_rtview v;

    if (r->dim != AGX_D11_DIM_TEX2D && r->dim != AGX_D11_DIM_TEX3D && r->dim != AGX_D11_DIM_CUBE)
        return 0;
    if (r->usage != AGX_D11_USAGE_DEFAULT || !(r->bind & AGX_D11_BIND_RT) || (r->bind & (AGX_D11_BIND_DS | AGX_D11_BIND_UAV)) || r->samples > 1 || r->shared || r->opened || r->is_primary)
        return 0;
    if (!(mips > 1 || layers > 1 || r->dim != AGX_D11_DIM_TEX2D) || !agx_rt_format_real(r->dxgi_format))
        return 0;
    if (r->width > AGX_SUBMIT_MAX_DIM || r->height > AGX_SUBMIT_MAX_DIM)
        return 0;
    if (agx_rtview_make(r->dim, r->width, r->height, layers, mips, agx_fmt_get(r->dxgi_format), 0, 0, &v) != 0)
        return 0;
    *size = v.alloc_bytes;
    return 1;
}

/* GG3SPEC M.2 (AGX_GG_MSAA): a DEFAULT 2-D colour render-target texture of 2 / 4 / 8 samples (one level, one slice, no depth / UAV / sharing, a render-target format of at most 8 bytes per sample, 16 px a side
 * at least) is the private multisample surface in its own allocation (rule msaa_surface: the stretched surface, data then tag plane, rounded to 0x4000).  *size = the allocation.  1 = taken, 0 = the old
 * rules (memory-only "samples > 1") */
static int msaa_eligible(const agx_d11_res *r, uint64_t *size)
{
    const agx_gen1_rtfmt *rf;
    agx_gen1_rtsize ms;

    if (!(agx_gg_bits() & AGX_GG_MSAA) || r->samples < 2 || !agx_msaa_count_ok(r->samples))
        return 0;
    if (r->dim != AGX_D11_DIM_TEX2D || r->usage != AGX_D11_USAGE_DEFAULT || !(r->bind & AGX_D11_BIND_RT) || (r->bind & (AGX_D11_BIND_DS | AGX_D11_BIND_UAV)) ||
        (r->array ? r->array : 1u) != 1u || (r->mips ? r->mips : 1u) != 1u || r->shared || r->opened || r->is_primary)
        return 0;
    rf = agx_rt_format_real(r->dxgi_format) ? agx_gen1_rt_format(r->dxgi_format) : NULL;   /* FMTALL: a render row with no codec is not a target */
    if (!rf || rf->bpp > AGX_MSAA_MAX_BYTES || r->width < 16 || r->height < 16 || agx_gen1_ms_size(rf, r->width, r->height, r->samples, &ms) != 0)
        return 0;
    *size = ms.alloc;
    return 1;
}

/* GG3B (AGX_GG_ZSHAPE): a DEFAULT depth-stencil texture of a shape the old rule made memory-only (mips or an array) in a depth class of the generator, no MSAA / sharing: one compressed GPU allocation of its own
 * (agx_zview_make: the chains of the depth plane, its tags, the stencil allocation).  *size = the allocation.  1 = taken, 0 = the old rules */
static int zshape_eligible(const agx_d11_res *r, uint64_t *size)
{
    const uint32_t layers = r->array ? r->array : 1u, mips = r->mips ? r->mips : 1u;
    const int cls = agx_gen1_zs_class(r->dxgi_format);
    agx_zview v;

    if (!cls)
        return 0;
    if ((r->dim != AGX_D11_DIM_TEX2D && !(r->dim == AGX_D11_DIM_CUBE && r->array && r->array % 6u == 0)) || r->usage != AGX_D11_USAGE_DEFAULT || !(r->bind & AGX_D11_BIND_DS) || (r->bind & (AGX_D11_BIND_RT | AGX_D11_BIND_UAV)) || r->samples > 1 || r->shared || r->opened || r->is_primary)
        return 0;
    if (!(mips > 1 || layers > 1) || r->width > AGX_SUBMIT_MAX_DIM || r->height > AGX_SUBMIT_MAX_DIM)
        return 0;
    if (agx_zview_make((uint32_t)cls, r->width, r->height, layers, mips, 0, 0, &v) != 0)
        return 0;
    *size = v.alloc_bytes;
    return 1;
}

/* the GPU-tiled form of the size rules: the layout, the CPU-visible allocation size.  0 = ok */
static int tex_gpu_sizes(const agx_d11_res *r, agx_layout *lay, uint32_t *layout, uint32_t *pitch, uint64_t *size)
{
    if (mem_layout_ex(r, lay, AGX_TILING_GPU, (agx_gg_bits() & AGX_GG_TEX3DMIP) != 0) != 0)   /* TEX3DMIP: the layer stride of a 3-D mip chain is the full chain's */
        return -1;
    *layout = AGX_LAYOUT_LINEAR;
    *pitch = lay->row_bytes[0];
    *size = ALIGN_UP(lay->size, PAGE);
    return 0;
}

/* the memory-only tail of the size rules: the shape has no GPU path, so it gets agx_layout's LINEAR form, CPU visible.  `reason` becomes *why */
static int mem_sizes(const agx_d11_res *r, uint32_t *layout, uint32_t *pitch, uint64_t *size, uint32_t *linrt, int *fixed, uint64_t *fixed_va, const char **why, int *mem_only, const char *reason)
{
    agx_layout lay;

    if (!agx_fmt_get(r->dxgi_format)) {
        *why = "format has no memory layout (planar video / unknown)";
        return -1;
    }
    if (mem_layout(r, &lay) != 0) {
        *why = "shape outside the layout limits (1..16384 texels, 16 levels, 2048 layers)";
        return -1;
    }
    *layout = AGX_LAYOUT_LINEAR; *pitch = lay.row_bytes[0]; *size = ALIGN_UP(lay.size, PAGE); *linrt = 0; *fixed = 0; *fixed_va = 0;
    *why = reason;
    if (mem_only)
        *mem_only = 1;
    return 0;
}

/* the layout / size rules (N1.3 step 2; the D3D12 path's resource_sizes_ex over a D3D11 description).  GG1: every `return -1` of a valid description of the old code is the memory-only tail now */
int agx_d11_resource_sizes(const agx_d11_res *r, uint32_t *layout, uint32_t *pitch, uint64_t *size, uint32_t *linrt, int *fixed, uint64_t *fixed_va, const char **why, int *mem_only)
{
    const int rt = (r->bind & AGX_D11_BIND_RT) != 0, ds = (r->bind & AGX_D11_BIND_DS) != 0, uav = (r->bind & AGX_D11_BIND_UAV) != 0;
    const uint32_t w = r->width, array = r->array ? r->array : 1u, mips = r->mips ? r->mips : 1u;
    const uint32_t h = r->dim == AGX_D11_DIM_TEX1D ? 1u : r->height;
    const agx_gen1_texfmt *btf;
    const char *mem_reason = NULL;
    uint32_t bpp;
#define MEM_TAIL(reason) return mem_sizes(r, layout, pitch, size, linrt, fixed, fixed_va, why, mem_only, (reason))

    *layout = AGX_LAYOUT_LINEAR; *pitch = 0; *linrt = 0; *fixed = 0; *fixed_va = 0; *size = 0; *why = "";
    if (mem_only)
        *mem_only = 0;
    if (r->dim == AGX_D11_DIM_BUFFER) {
        if (r->width == 0) { *why = "zero-size buffer"; return -1; }
        *size = ALIGN_UP((uint64_t)r->width, PAGE);
        return 0;
    }
    if (r->dim == AGX_D11_DIM_TEX3D && r->usage == AGX_D11_USAGE_STAGING)
        mem_reason = "STAGING Texture3D (CPU memory by design)";   /* LAYOUT3D: counted as staging (res_log_memonly), not as a skipped GPU path */
    else if (r->dim == AGX_D11_DIM_TEX3D)
        mem_reason = "Texture3D (the generators do not sample 3-D)";
    else if (r->dim != AGX_D11_DIM_TEX1D && r->dim != AGX_D11_DIM_TEX2D && r->dim != AGX_D11_DIM_CUBE) { *why = "unknown resource dimension"; return -1; }
    if (!mem_reason && r->samples > 1 && !(ds && r->samples == 4 && r->dim == AGX_D11_DIM_TEX2D && r->dxgi_format == AGX_DXGI_D32_FLOAT && (agx_gg_bits() & AGX_GG_MSDEPTH)))   /* MSDEPTH: the 4x D32_FLOAT depth goes on to the DS branch (agx_front_depth_layout decides) */
        mem_reason = "samples > 1 (MSAA is phase 3)";
    if (r->misc & (AGX_D11_MISC_TILE_POOL | AGX_D11_MISC_TILED | AGX_D11_MISC_HW_PROTECTED)) { *why = "tiled / tile pool / protected resource"; return -1; }
    if (w == 0 || w > AGX_SUBMIT_MAX_DIM || h == 0 || h > AGX_SUBMIT_MAX_DIM) { *why = "extent outside 1..16384"; return -1; }
    if (mem_reason)
        MEM_TAIL(mem_reason);
    bpp = agx_front_format_bytes(r->dxgi_format);
    btf = agx_gen1_tex_format(r->dxgi_format);

    if (r->usage == AGX_D11_USAGE_STAGING) {                 /* linear rows, CPU visible, no GPU use */
        if (bpp == 0 || (btf && btf->bw > 1) || mips > 1 || array > 1 || r->dim == AGX_D11_DIM_CUBE)
            MEM_TAIL("STAGING texture beyond a one-subresource colour format of the front's table");
        *pitch = (uint32_t)ALIGN_UP((uint64_t)w * bpp, 64);
        *size = ALIGN_UP((uint64_t)*pitch * h * array, PAGE);
        if (array <= 1) {                                    /* MISC170: room for the LinearRT form (same pitch), so a readback of a GPU-only texture can be a copy pass into it */
            uint32_t lp = 0;
            uint64_t la = 0;

            if (agx_gen1_linrt_size(agx_gen1_rt_format(r->dxgi_format), w, h, &lp, &la) == 0 && lp == *pitch && ALIGN_UP(la, PAGE) > *size)
                *size = ALIGN_UP(la, PAGE);
        }
        return 0;
    }
    if (r->is_primary) {                                     /* N1.8 step 2: a LinearRT scan-out surface at the layout VA */
        uint32_t lp = 0;
        uint64_t la = 0;

        if (agx_gen1_linrt_size(agx_gen1_rt_format(r->dxgi_format), w, h, &lp, &la) != 0) { *why = "no LinearRT size for the primary's format / extent"; return -1; }
        *layout = AGX_LAYOUT_LINEAR; *pitch = lp; *size = ALIGN_UP(la, PAGE); *linrt = 1; *fixed = 1; *fixed_va = AGX_GEN1_RT_VA;
        return 0;
    }
    if (ds) {                                                /* depth32_float class only, the plane of the layout */
        uint64_t dbytes = 0, dva = 0;
        const char *w2 = "";

        if (array > 1 || agx_front_depth_layout(w, h, r->dxgi_format, r->samples, mips, &dbytes, &dva, &w2) != 0)
            MEM_TAIL((w2 && w2[0]) ? w2 : "depth-stencil extent / array outside the generator's class");
        *layout = AGX_LAYOUT_COMPRESSED; *pitch = w * 4u; *size = ALIGN_UP(dbytes, PAGE); *fixed = dva != 0; *fixed_va = dva;   /* MSDEPTH: a 4x depth has no layout VA (va 0: any VA, 64 KB aligned) */
        return 0;
    }
    if ((r->dim == AGX_D11_DIM_TEX1D || r->dim == AGX_D11_DIM_CUBE) && !rt && !uav && !ds && tex_gpu_eligible(r))
        MEM_TAIL("1-D / cube sampled texture: the GPU-tiled class, not the old linear classes (SAMPTEX)");   /* SAMPDEC: the old classes have no 1-D / cube SRV (CreateShaderResourceView: not supported yet) */
    if (btf && btf->bw > 1) {                                /* BC: a texture of blocks, one level, sampled only */
        if (array > 1 || mips > 1 || rt || uav)
            MEM_TAIL("block-compressed texture with array / mips / target / UAV use");
        *pitch = (uint32_t)ALIGN_UP(agx_gen1_tex_row_bytes(btf, w), 64);
        *size = ALIGN_UP((uint64_t)*pitch * agx_gen1_tex_rows(btf, h), PAGE);
        if (agx_gen1_tex_inplace_tw(btf, w, h, 1, 1))
            *size = ALIGN_UP(agx_gen1_tex_tw_alloc(btf, w, h, 1), PAGE);
        return 0;
    }
    /* FMTCOMPAT: with FMTALL / ALULINK a format gets a front byte size (bpp != 0) that it did not have, but it has no agx_gen1_tex_format row: a texture of it with no render-target bind would take the plain
     * linear tail below, whose initial-data upload (run_upload) is refused for want of that row ("upload: a linear texture of a sampled format ... is supported" -> list class 3), so the texture reads 0 and every copy
     * out of it too.  A UAV texture of R32 (41 / 42 / 43) likewise lost the PSATOM + PSUAVF form (draw_uav_only, early_depth_stencil: the mem-only chain below is where TEXGPU / psatom_uav take it).  Such a texture stays as it
     * was without the bits: memory-only here, GPU-tiled by TEXGPU / UAVTEX (the proven CPU tiler upload + copy path).  Render targets and STAGING copies keep the new class. */
    if (bpp != 0 && !btf && !rt)
        MEM_TAIL("texture (no render-target bind) of a format the front sizes only through FMTALL / ALULINK, no texture row: the TEXGPU / UAVTEX paths serve it");
    if (bpp != 0 && array > 1 && array <= AGX_MAX_ARRAY_SLICES && w <= AGX_GEN1_MAX_TEX && h <= AGX_GEN1_MAX_TEX && mips <= 1 && !(rt || uav)) {   /* a sampled array texture: linear slices */
        *pitch = (uint32_t)ALIGN_UP((uint64_t)w * bpp, 64);
        *size = ALIGN_UP((uint64_t)*pitch * h * array, PAGE);
        return 0;
    }
    if (agx_gen1_mip_texture_ok(btf, w, h, array, mips, r->samples, rt || uav)) {   /* a sampled texture with a mip chain, every level linear */
        *pitch = agx_gen1_mip_pitch(btf, w, 0);
        *size = ALIGN_UP(agx_gen1_mip_chain_bytes(btf, w, h, mips), PAGE);
        if (agx_gen1_tex_inplace_tw(btf, w, h, mips, 1))
            *size = ALIGN_UP(agx_gen1_tex_tw_alloc(btf, w, h, mips), PAGE);
        return 0;
    }
    if (bpp == 0 || array > 1 || mips > 1)
        MEM_TAIL("texture format / array / mip chain outside the generator's classes");
    *pitch = (uint32_t)ALIGN_UP((uint64_t)w * bpp, 64);
    *size = ALIGN_UP((uint64_t)*pitch * h, PAGE);
    agx_front_texture_layout_ex(w, h, r->dxgi_format, rt, *size, layout, size);
    if (*layout == AGX_LAYOUT_COMPRESSED) {
        *pitch = w * bpp;                                    /* no row pitch in a compressed target: the row bytes */
        *fixed = 1;                                          /* a render target is mapped where the proven layout puts it (generator v1) */
        *fixed_va = AGX_GEN1_RT_VA;
    }
    *size = ALIGN_UP(*size, PAGE);
    return 0;
#undef MEM_TAIL
}

/* ------------------------------------------------------------------------------------------------ */
/* registration with the core, residency */

static void ident_register(agx_d11_dev *d, agx_d11_ident *id)
{
    if (id->gpu_only)
        return;                                              /* no CPU view: not registered, the KMD pre-fills it */
    /* every CPU-visible identity is readable by the generator (the D3D12 path registers its UPLOAD / READBACK heaps the same way): buffers for vertex / index / constant data and
       textures / staging for the texture upload of a sampled level (texquad: an immutable texture's own allocation holds what the CPU upload wrote, 146) */
    (void)agx_front_heap_register(d->front, &id->alloc);
    (void)agx_front_mem_register(d->front, &id->alloc);
}

static void placed_add(agx_d11_dev *d, agx_d11_ident *id)
{
    for (uint32_t i = 0; i < AGX_D11_PLACED_MAX; i++)
        if (!d->placed[i]) {
            d->placed[i] = id;
            return;
        }
}

static void placed_del(agx_d11_dev *d, const agx_d11_ident *id)
{
    for (uint32_t i = 0; i < AGX_D11_PLACED_MAX; i++)
        if (d->placed[i] == id)
            d->placed[i] = NULL;
}

static void ident_unregister(agx_d11_dev *d, agx_d11_ident *id)
{
    if (id->nocomp)
        (void)agx_front_nocomp_set(d->front, id->id, 0);
    agx_front_heap_unregister(d->front, id->alloc.handle);
    agx_front_mem_unregister(d->front, id->alloc.handle);
}

/* F9: an allocation made with rt_resource is not resident in D3D11 mode, nobody else does it.  Nothing is evicted in phase 1. */
static int make_resident(agx_d11_dev *d, uint64_t handle)
{
    uint64_t pf = 0;
    int rc = agx_kmt_make_resident(d->k, NULL, &handle, 1, &pf);

    if (rc == AGX_KMT_E_PENDING)
        rc = agx_kmt_wait_paging(d->k, pf);
    if (rc != AGX_KMT_OK)
        LOG(d, "d3d11 res: MakeResident of handle 0x%llx failed (%d)", (unsigned long long)handle, rc);
    return rc == AGX_KMT_OK ? 0 : -1;
}

static void ident_log_create(agx_d11_dev *d, const agx_d11_res *res, const agx_d11_ident *id)
{
    uint32_t n = d->nres_logged++;

    if (n >= 256 && (n % 256) != 0)
        return;
    LOG(d, "d3d11 res: create dim %u %ux%u fmt %u usage %u bind 0x%x misc 0x%x -> ident %u kind %u va 0x%llx size 0x%llx layout %u pitch %u%s%s", (unsigned)res->dim, (unsigned)res->width,
        (unsigned)res->height, (unsigned)res->dxgi_format, (unsigned)res->usage, (unsigned)res->bind, (unsigned)res->misc, (unsigned)id->id, (unsigned)id->kind, (unsigned long long)id->va,
        (unsigned long long)id->size, (unsigned)id->layout, (unsigned)id->pitch, id->gpu_only ? " GPU-only" : "", id->primary ? " PRIMARY" : "");
}

/* ------------------------------------------------------------------------------------------------ */
/* the dynamic chunk allocator (N1.5) */

static agx_d11_chunk *chunk_new(agx_d11_dev *d)
{
    agx_d11_chunk *c = (agx_d11_chunk *)calloc(1, sizeof *c);
    agx_kmt_alloc_req rq;
    void *cpu = NULL;

    if (!c)
        return NULL;
    memset(&rq, 0, sizeof rq);
    rq.size = AGX_D11_CHUNK_BYTES;
    rq.kind = AGX_ALLOC_KIND_BUFFER;
    rq.flags = AGX_KMT_ALLOC_CPU_VISIBLE;
    rq.heap_type = 1;                                        /* upload (informational) */
    if (agx_kmt_alloc_ex(d->k, &rq, &c->a) != AGX_KMT_OK || agx_kmt_lock_held(d->k, &c->a, &cpu) != AGX_KMT_OK) {
        LOG(d, "d3d11 res: dynamic chunk allocation failed");
        if (c->a.handle)
            (void)agx_kmt_free(d->k, &c->a);
        free(c);
        return NULL;
    }
    c->cpu = (uint8_t *)cpu;
    (void)agx_front_heap_register(d->front, &c->a);          /* the generator reads vertex data through it; the front finds CPU ops' memory by VA */
    (void)agx_front_mem_register(d->front, &c->a);
    d->nchunks++;
    return c;
}

static void chunk_free(agx_d11_dev *d, agx_d11_chunk *c)
{
    agx_front_heap_unregister(d->front, c->a.handle);
    agx_front_mem_unregister(d->front, c->a.handle);
    (void)agx_kmt_free(d->k, &c->a);
    free(c);
    d->nchunks--;
}

static void busy_push(agx_d11_dev *d, agx_d11_chunk *c)
{
    c->next = NULL;
    if (d->busy_tail)
        d->busy_tail->next = c;
    else
        d->busy_head = c;
    d->busy_tail = c;
}

/* the first chunk of the busy FIFO that can be reused now (no SUB identity alive, not used by the open list, its fence passed), unlinked; NULL when none.  *wait_for: the first chunk that
 * would be reusable after a fence (nothing alive in it), for the cap path */
static agx_d11_chunk *busy_take(agx_d11_dev *d, agx_d11_chunk **wait_for)
{
    agx_d11_chunk *c, *prev = NULL;

    *wait_for = NULL;
    for (c = d->busy_head; c; prev = c, c = c->next) {
        if (c->live)
            continue;                                        /* pinned by a long-lived identity */
        if (c->use_list != d->open_list && agx_d11_fence_done(d, c->busy_fence)) {
            if (prev)
                prev->next = c->next;
            else
                d->busy_head = c->next;
            if (d->busy_tail == c)
                d->busy_tail = prev;
            c->next = NULL;
            return c;
        }
        if (!*wait_for)
            *wait_for = c;
    }
    return NULL;
}

int agx_d11_sub_alloc(agx_d11_dev *d, uint64_t size, agx_d11_ident **ident)
{
    const uint64_t sz = ALIGN_UP(size ? size : 1u, SUB_ALIGN);
    agx_d11_ident *id;
    agx_d11_chunk *c, *wf;

    if (sz > AGX_D11_CHUNK_BYTES)
        return -1;
    for (;;) {
        c = d->cur_chunk;
        if (c && c->used + sz <= AGX_D11_CHUNK_BYTES)
            break;
        if (c) {                                             /* (b) no room: the full chunk waits in the busy FIFO */
            busy_push(d, c);
            d->cur_chunk = NULL;
        }
        agx_d11_dev_retire_drain(d);                         /* identities given back since: their chunks may be free now */
        if ((d->cur_chunk = busy_take(d, &wf)) != NULL) {
            d->cur_chunk->used = 0;
        } else if (d->nchunks < AGX_D11_CHUNK_MAX) {
            if (!(d->cur_chunk = chunk_new(d)))
                return -1;
        } else {
            LOG(d, "d3d11 res: %u chunks in use: flush and wait for the oldest", (unsigned)d->nchunks);
            if (dctx(d))
                agx_d11_flush(dctx(d), AGX_D11_FR_CHUNKS);
            agx_d11_dev_retire_drain(d);
            if ((d->cur_chunk = busy_take(d, &wf)) != NULL) {
                d->cur_chunk->used = 0;
            } else if (wf) {
                wait_fence(d, wf->busy_fence);
                if (!(d->cur_chunk = busy_take(d, &wf)))
                    return -1;
                d->cur_chunk->used = 0;
            } else {
                LOG(d, "d3d11 res: every chunk is pinned by a live dynamic identity: no room");
                return -1;
            }
        }
    }
    if (!*ident && !(*ident = ident_new(d)))
        return -1;
    id = *ident;
    id->kind = AGX_D11_ID_SUB;
    id->chunk = c;
    id->off = c->used;
    id->size = sz;
    id->va = c->a.gpu_va + c->used;
    id->cpu = c->cpu + c->used;
    id->id = next_id(d);
    c->used += sz;
    c->live++;
    if (dctx(d))
        agx_d11_touch_chunk(dctx(d), c);                     /* registers the chunk for the fence stamp (it sets use_list itself and returns early when it is already set) */
    else
        c->use_list = d->open_list;
    return 0;
}

/* ------------------------------------------------------------------------------------------------ */
/* retirement (N1.10) */

void agx_d11_dev_retire(agx_d11_dev *d, agx_d11_ident *id)
{
    id->next = NULL;
    if (d->retire_tail)
        d->retire_tail->next = id;
    else
        d->retire_head = id;
    d->retire_tail = id;
}

static void ident_free_now(agx_d11_dev *d, agx_d11_ident *id)
{
    placed_del(d, id);
    if (id->kind == AGX_D11_ID_OWN) {
        ident_unregister(d, id);
        (void)agx_kmt_free(d->k, &id->alloc);
    } else if (id->kind == AGX_D11_ID_OPENED) {
        ident_unregister(d, id);
        (void)agx_kmt_close_opened(d->k, &id->alloc);
    }
    ident_give_back(d, id);
}

void agx_d11_dev_retire_drain(agx_d11_dev *d)
{
    agx_d11_ident *id = d->retire_head, *prev = NULL;

    while (id) {
        agx_d11_ident *nx = id->next;
        const int ready = agx_d11_ident_idle(d, id);   /* SUB too: a long-lived identity read by a flushed list must not free its chunk before that list's fence */

        if (ready) {
            if (prev)
                prev->next = nx;
            else
                d->retire_head = nx;
            if (d->retire_tail == id)
                d->retire_tail = prev;
            ident_free_now(d, id);
        } else {
            prev = id;
        }
        id = nx;
    }
}

void agx_d11_dev_fini(agx_d11_dev *d)
{
    agx_d11_chunk *c, *nx;
    agx_d11_ident *id;

    if (dctx(d) && dctx(d)->sc_res) {                      /* P9HANG round 23: the scratch of copies inside one texture */
        agx_d11_res_destroy(d, dctx(d)->sc_res);
        free(dctx(d)->sc_res);
        dctx(d)->sc_res = NULL;
    }
    if (dctx(d) && dctx(d)->occl_res) {                    /* G7IMPLA2: the visibility buffer of the occlusion queries */
        agx_d11_res_destroy(d, dctx(d)->occl_res);
        free(dctx(d)->occl_res);
        dctx(d)->occl_res = NULL;
        dctx(d)->occl_q = NULL;
    }
    if (dctx(d) && dctx(d)->prh_res && dctx(d)->prh_own) {                     /* GG6S: the prerast heap (the default allocator's buffer) */
        agx_d11_res_destroy(d, dctx(d)->prh_res);
        free(dctx(d)->prh_res);
        dctx(d)->prh_res = NULL;
    }
    if (dctx(d)) {
        free(dctx(d)->vscs);
        dctx(d)->vscs = NULL;
        dctx(d)->nvscs = 0;
        agx_d11_prerast_fini(dctx(d));
    }
    if (dctx(d))
        agx_d11_flush(dctx(d), AGX_D11_FR_DESTROY);
    wait_fence(d, agx_d3d11_dev_fence_mark(d->dev));
    agx_d11_dev_retire_drain(d);
    if (d->retire_head)
        LOG(d, "d3d11 res: DestroyDevice with identities still in use (freed anyway)");
    while ((id = d->retire_head) != NULL) {
        d->retire_head = id->next;
        ident_free_now(d, id);
    }
    d->retire_tail = NULL;
    if (d->cur_chunk)
        busy_push(d, d->cur_chunk);
    d->cur_chunk = NULL;
    for (c = d->busy_head; c; c = nx) {
        nx = c->next;
        chunk_free(d, c);
    }
    d->busy_head = d->busy_tail = NULL;
    while ((id = d->free_idents) != NULL) {
        d->free_idents = id->next;
        free(id);
    }
    d->nfree_idents = 0;
}

/* ------------------------------------------------------------------------------------------------ */
/* identity creation (N1.3) */

static int sub_eligible(const agx_d11_res *r)
{
    return r->dim == AGX_D11_DIM_BUFFER && !r->shared && !r->opened && !r->is_primary && r->width <= AGX_D11_SUB_MAX && r->bind && (r->bind & ~SUB_BINDS) == 0 && r->usage != AGX_D11_USAGE_STAGING;
}

static void ident_fill_desc(agx_d11_ident *id, const agx_d11_res *res)
{
    id->width = res->width;
    id->height = res->dim == AGX_D11_DIM_BUFFER ? 1u : (res->dim == AGX_D11_DIM_TEX1D ? 1u : res->height);
    id->dxgi_format = res->dxgi_format;
    id->mips = res->mips ? res->mips : 1u;
    id->array = res->array ? res->array : 1u;
}

static const char *fmt_name(uint32_t dxgi)
{
    const agx_fmt *f = agx_fmt_get(dxgi);

    return f ? f->name : "?";
}

/* GG1 item 7: every refusal names the whole shape (the WINERUN1 lines lacked mips / array, which made the inventory guess) */
static void res_log_refusal(agx_d11_dev *d, const agx_d11_res *res, const char *why)
{
    LOG(d, "d3d11 res: create refused: dim %u %ux%ux%u mips %u array %u samples %u fmt %u (%s) usage %u bind 0x%x misc 0x%x cpu 0x%x: %s", (unsigned)res->dim, (unsigned)res->width, (unsigned)res->height,
        (unsigned)res->depth, (unsigned)res->mips, (unsigned)res->array, (unsigned)res->samples, (unsigned)res->dxgi_format, fmt_name(res->dxgi_format), (unsigned)res->usage, (unsigned)res->bind,
        (unsigned)res->misc, (unsigned)res->cpu_access, why);
}

/* GG2C3: once per (format, shape class) per device */
static void res_log_tiled(agx_d11_dev *d, const agx_d11_res *res, const char *why)
{
    uint32_t i;

    for (i = 0; i < d->nmem_logged && i < AGX_D11_MEMLOG_MAX; i++)
        if (d->mem_logged[i].fmt == res->dxgi_format && d->mem_logged[i].why == why)
            return;
    if (d->nmem_logged < AGX_D11_MEMLOG_MAX) {
        d->mem_logged[d->nmem_logged].fmt = res->dxgi_format;
        d->mem_logged[d->nmem_logged].why = why;
        d->nmem_logged++;
    }
    LOG(d, "d3d11 res: create GPU-TILED dim %u %ux%ux%u mips %u array %u fmt %u (%s) usage %u bind 0x%x: own GPU-tiled allocation, CPU tiler uploads (%s)", (unsigned)res->dim, (unsigned)res->width,
        (unsigned)res->height, (unsigned)res->depth, (unsigned)res->mips, (unsigned)res->array, (unsigned)res->dxgi_format, fmt_name(res->dxgi_format), (unsigned)res->usage, (unsigned)res->bind, why);
}

/* once per (format, reason) per device */
static void res_log_memonly(agx_d11_dev *d, const agx_d11_res *res, const char *why)
{
    uint32_t i;

    d->nmem_creates++;
    if (why && strncmp(why, "STAGING", 7) == 0)
        agx_skip_note(AGX_SK_RES_STAGING);                  /* a staging texture is CPU memory by design: counted apart, not a skipped path */
    else
        agx_skip_note_why(AGX_SK_RES_MEMONLY, why);
    for (i = 0; i < d->nmem_logged && i < AGX_D11_MEMLOG_MAX; i++)
        if (d->mem_logged[i].fmt == res->dxgi_format && d->mem_logged[i].why == why)
            return;
    if (d->nmem_logged < AGX_D11_MEMLOG_MAX) {
        d->mem_logged[d->nmem_logged].fmt = res->dxgi_format;
        d->mem_logged[d->nmem_logged].why = why;
        d->nmem_logged++;
    }
    LOG(d, "d3d11 res: create MEMORY-ONLY dim %u %ux%ux%u mips %u array %u samples %u fmt %u (%s) usage %u bind 0x%x misc 0x%x: %s (no GPU path; draws that touch it are skipped)", (unsigned)res->dim,
        (unsigned)res->width, (unsigned)res->height, (unsigned)res->depth, (unsigned)res->mips, (unsigned)res->array, (unsigned)res->samples, (unsigned)res->dxgi_format, fmt_name(res->dxgi_format),
        (unsigned)res->usage, (unsigned)res->bind, (unsigned)res->misc, why);
}

/* ident_create: returns -1 for a refusal of the description (E_INVALIDARG), -2 for an allocation / residency failure (E_OUTOFMEMORY).  `initial` NULL = a new struct from the device, installed as res->cur (the first identity); non-NULL = the caller's zeroed struct, used as the storage and NOT installed (a rename).
 * SUB / OWN as N1.3 decides, from res's description.  0 = ok, negative = refused (logged) */
int agx_d11_ident_create(agx_d11_dev *d, agx_d11_res *res, agx_d11_ident *initial)
{
    agx_d11_ident *id = initial;
    agx_kmt_alloc_req rq;
    agx_heap_alloc_in in;
    uint32_t layout = AGX_LAYOUT_LINEAR, pitch = 0, linrt = 0;
    uint64_t size = 0, fva = 0;
    int fixed = 0, gpu_only = 0, mem_only = 0, tiled = 0, rtview = 0, msaa = 0, zshape = 0, uavtex = 0, msdepth = 0;
    agx_layout tlay;
    const char *why = "";
    const int is_buffer = res->dim == AGX_D11_DIM_BUFFER;
    int own_storage = 0;
    const int install = initial == NULL;

    memset(&tlay, 0, sizeof tlay);
    if (sub_eligible(res) && res->usage == AGX_D11_USAGE_DYNAMIC) {        /* 1: a dynamic buffer of the chunk allocator */
        if (agx_d11_sub_alloc(d, res->width, &id) != 0)
            return -2;
        id->width = res->width; id->height = 1; id->mips = 1; id->array = 1; id->dxgi_format = res->dxgi_format;
        if (install)
            res->cur = id;
        ident_log_create(d, res, id);
        return 0;
    }
    if (agx_d11_resource_sizes(res, &layout, &pitch, &size, &linrt, &fixed, &fva, &why, &mem_only) != 0) {
        res_log_refusal(d, res, why);
        return -1;
    }
    if (!is_buffer && !mem_only && !(res->usage == AGX_D11_USAGE_STAGING) && !agx_format_support(res->dxgi_format) && !(res->bind & AGX_D11_BIND_DS)) {
        /* GG1: a format no generator serves is a memory-only texture now, not a refused create */
        if (mem_sizes(res, &layout, &pitch, &size, &linrt, &fixed, &fva, &why, &mem_only, "format has no GPU path (not in the generators' tables)") != 0) {
            res_log_refusal(d, res, why);
            return -1;
        }
    }
    if (mem_only && !is_buffer && msaa_eligible(res, &size)) {
        mem_only = 0;                                        /* GG3M: the private multisample surface of the texture */
        msaa = (int)res->samples;
        layout = AGX_LAYOUT_COMPRESSED; pitch = res->width * agx_gen1_rt_format(res->dxgi_format)->bpp; fixed = 0; fva = 0; linrt = 0;   /* the row bytes of the logical size, as a compressed target's pitch (the submit validator's check) */
        why = "multisample render-target texture (AGX_GG_MSAA)";
        res_log_tiled(d, res, why);
    } else if (mem_only && !is_buffer && zshape_eligible(res, &size)) {
        mem_only = 0;                                        /* GG3B Z.2: a compressed depth allocation of its own instead of a memory-only texture */
        zshape = 1;
        layout = AGX_LAYOUT_COMPRESSED; pitch = 0; fixed = 0; fva = 0; linrt = 0;
        why = "depth texture with levels / layers (AGX_GG_ZSHAPE)";
        res_log_tiled(d, res, why);
    } else if (mem_only && !is_buffer && rtview_eligible(res, &size)) {
        mem_only = 0;                                        /* GG3V R.1: a compressed render-target allocation of its own instead of a memory-only texture */
        rtview = 1;
        layout = AGX_LAYOUT_COMPRESSED; pitch = 0; fixed = 0; fva = 0; linrt = 0;
        why = "render-target texture of any shape (AGX_GG_RTVIEW)";
        res_log_tiled(d, res, why);
    } else if (mem_only && !is_buffer && tex_gpu_eligible(res) && tex_gpu_sizes(res, &tlay, &layout, &pitch, &size) == 0) {
        mem_only = 0;                                        /* GG2C3: a GPU-tiled texture instead of a memory-only one */
        tiled = 1;
        why = "GPU-tiled texture (AGX_GG_TEXGPU)";
        res_log_tiled(d, res, why);
    }
    else if (mem_only && !is_buffer && uav_tex_ok(res, &size)) {
        mem_only = 0;                                        /* GG5T T.4: a linear GPU allocation of a UAV texture instead of a memory-only one */
        uavtex = 1;
        (void)mem_layout_t(res, &tlay, AGX_TILING_LINEAR);
        layout = AGX_LAYOUT_LINEAR; pitch = tlay.row_bytes[0]; fixed = 0; fva = 0; linrt = 0;
        why = "UAV texture of any shape (AGX_GG_UAVTEX)";
        res_log_tiled(d, res, why);
    }
    else if (!mem_only && !is_buffer && !msaa && !zshape && !rtview && !uavtex && (res->bind & AGX_D11_BIND_UAV) && (agx_gg_bits() & AGX_GG_PSUAVTILE) && tex_gpu_eligible(res) &&
             tex_gpu_sizes(res, &tlay, &layout, &pitch, &size) == 0) {
        /* PSUAVTILE (UAV-DECODE section 4 C): the PSATOM UAV rule of tex_gpu_eligible (R32_FLOAT / UINT / SINT 2-D one level one slice, UAV [+ SRV] bind) applies whatever the format table says; R32_FLOAT is not memory-only, so it
         * took the plain linear allocation, which psimg_of refuses (HW ht1129T062002).  The tiled uncompressed allocation is the one the pixel RW-texture states are built for. */
        tiled = 1;
        fixed = 0; fva = 0; linrt = 0;
        why = "GPU-tiled UAV texture of a pixel RW-texture format (AGX_GG_PSUAVTILE)";
        res_log_tiled(d, res, why);
    }
    if (!mem_only && !is_buffer && (res->bind & AGX_D11_BIND_DS) && res->samples > 1)
        msdepth = 1;                                         /* MSDEPTH: agx_d11_resource_sizes let a 4x D32_FLOAT depth through (stretched plane, no fixed VA) */
    if (mem_only)
        res_log_memonly(d, res, why);
    if (!id) {
        if (!(id = ident_new(d)))
            return -2;
        own_storage = 1;
    }
    {
        const agx_gen1_texfmt *btf = is_buffer ? NULL : agx_gen1_tex_format(res->dxgi_format);
        const int block_tex = btf && btf->bw > 1;
        const int target = !is_buffer && !block_tex && res->usage != AGX_D11_USAGE_STAGING && !mem_only && !tiled && !uavtex;
        const agx_gen1_rtfmt *rf = target ? agx_gen1_rt_format(res->dxgi_format) : NULL;

        memset(&rq, 0, sizeof rq);
        rq.size = size;
        rq.kind = target ? AGX_ALLOC_KIND_TARGET : AGX_ALLOC_KIND_BUFFER;
        rq.flags = AGX_KMT_ALLOC_CPU_VISIBLE | (res->is_primary ? AGX_KMT_ALLOC_PRIMARY : 0u);
        rq.rt_resource = res->rt_resource;
        rq.heap_type = res->usage == AGX_D11_USAGE_STAGING ? 2u : (res->usage == AGX_D11_USAGE_DYNAMIC ? 1u : 0u);
        if (target) {
            rq.layout = layout;
            rq.width = res->width;
            rq.height = res->dim == AGX_D11_DIM_TEX1D ? 1u : res->height;
            rq.pitch_bytes = layout == AGX_LAYOUT_COMPRESSED ? 0 : pitch;
            rq.format = (res->bind & AGX_D11_BIND_DS) ? AGX_FMT_D32_FLOAT : rf ? agx_gen1_rt_abi(rf) : 0;
        }
        if (res->no_layout_va && fixed && fva == AGX_GEN1_RT_VA) {      /* VIDGPU: an NV12 plane is a source of passes next to the render target at the layout VA */
            fixed = 0;
            fva = 0;
        }
        rq.fixed = fixed;
        rq.gpu_va = fva;
        memset(&in, 0, sizeof in);
        in.first = rq;
        in.target = rq.kind == AGX_ALLOC_KIND_TARGET;
        in.width = res->width;
        in.height = res->height;
        in.dxgi_format = res->dxgi_format;
        in.layout = layout;
        in.plain = (agx_gg_bits() & AGX_GG_SHAREDPLAIN) != 0 && res->shared && !res->is_primary && layout == AGX_LAYOUT_COMPRESSED && !rtview && !msaa && !zshape && !linrt && rf != NULL &&
                   !(res->bind & AGX_D11_BIND_DS) && res->dim == AGX_D11_DIM_TEX2D && agx_gen1_zs_class(res->dxgi_format) == 0;   /* RIBBON5: a shared colour target */
    }
    if (res->is_primary) {                                   /* N1.8 step 2: T4 owns the primary request (fixed LinearRT VA, PRIMARY | CPU_VISIBLE, rt_resource) */
        if (agx_d11_primary_alloc_req(res, &in, NULL, NULL) != 0) {
            LOG(d, "d3d11 res: primary request refused (no LinearRT size for format %u)", (unsigned)res->dxgi_format);
            if (own_storage)
                ident_give_back(d, id);
            return -1;
        }
    }
    if (agx_heap_alloc(d->k, &in, &d->swap_va_next, &id->alloc, &gpu_only, d->log) != 0) {
        agx_skip_note(AGX_SK_RES_ALLOC_REFUSED);
        LOG(d, "d3d11 res: allocation of 0x%llx bytes refused", (unsigned long long)size);
        if (own_storage)
            ident_give_back(d, id);
        return -2;
    }
    if ((mem_only || tiled || uavtex) && gpu_only) {                   /* a memory-only / GPU-tiled texture must be CPU visible: VidMm refused that, a real allocation failure */
        agx_skip_note(AGX_SK_RES_ALLOC_REFUSED);
        LOG(d, "d3d11 res: the memory-only texture (0x%llx bytes) came back GPU-only: refused", (unsigned long long)size);
        (void)agx_kmt_free(d->k, &id->alloc);
        if (own_storage)
            ident_give_back(d, id);
        return -2;
    }
    id->kind = AGX_D11_ID_OWN;
    id->gpu_touched = initial ? 1u : 0u;                 /* LOADZERO: a rename identity receives the live content */
    id->gpu_only = (uint8_t)gpu_only;
    id->linrt = (uint8_t)linrt;
    if (mem_only) {
        id->gpu_class = AGX_D11_GPU_MEMORY;
        id->gpu_why = why;
        (void)mem_layout(res, &id->lay);
    }
    id->rtview = (uint8_t)rtview;
    if (rtview) {
        unsigned fbc;

        /* LAYOUT3D: the CPU paths go through the codec; id->lay gives the levels / layers / row limits of the checks.  RTVFIX3: with RTVIEW alone as well, so the CPU side of an rtview allocation
         * is the packed layout its views render into (G4B); the old one-level paths (agx_d11_update's texture branch, run_upload_compressed: tags at w x h x bpp, RTVFIX D8) do not match it */
        if (agx_front_rt_fbc_format(res->dxgi_format, &fbc) == 0 && mem_layout_t(res, &id->lay, AGX_TILING_GPU) == 0)
            id->l3d = 1;
    }
    id->msaa = (uint8_t)msaa;
    id->nocomp = (uint8_t)((res->typeless2 && layout == AGX_LAYOUT_COMPRESSED && !rtview && !msaa && !zshape && !linrt && !res->is_primary && !res->shared) || (in.plain && gpu_only));   /* RIBBON5 SHAREDPLAIN: a shared GPU-only colour target is plain on both sides.  TYPELESS2: Apple's PixelFormatView textures are never compressed; the same allocation, plain Morton data, no tag plane used */
    id->zshape = (uint8_t)zshape;
    id->uavtex = (uint8_t)uavtex;
    if (uavtex)
        id->lay = tlay;
    if (tiled) {
        id->tiled = 1;                                       /* gpu_class stays FULL: the generators sample it through the descriptor of agx_texdesc_read */
        id->lay = tlay;
    }
    id->primary = (uint8_t)res->is_primary;
    id->va = id->alloc.gpu_va;
    id->size = size;
    id->layout = layout;
    id->pitch = pitch;
    ident_fill_desc(id, res);
    if (res->rt_resource && make_resident(d, id->alloc.handle) != 0) {
        (void)agx_kmt_free(d->k, &id->alloc);
        if (own_storage)
            ident_give_back(d, id);
        return -2;
    }
    if (!gpu_only) {
        ident_register(d, id);
        if (layout == AGX_LAYOUT_COMPRESSED && !rtview && !msaa && !zshape && !msdepth)      /* MSDEPTH: the stretched 4x depth plane has its own tag plane too (the first pass clears it).  The driver's pre-fill of a compressed target (hardware fact); an rtview / msaa / zshape allocation has its own tag plane: the first pass clears it */
            agx_front_prefill_target_ex(d->front, &id->alloc, res->width, res->height, res->dxgi_format);
    }
    id->id = next_id(d);
    if (id->nocomp && agx_front_nocomp_set(d->front, id->id, 1) != 0) {
        LOG(d, "d3d11 res: TYPELESS2: no room to register plain identity %u, it stays compressed", (unsigned)id->id);
        id->nocomp = 0;
    }
    id->owner = res;
    if (layout == AGX_LAYOUT_COMPRESSED && !gpu_only && !res->is_primary && !rtview && !msaa && !zshape && !msdepth)   /* MSDEPTH: no layout VA, nothing to place */
        placed_add(d, id);
    if (install)
        res->cur = id;
    ident_log_create(d, res, id);
    return 0;
}

void agx_d11_bind_note(agx_d11_res *res, uint32_t bc, int delta)
{
    if (!res || bc >= AGX_D11_BC_COUNT)
        return;
    if (delta > 0 && res->nbind[bc] < 255)
        res->nbind[bc]++;
    else if (delta < 0 && res->nbind[bc] > 0)
        res->nbind[bc]--;
}

/* ------------------------------------------------------------------------------------------------ */
/* CPU access to an identity */

/* the bytes of an identity: SUB = the held view; OWN = lock on demand (unlock with ident_cpu_end).  NULL when it has no CPU view */
static uint8_t *ident_cpu_begin(agx_d11_dev *d, agx_d11_ident *id)
{
    void *p = NULL;

    if (id->kind == AGX_D11_ID_SUB)
        return id->cpu;
    if (id->gpu_only || !(id->alloc.flags & AGX_KMT_ALLOC_CPU_VISIBLE))
        return NULL;
    if (agx_kmt_lock(d->k, &id->alloc, &p) != AGX_KMT_OK)
        return NULL;
    return (uint8_t *)p;
}

static void ident_cpu_end(agx_d11_dev *d, agx_d11_ident *id, int wrote)
{
    if (id->kind == AGX_D11_ID_SUB) {
        if (wrote)
            agx_kmt_note_written(d->k, id->va, id->size);       /* F6: D3D11 names no range, so the whole identity */
        return;
    }
    (void)agx_kmt_unlock(d->k, &id->alloc);
}

int agx_d11_ident_read(agx_d11_dev *d, agx_d11_ident *id, uint64_t off, void *dst, uint32_t n)
{
    uint8_t *p;

    if (!id || off > id->size || n > id->size - off || !(p = ident_cpu_begin(d, id)))
        return -1;
    memcpy(dst, p + off, n);
    ident_cpu_end(d, id, 0);
    return 0;
}

/* ------------------------------------------------------------------------------------------------ */
/* rename (N1.6) */

static void res_changed(agx_d11_dev *d, agx_d11_res *res)
{
    if (dctx(d))
        agx_d11_res_ident_changed(dctx(d), res);
}

/* the previous identity of a renamed resource: an OWN one waits in the spare ring (reused when idle), anything else retires */
static void park_old(agx_d11_dev *d, agx_d11_res *res, agx_d11_ident *old, int to_ring)
{
    if (to_ring && old->kind == AGX_D11_ID_OWN && res->nspare < AGX_D11_RING) {
        res->spare[res->nspare++] = old;
        return;
    }
    agx_d11_dev_retire(d, old);
}

/* a fresh OWN identity for a rename (ident_create into a struct of ours; res->cur is not changed) */
static agx_d11_ident *rename_new(agx_d11_dev *d, agx_d11_res *res)
{
    agx_d11_ident *n = ident_new(d);

    if (!n)
        return NULL;
    if (agx_d11_ident_create(d, res, n) != 0) {
        ident_give_back(d, n);
        return NULL;
    }
    return n;
}

/* a fresh identity for a rename: SUB for a small dynamic-class buffer, else a spare of the ring that is idle, else a new OWN one while cur + spares < AGX_D11_RING (the ring holds the
 * identities, the notes' "9 renames -> 8 allocations"), else the oldest spare after a flush (when it is in the open list) and its fence.  *to_ring: the old identity may be parked in the ring */
static int rename_ident(agx_d11_dev *d, agx_d11_res *res, agx_d11_ident **out, int *to_ring, int allow_wait)
{
    agx_d11_ident *n = NULL;

    if (sub_eligible(res)) {
        *to_ring = 0;
        if (agx_d11_sub_alloc(d, res->width, &n) != 0)
            return -1;
        n->width = res->width; n->height = 1; n->mips = 1; n->array = 1; n->dxgi_format = res->dxgi_format;
        *out = n;
        return 0;
    }
    *to_ring = 1;
    for (uint32_t i = 0; i < res->nspare; i++)
        if (agx_d11_ident_idle(d, res->spare[i])) {
            n = res->spare[i];
            memmove(&res->spare[i], &res->spare[i + 1], (res->nspare - i - 1) * sizeof res->spare[0]);
            res->nspare--;
            *out = n;
            return 0;
        }
    if (res->nspare + 1 < AGX_D11_RING) {                    /* cur + spares stay <= AGX_D11_RING identities */
        if (!(n = rename_new(d, res)))
            return -1;
        *out = n;
        return 0;
    }
    if (res->nspare == 0 || !allow_wait)
        return 1;                                            /* would have to wait: the caller falls back (path B -> C) */
    n = res->spare[0];                                       /* the oldest */
    memmove(&res->spare[0], &res->spare[1], (res->nspare - 1) * sizeof res->spare[0]);
    res->nspare--;
    if (n->use_list == d->open_list && dctx(d))
        agx_d11_flush(dctx(d), AGX_D11_FR_MAP);
    wait_fence(d, n->busy_fence);
    *out = n;
    return 0;
}

/* installs the new identity: old goes to the ring / retire, bindings are re-dirtied */
static int do_rename(agx_d11_dev *d, agx_d11_res *res)
{
    agx_d11_ident *n = NULL, *old = res->cur;
    int to_ring = 0;

    if (rename_ident(d, res, &n, &to_ring, 1) != 0) {
        LOG(d, "d3d11 res: rename of ident %u failed", (unsigned)old->id);
        return -1;
    }
    res->cur = n;
    park_old(d, res, old, to_ring);
    res_changed(d, res);
    return 0;
}

/* ------------------------------------------------------------------------------------------------ */
/* pass placement (147): a render target with a depth plane lives at the layout VA, the plane right behind it */

static int placeable(const agx_d11_res *res)
{
    const agx_d11_ident *c = res ? res->cur : NULL;

    return c && c->kind == AGX_D11_ID_OWN && !c->gpu_only && !c->linrt && !c->primary && c->layout == AGX_LAYOUT_COMPRESSED && !res->shared && !res->opened && !res->is_primary && !res->mapped &&
           c->owner == res;
}

/* moves res to a new OWN identity that the allocation ladder places (the layout VA when it is free, else the swapchain window / any VA) carrying the old bytes (data and tag plane, raw);
 * the old identity retires and is freed at once when idle (it is made idle here: flush + wait).  0 = moved */
static int move_ident(agx_d11_dev *d, agx_d11_res *res)
{
    agx_d11_ident *old = res->cur, *n;
    uint8_t *src, *dst;

    if (!placeable(res))
        return -1;
    if (old->use_list == d->open_list && dctx(d))
        agx_d11_flush(dctx(d), AGX_D11_FR_MAP);
    wait_fence(d, old->busy_fence);
    if (!agx_d11_ident_idle(d, old))
        return -1;
    if (!(n = ident_new(d)))
        return -1;
    if (agx_d11_ident_create(d, res, n) != 0) {
        ident_give_back(d, n);
        return -1;
    }
    src = ident_cpu_begin(d, old);
    dst = ident_cpu_begin(d, n);
    if (!src || !dst) {
        if (src)
            ident_cpu_end(d, old, 0);
        if (dst)
            ident_cpu_end(d, n, 0);
        ident_free_now(d, n);
        return -1;
    }
    memcpy(dst, src, old->size < n->size ? old->size : n->size);
    ident_cpu_end(d, old, 0);
    ident_cpu_end(d, n, 1);
    LOG(d, "d3d11 res: ident %u moved 0x%llx -> ident %u 0x%llx (pass placement)", (unsigned)old->id, (unsigned long long)old->va, (unsigned)n->id, (unsigned long long)n->va);
    res->cur = n;
    placed_del(d, old);
    agx_d11_dev_retire(d, old);
    agx_d11_dev_retire_drain(d);
    res_changed(d, res);
    d->nplaced_moves++;
    return 0;
}

/* res's identity at `va`: nothing to do when it is there; else whatever live render / depth identity overlaps [va, va + size) moves away first, then res moves (the ladder picks va) */
static int place_at(agx_d11_dev *d, agx_d11_res *res, uint64_t va, int *moved)
{
    const agx_d11_ident *c = res->cur;
    uint32_t i;

    if (!c || c->va == va)
        return 0;
    for (i = 0; i < AGX_D11_PLACED_MAX; i++) {
        agx_d11_ident *h = d->placed[i];

        if (h && h != c && h->owner && h->owner->cur == h && h->va < va + ALIGN_UP(c->size, 0x10000u) && va < h->va + ALIGN_UP(h->size, 0x10000u)) {
            if (move_ident(d, h->owner) != 0)
                return -1;
            ++*moved;
            i = (uint32_t)-1;                            /* the table changed: rescan */
        }
    }
    if (move_ident(d, res) != 0)
        return -1;
    ++*moved;
    return 0;
}

/* 1 = the pair qualifies and is not at its VAs (fva / dva) yet */
static int place_targets(agx_d11_res *rt, agx_d11_res *ds, uint64_t *fva, uint64_t *dva)
{
    uint32_t layout = 0, pitch = 0, linrt = 0;
    uint64_t size = 0;
    int fixed = 0, mem = 0;
    const char *why = "";

    if (!rt || !ds || !placeable(rt) || !placeable(ds) || !(ds->bind & AGX_D11_BIND_DS) || (rt->bind & AGX_D11_BIND_DS))
        return 0;
    if (agx_d11_resource_sizes(rt, &layout, &pitch, &size, &linrt, &fixed, fva, &why, &mem) != 0 || mem || !fixed || *fva != AGX_GEN1_RT_VA)
        return 0;
    if (agx_d11_resource_sizes(ds, &layout, &pitch, &size, &linrt, &fixed, dva, &why, &mem) != 0 || mem || !fixed)
        return 0;
    return rt->cur->va != *fva || ds->cur->va != *dva;
}

int agx_d11_place_wanted(agx_d11_dev *d, agx_d11_res *rt, agx_d11_res *ds)
{
    uint64_t fva = 0, dva = 0;

    return d && place_targets(rt, ds, &fva, &dva);   /* ZVAL3: ZPLACE (own-VA planes) no longer switches the pair move off (it cost clear_during_render a colour pixel; ZPLACEKEEP merged into ZPLACE) */
}

int agx_d11_place_pass(agx_d11_dev *d, agx_d11_res *rt, agx_d11_res *ds)
{
    uint64_t fva = 0, dva = 0;
    int moved = 0;

    if (!d || !place_targets(rt, ds, &fva, &dva))
        return 0;
    /* the plane first (it sits behind the target's VA range, so the target's holder is not in its way), then the target */
    if (place_at(d, ds, dva, &moved) != 0 || place_at(d, rt, fva, &moved) != 0)
        LOG(d, "d3d11 res: pass placement incomplete: target at 0x%llx (want 0x%llx), depth at 0x%llx (want 0x%llx)", (unsigned long long)rt->cur->va, (unsigned long long)fva,
            (unsigned long long)ds->cur->va, (unsigned long long)dva);
    return moved;
}

/* ------------------------------------------------------------------------------------------------ */
/* CreateResource / OpenResource / DestroyResource */

static int colour_or_block(const agx_fmt *f)
{
    return f && (f->cls == AGX_FMTC_COLOUR || f->cls == AGX_FMTC_BLOCK);
}

/* TYPELESS.md: the storage member of a typeless colour / block family is its first typed member in DXGI order with a row in Apple's TextureFormatTable.  Depth families (R32G8X24, R24G8) have none;
 * R32_TYPELESS / R16_TYPELESS give R32_FLOAT / R16_FLOAT (their depth members are not colour) */
uint32_t agx_d11_typeless_store(uint32_t dxgi)
{
    const agx_fmt *t = agx_fmt_get(dxgi);
    uint32_t m;

    if (!t || !t->typeless || !colour_or_block(t))
        return 0;
    for (m = 1; m < 256u; m++) {
        const agx_fmt *f = agx_fmt_get(m);

        if (f && f->family == dxgi && !f->typeless && colour_or_block(f) && agx_fmt_hw_get(m))
            return m;
    }
    return 0;
}

/* TYPELESS.md: Apple's table gives every member of a D3D11 colour family the storage member's layout class (the texture code without its type bits, texcode & 0x31f: the TFT channels column), so a
 * view of the class reads / writes the compressed or plain storage in place.  BC members only need the same block bytes (no lossless layer; BC6H UF16 / SF16 differ in class, not in layout) */
int agx_d11_typeless_view_ok(uint32_t store, uint32_t view)
{
    const agx_fmt *s = agx_fmt_get(store), *v = agx_fmt_get(view);
    const agx_fmt_hw *hs = agx_fmt_hw_get(store), *hv = agx_fmt_hw_get(view);

    if (!colour_or_block(s) || !colour_or_block(v) || !hs || !hv || s->family != v->family || s->bytes != v->bytes || s->bw != v->bw || s->bh != v->bh)
        return 0;
    return s->cls == AGX_FMTC_BLOCK || (hs->texcode & 0x31fu) == (hv->texcode & 0x31fu);
}

static void res_from_create(agx_d11_res *res, const agx_d11_create *c)
{
    uint32_t store;

    memset(res, 0, sizeof *res);
    res->magic = AGX_D11_MAGIC_RES;
    res->rt_resource = c->rt_resource;
    res->dim = c->dim; res->usage = c->usage; res->bind = c->bind; res->cpu_access = c->cpu_access; res->misc = c->misc;
    res->dxgi_format = c->dxgi_format; res->byte_stride = c->byte_stride;
    if (c->dxgi_format == 90u && (c->bind & AGX_D11_BIND_RT) && c->dim != AGX_D11_DIM_BUFFER)   /* IAFIX: a B8G8R8A8_TYPELESS render target (getdc) is stored as the UNORM member: the generator has no typeless colour class and the runtime's default view of it is UNORM */
        res->dxgi_format = 87u;
    if (c->dim != AGX_D11_DIM_BUFFER && !(c->bind & AGX_D11_BIND_DS) && (store = agx_d11_typeless_store(c->dxgi_format)) != 0) {
        res->dxgi_format = store;
        res->typeless2 = (agx_gg_bits() & AGX_GG_TYPELESS2) != 0 && agx_fmt_get(c->dxgi_format)->cls == AGX_FMTC_COLOUR;   /* TYPELESS2: BC families have no lossless layer, unchanged */
    }
    res->width = c->width; res->height = c->height ? c->height : 1u; res->depth = c->depth ? c->depth : 1u;
    res->mips = c->mips ? c->mips : 1u; res->array = c->array ? c->array : 1u; res->samples = c->samples ? c->samples : 1u;
    res->is_primary = c->is_primary; res->vidpn_source = c->vidpn_source; res->driver_flags = c->driver_flags;
    res->shared = (c->misc & AGX_D11_MISC_SHARED) != 0;
    res->no_layout_va = (uint8_t)(c->no_layout_va != 0);
}


/* ------------------------------------------------------------------------------------------------ */
/* NV12 (AGX_GG_NV12PLANES; NV12-DECODE section 2, FEATURES-DECODE 3.4): the planar parent.  Our own layout, no Apple word: two resources of the regular paths, R8_UINT w x h and R8G8_UINT w/2 x h/2 (the plane
 * views the runtime sends are PlaneSlice 0 / 1 of exactly those formats), and a flat CPU block for a STAGING NV12 (RowPitch >= w, DepthPitch = RowPitch * h * 3 / 2, the chroma rows at RowPitch * h).  The
 * boxes of UpdateSubresource / CopySubresourceRegion are served only when every coordinate is even (the real drivers ignore the rest; the Wine test expects exactly that).  A copy between two GPU planes goes
 * through a hidden linear staging child and an upload (the copy pass cannot write an integer render target) */

static int nv12_dims_ok(const agx_d11_create *c)
{
    return c->dim == AGX_D11_DIM_TEX2D && (!c->mips || c->mips == 1u) && (!c->array || c->array == 1u) && (!c->samples || c->samples == 1u) && !c->primary && !(c->misc & AGX_D11_MISC_SHARED) &&
           c->width >= 2u && c->height >= 2u && !(c->width & 1u) && !(c->height & 1u) && c->width <= AGX_SUBMIT_MAX_DIM && c->height <= AGX_SUBMIT_MAX_DIM;
}

static int32_t nv12_child(agx_d11_dev *d, agx_d11_res **out, uint32_t fmt, uint32_t w, uint32_t h, uint32_t usage, uint32_t bind, uint32_t cpu, const void *init, uint32_t pitch)
{
    agx_d11_create cc;
    const uint32_t rtbind = bind;
    uint8_t lin = 0;
    agx_d11_res *ch = (agx_d11_res *)calloc(1, sizeof *ch);
    int32_t hr;

    if (!ch)
        return AGX_D11_E_OUTOFMEMORY;
    memset(&cc, 0, sizeof cc);
    if ((agx_gg_bits() & AGX_GG_NV12LIN) && usage == AGX_D11_USAGE_DEFAULT && (bind & AGX_D11_BIND_RT) && !(bind & AGX_D11_BIND_UAV) && (w * (fmt == 50u ? 2u : 1u)) % 16u == 0) {
        bind = (bind & ~AGX_D11_BIND_RT) | AGX_D11_BIND_SRV;   /* NV12LIN: plain linear (sampled in place) until the first plane RTV / UAV */
        lin = 1;
    }
    cc.dim = AGX_D11_DIM_TEX2D; cc.usage = usage; cc.bind = bind; cc.cpu_access = cpu; cc.dxgi_format = fmt;
    cc.width = w; cc.height = h; cc.depth = 1; cc.mips = 1; cc.array = 1; cc.samples = 1;
    cc.init_data = init; cc.init_row_pitch = pitch;
    cc.no_layout_va = (agx_gg_bits() & AGX_GG_VIDGPU) != 0;   /* VIDGPU: the planes are sampled by the video pass while the output sits at the layout VA */
    hr = agx_d11_res_create(d, ch, &cc);
    if (hr != 0 || !ch->cur) {
        free(ch);
        return hr ? hr : AGX_D11_E_OUTOFMEMORY;
    }
    if (lin) {
        ch->nv12lin = (uint8_t)(1u | (init ? 2u : 0u));
        ch->nv12_rtbind = rtbind;
    }
    *out = ch;
    return 0;
}

static void nv12_child_free(agx_d11_dev *d, agx_d11_res **p)
{
    if (*p) {
        agx_d11_res_destroy(d, *p);
        free(*p);
        *p = NULL;
    }
}

/* AVDDDI: a BIND_DECODER NV12 array.  AGX_GG_AVDDEC and a device with a decoder registry (agx_d11_dev.dec_wait, set by the video sub-object when the KMD has node 1); otherwise the create is refused like any
 * NV12 shape without a path (E_OUTOFMEMORY: not fatal for the runtime).  The shape: Texture2D, 1 mip, 1 .. AGX_D11_DEC_ARRAY_MAX slices, no multisampling, not shared / primary, even size >= 16 */
#define AGX_D11_DEC_ARRAY_MAX 128u
#define AGX_D11_DEC_BYTES_MAX (512ull << 20)
static int32_t nv12dec_create(agx_d11_dev *d, agx_d11_res *res, const agx_d11_create *c)
{
    const uint32_t w = c->width, h = c->height, n = c->array ? c->array : 1u;
    uint64_t pitch, uv, bytes, slice;
    void *cpu = NULL;

    if (!(agx_gg_bits() & AGX_GG_AVDDEC) || !d->dec_wait || c->dim != AGX_D11_DIM_TEX2D || (c->mips > 1u) || (c->samples > 1u) || c->primary || (c->misc & AGX_D11_MISC_SHARED) ||
        c->usage == AGX_D11_USAGE_STAGING || w < 16u || h < 16u || (w & 1u) || (h & 1u) || w > 4096u || h > 2304u || n > AGX_D11_DEC_ARRAY_MAX) {
        LOG(d, "d3d11 res: NV12 BIND_DECODER %ux%u x%u refused (AVDDEC %d, decoder registry %d, usage %u misc 0x%x)", (unsigned)w, (unsigned)h, (unsigned)n, (agx_gg_bits() & AGX_GG_AVDDEC) != 0,
            d->dec_wait != NULL, (unsigned)c->usage, (unsigned)c->misc);
        return AGX_D11_E_OUTOFMEMORY;
    }
    pitch = ALIGN_UP((uint64_t)w, 64);
    uv = pitch * ALIGN_UP((uint64_t)h, 32);
    bytes = uv + uv / 2u;
    slice = ALIGN_UP(bytes, 0x4000ull);
    if (slice * n > AGX_D11_DEC_BYTES_MAX) {
        LOG(d, "d3d11 res: NV12 BIND_DECODER %ux%u x%u: %llu bytes, above the 512 MiB cap", (unsigned)w, (unsigned)h, (unsigned)n, (unsigned long long)(slice * n));
        return AGX_D11_E_OUTOFMEMORY;
    }
    res_from_create(res, c);
    res->array = n;
    if (agx_kmt_alloc_buffer(d->k, slice * n, AGX_ALLOC_KIND_BUFFER, AGX_KMT_ALLOC_CPU_VISIBLE, NULL, &res->dec) != AGX_KMT_OK) {
        res->magic = 0;
        return AGX_D11_E_OUTOFMEMORY;
    }
    if (agx_kmt_lock(d->k, &res->dec, &cpu) == AGX_KMT_OK) {
        memset(cpu, 0, (size_t)(slice * n));
        (void)agx_kmt_unlock(d->k, &res->dec);
    }
    res->planar = 3;
    res->dec_id = ++d->ident_counter;
    res->dec_pitch = (uint32_t)pitch;
    res->dec_uv_off = uv;
    res->dec_slice_bytes = slice;
    LOG(d, "d3d11 res: NV12 decoder array %ux%u x%u: pitch %u, CbCr at +0x%llx, %llu bytes per slice, va 0x%llx", (unsigned)w, (unsigned)h, (unsigned)n, (unsigned)pitch, (unsigned long long)uv,
        (unsigned long long)slice, (unsigned long long)res->dec.gpu_va);
    return 0;
}

int agx_d11_decsurf_get(const agx_d11_res *r, uint32_t slice, agx_d11_decsurf *out)
{
    if (!r || r->magic != AGX_D11_MAGIC_RES || r->planar != 3 || !out || slice >= r->array)
        return -1;
    out->id = r->dec_id;
    out->slice = slice;
    out->width = r->width;
    out->height = r->height;
    out->pitch = r->dec_pitch;
    out->va = r->dec.gpu_va + (uint64_t)slice * r->dec_slice_bytes;
    out->uv_off = r->dec_uv_off;
    out->bytes = r->dec_uv_off + r->dec_uv_off / 2u;
    return 0;
}

int32_t agx_d11_decsurf_lock(agx_d11_dev *d, agx_d11_res *r, uint32_t slice, const uint8_t **base)
{
    void *p = NULL;

    if (!r || r->magic != AGX_D11_MAGIC_RES || r->planar != 3 || !base)
        return AGX_D11_E_INVALIDARG;
    if (d->dec_wait && d->dec_wait(d->dec_u, r->dec_id, slice) != 0)      /* the decode of this surface is not done (timeout / error): the rows are what they were */
        LOG(d, "d3d11 res: decoder array %u slice %u: the decode did not finish; reading what is there", (unsigned)r->dec_id, (unsigned)slice);
    if (agx_kmt_lock(d->k, &r->dec, &p) != AGX_KMT_OK)
        return AGX_D11_E_FAIL;
    *base = (const uint8_t *)p;
    return 0;
}

void agx_d11_decsurf_unlock(agx_d11_dev *d, agx_d11_res *r)
{
    if (r && r->planar == 3)
        (void)agx_kmt_unlock(d->k, &r->dec);
}

int32_t agx_d11_nv12_create(agx_d11_dev *d, agx_d11_res *res, const agx_d11_create *c)
{
    int32_t hr;
    const uint32_t w = c->width, h = c->height;

    if (c->dxgi_format == 103u && (c->bind & AGX_D11_BIND_DECODER))
        return nv12dec_create(d, res, c);
    if (c->dxgi_format != 103u || !nv12_dims_ok(c))
        return 1;
    res_from_create(res, c);
    if (c->usage == AGX_D11_USAGE_STAGING) {
        res->planar = 2;
        res->nv12_pitch = (uint32_t)ALIGN_UP((uint64_t)w, 64);
        res->nv12blk = (uint8_t *)calloc(1, (size_t)res->nv12_pitch * h * 3u / 2u);
        if (!res->nv12blk) {
            res->magic = 0;
            return AGX_D11_E_OUTOFMEMORY;
        }
        return 0;
    }
    res->planar = 1;
    {
        const uint32_t bind = c->bind & (AGX_D11_BIND_SRV | AGX_D11_BIND_RT | AGX_D11_BIND_UAV);
        const uint8_t *init = (const uint8_t *)c->init_data;
        const uint32_t pitch = c->init_row_pitch ? c->init_row_pitch : w;

        hr = nv12_child(d, &res->plane[0], 62u, w, h, AGX_D11_USAGE_DEFAULT, bind, 0, init, pitch);
        if (hr == 0)
            hr = nv12_child(d, &res->plane[1], 50u, w / 2u, h / 2u, AGX_D11_USAGE_DEFAULT, bind, 0, init ? init + (size_t)pitch * h : NULL, pitch);
        if (hr != 0) {
            nv12_child_free(d, &res->plane[0]);
            res->magic = 0;
            LOG(d, "d3d11 res: NV12 %ux%u: plane create failed (0x%x)", (unsigned)w, (unsigned)h, (unsigned)hr);
            return hr;
        }
    }
    LOG(d, "d3d11 res: NV12 %ux%u usage %u bind 0x%x: planes R8_UINT %ux%u + R8G8_UINT %ux%u", (unsigned)w, (unsigned)h, (unsigned)c->usage, (unsigned)c->bind, (unsigned)w, (unsigned)h, (unsigned)(w / 2u), (unsigned)(h / 2u));
    return 0;
}

static void nv12_destroy(agx_d11_dev *d, agx_d11_res *res)
{
    if (res->planar == 3) {                                  /* AVDDEC: no job may still write the array */
        if (d->dec_wait)
            (void)d->dec_wait(d->dec_u, res->dec_id, 0xffffffffu);
        if (res->dec.handle)
            (void)agx_kmt_free(d->k, &res->dec);
        memset(&res->dec, 0, sizeof res->dec);
        res->magic = 0;
        return;
    }
    for (uint32_t i = 0; i < 2; i++) {
        nv12_child_free(d, &res->plane[i]);
        nv12_child_free(d, &res->pstg[i]);
    }
    free(res->nv12blk);
    res->nv12blk = NULL;
    res->magic = 0;
}

agx_d11_res *agx_d11_nv12_plane(agx_d11_res *r, uint32_t plane_slice)
{
    return (r && r->magic == AGX_D11_MAGIC_RES && r->planar == 1 && plane_slice < 2u) ? r->plane[plane_slice] : NULL;
}

/* NV12LIN: the first RTV / UAV of a plane that was created plain linear.  The plane takes the render-target class: res->bind gets the runtime's bind, a new identity is made by the regular ladder (compressed
 * target), the rows of the linear storage (when anything was ever written) are uploaded into it once, the old identity retires.  The resource struct stays, so views made before follow res->cur */
int32_t agx_d11_nv12_plane_rt(agx_d11_dev *d, agx_d11_res *pl)
{
    agx_d11_ident *old, *n;
    const uint8_t *p = NULL;
    uint32_t spitch;
    int32_t hr = 0;

    if (!d || !pl || !(pl->nv12lin & 1u))
        return 0;
    old = pl->cur;
    if (!old || old->kind != AGX_D11_ID_OWN)
        return -1;
    if (old->use_list == d->open_list && dctx(d))
        agx_d11_flush(dctx(d), AGX_D11_FR_MAP);
    wait_fence(d, old->busy_fence);
    spitch = old->pitch;
    if ((pl->nv12lin & 2u) && !(p = ident_cpu_begin(d, old)))
        return -1;
    pl->bind = pl->nv12_rtbind;
    if (!(n = rename_new(d, pl))) {
        pl->bind = (pl->nv12_rtbind & ~AGX_D11_BIND_RT) | AGX_D11_BIND_SRV;
        if (p)
            ident_cpu_end(d, old, 0);
        LOG(d, "d3d11 res: NV12LIN: plane %ux%u could not take its render-target class", (unsigned)pl->width, (unsigned)pl->height);
        return -1;
    }
    for (uint32_t i = 0; i < pl->nspare; i++)
        agx_d11_dev_retire(d, pl->spare[i]);
    pl->nspare = 0;
    pl->cur = n;
    pl->nv12lin = 0;
    if (p) {
        hr = agx_d11_update(d, pl, 0, NULL, p, spitch, 0, 0);
        ident_cpu_end(d, old, 0);
    }
    LOG(d, "d3d11 res: NV12LIN: plane %ux%u fmt %u -> render-target class (ident %u -> %u)%s", (unsigned)pl->width, (unsigned)pl->height, (unsigned)pl->dxgi_format, (unsigned)old->id, (unsigned)n->id, p ? ", rows carried" : "");
    agx_d11_dev_retire(d, old);
    res_changed(d, pl);
    return hr;
}

static int nv12_box(const agx_d11_res *r, const agx_d11_box *b, uint32_t *l, uint32_t *t, uint32_t *rr, uint32_t *bb)
{
    *l = 0; *t = 0; *rr = r->width; *bb = r->height;
    if (b) {
        if (b->left < 0 || b->top < 0 || b->front != 0 || b->back != 1 || b->right <= b->left || b->bottom <= b->top || (uint32_t)b->right > r->width || (uint32_t)b->bottom > r->height)
            return -1;
        *l = (uint32_t)b->left; *t = (uint32_t)b->top; *rr = (uint32_t)b->right; *bb = (uint32_t)b->bottom;
    }
    return ((*l | *t | *rr | *bb) & 1u) ? 1 : 0;                  /* 1 = unaligned: ignored, as the real drivers do */
}

/* upload one NV12 box from rows at `src` (luma rows, then the chroma rows right behind them: `row_pitch` apart) into the planes of a DEFAULT parent at (dx, dy) */
static int32_t nv12_upload(agx_d11_dev *d, agx_d11_res *dst, uint32_t dx, uint32_t dy, uint32_t l, uint32_t t, uint32_t r, uint32_t b, const uint8_t *luma, const uint8_t *chroma, uint32_t pitch, int whole)
{
    agx_d11_box bx;
    int32_t hr;

    for (uint32_t i = 0; i < 2u; i++)
        if (dst->plane[i] && dst->plane[i]->nv12lin)
            dst->plane[i]->nv12lin |= 2u;
    {   /* the evidence a player log needs: which form the planes had, how often the frame upload ran */
        static unsigned n;

        if (n < 4u || (n % 300u) == 0)
            LOG(d, "d3d11 res: NV12 upload #%u %s box (%u,%u)-(%u,%u) planes %s", n, whole ? "whole" : "sub", (unsigned)l, (unsigned)t, (unsigned)r, (unsigned)b, dst->plane[0] && dst->plane[0]->cur && dst->plane[0]->cur->layout == AGX_LAYOUT_LINEAR ? "linear" : "compressed");
        n++;
    }

    if (whole)
        hr = agx_d11_update(d, dst->plane[0], 0, NULL, luma, pitch, 0, 0);
    else {
        bx.left = (int32_t)dx; bx.top = (int32_t)dy; bx.front = 0; bx.right = (int32_t)(dx + r - l); bx.bottom = (int32_t)(dy + b - t); bx.back = 1;
        hr = agx_d11_update(d, dst->plane[0], 0, &bx, luma, pitch, 0, 0);
    }
    if (hr != 0)
        return hr;
    if (whole)
        return agx_d11_update(d, dst->plane[1], 0, NULL, chroma, pitch, 0, 0);
    bx.left = (int32_t)(dx / 2u); bx.top = (int32_t)(dy / 2u); bx.right = (int32_t)((dx + r - l) / 2u); bx.bottom = (int32_t)((dy + b - t) / 2u);
    return agx_d11_update(d, dst->plane[1], 0, &bx, chroma, pitch, 0, 0);
}

int32_t agx_d11_nv12_update(agx_d11_dev *d, agx_d11_res *res, const agx_d11_box *box, const void *src, uint32_t row_pitch)
{
    uint32_t l, t, r, b;
    int rc;
    const uint8_t *p = (const uint8_t *)src;

    if (!src || res->planar != 1)
        return AGX_D11_E_INVALIDARG;
    rc = nv12_box(res, box, &l, &t, &r, &b);
    if (rc < 0)
        return AGX_D11_E_INVALIDARG;
    if (rc > 0) {
        LOG(d, "d3d11 res: NV12 UpdateSubresource of an unaligned box (%u,%u)-(%u,%u): ignored", (unsigned)l, (unsigned)t, (unsigned)r, (unsigned)b);
        return 0;
    }
    return nv12_upload(d, res, l, t, l, t, r, b, p, p + (size_t)row_pitch * (b - t), row_pitch, box == NULL);
}

/* the GPU readback of a DEFAULT parent's planes into its hidden linear staging children (recorded copies; the CPU reads them after the fence) */
static int32_t nv12_readback_rec(agx_d11_dev *d, agx_d11_res *src)
{
    agx_d11_copy_desc cd;

    if (!dctx(d))
        return AGX_D11_E_FAIL;
    for (uint32_t i = 0; i < 2; i++) {
        if (!src->pstg[i]) {
            int32_t hr = nv12_child(d, &src->pstg[i], i ? 50u : 62u, i ? src->width / 2u : src->width, i ? src->height / 2u : src->height, AGX_D11_USAGE_STAGING, 0, 3u, NULL, 0);

            if (hr != 0)
                return hr;
        }
        memset(&cd, 0, sizeof cd);
        if (agx_d11_copy(dctx(d), src->pstg[i]->cur, src->plane[i]->cur, &cd) != 0)
            return AGX_D11_E_FAIL;
    }
    return 0;
}

/* wait for the readback and hand the plane rows: p[i] valid until nv12_readback_end */
static int32_t nv12_readback_get(agx_d11_dev *d, agx_d11_res *src, agx_d11_mapped m[2])
{
    for (uint32_t i = 0; i < 2; i++) {
        int32_t hr = agx_d11_map(d, src->pstg[i], 0, AGX_D11_MAP_READ, 0, &m[i]);

        if (hr != 0) {
            if (i)
                (void)agx_d11_unmap(d, src->pstg[0], 0);
            return hr;
        }
    }
    return 0;
}

static void nv12_readback_end(agx_d11_dev *d, agx_d11_res *src)
{
    (void)agx_d11_unmap(d, src->pstg[0], 0);
    (void)agx_d11_unmap(d, src->pstg[1], 0);
}

int32_t agx_d11_nv12_map(agx_d11_dev *d, agx_d11_res *res, uint32_t type, agx_d11_mapped *out)
{
    (void)d;
    (void)type;
    if (res->planar != 2 || res->mapped)
        return AGX_D11_E_INVALIDARG;
    res->mapped = 1;
    out->data = res->nv12blk;
    out->row_pitch = res->nv12_pitch;
    out->depth_pitch = res->nv12_pitch * res->height * 3u / 2u;
    return 0;
}

int32_t agx_d11_nv12_copy(agx_d11_dev *d, struct agx_d11_ctx *ctx, agx_d11_res *dst, uint32_t dx, uint32_t dy, agx_d11_res *src, const agx_d11_box *box)
{
    uint32_t l, t, r, b;
    int rc;
    int32_t hr;
    const int whole = box == NULL && dx == 0 && dy == 0;

    (void)ctx;
    if (!dst || !src || !dst->planar || !src->planar || (whole && (dst->width != src->width || dst->height != src->height)))
        return AGX_D11_E_INVALIDARG;
    rc = nv12_box(src, box, &l, &t, &r, &b);
    if (rc < 0)
        return AGX_D11_E_INVALIDARG;
    if (rc > 0 || ((dx | dy) & 1u) || dx + (r - l) > dst->width || dy + (b - t) > dst->height) {
        LOG(d, "d3d11 res: NV12 copy of an unaligned / outside box (%u,%u)-(%u,%u) to (%u,%u): ignored", (unsigned)l, (unsigned)t, (unsigned)r, (unsigned)b, (unsigned)dx, (unsigned)dy);
        return 0;
    }
    if (dst->planar == 2 && src->planar == 2) {               /* block to block */
        for (uint32_t y = t; y < b; y++)
            memcpy(dst->nv12blk + (size_t)(dy + y - t) * dst->nv12_pitch + dx, src->nv12blk + (size_t)y * src->nv12_pitch + l, r - l);
        for (uint32_t y = t / 2u; y < b / 2u; y++)
            memcpy(dst->nv12blk + (size_t)(dst->height + dy / 2u + y - t / 2u) * dst->nv12_pitch + dx, src->nv12blk + (size_t)(src->height + y) * src->nv12_pitch + l, r - l);
        return 0;
    }
    if (dst->planar == 1 && src->planar == 2) {               /* CPU block into the planes */
        return nv12_upload(d, dst, dx, dy, l, t, r, b, src->nv12blk + (size_t)t * src->nv12_pitch + l, src->nv12blk + (size_t)(src->height + t / 2u) * src->nv12_pitch + l, src->nv12_pitch, whole);
    }
    if (dst->planar == 2 && src->planar == 1) {               /* planes into the block: a whole copy (the partial readback would have to merge with the block) */
        if (!whole) {
            LOG(d, "d3d11 res: NV12 copy of a box from the planes into a STAGING NV12 is not served: ignored");
            return 0;
        }
        {
            agx_d11_mapped m[2];

            if ((hr = nv12_readback_rec(d, src)) != 0 || (hr = nv12_readback_get(d, src, m)) != 0)
                return hr;
            for (uint32_t y = 0; y < dst->height; y++)
                memcpy(dst->nv12blk + (size_t)y * dst->nv12_pitch, (const uint8_t *)m[0].data + (size_t)y * m[0].row_pitch, dst->width);
            for (uint32_t y = 0; y < dst->height / 2u; y++)
                memcpy(dst->nv12blk + (size_t)(dst->height + y) * dst->nv12_pitch, (const uint8_t *)m[1].data + (size_t)y * m[1].row_pitch, dst->width);
            nv12_readback_end(d, src);
        }
        return 0;
    }
    /* planes to planes: readback of the source, upload into the destination */
    {
        agx_d11_mapped m[2];

        if ((hr = nv12_readback_rec(d, src)) != 0)
            return hr;
        if ((hr = nv12_readback_get(d, src, m)) != 0)
            return hr;
        hr = nv12_upload(d, dst, dx, dy, l, t, r, b, (const uint8_t *)m[0].data + (size_t)t * m[0].row_pitch + l, (const uint8_t *)m[1].data + (size_t)(t / 2u) * m[1].row_pitch + l, m[0].row_pitch, 0);
        nv12_readback_end(d, src);
        return hr;
    }
}

int32_t agx_d11_buf_cpu(agx_d11_dev *d, agx_d11_res *r, const uint8_t **p, uint32_t *bytes)
{
    uint8_t *q;

    if (!r || r->magic != AGX_D11_MAGIC_RES || r->dim != AGX_D11_DIM_BUFFER || !r->cur || !p)
        return AGX_D11_E_INVALIDARG;
    if (!(q = ident_cpu_begin(d, r->cur)))
        return AGX_D11_E_FAIL;
    *p = q;
    if (bytes)
        *bytes = r->width;
    return 0;
}

void agx_d11_buf_cpu_end(agx_d11_dev *d, agx_d11_res *r)
{
    if (r && r->cur)
        ident_cpu_end(d, r->cur, 0);
}

/* AVDDDI: CopySubresourceRegion / the processor's pull from slice `sslice` of a decoder array (CPU rows, after the decode finished) into a DEFAULT planar parent (the planes, an upload) or a STAGING block */
int32_t agx_d11_nv12_copy_dec(agx_d11_dev *d, agx_d11_res *dst, uint32_t dx, uint32_t dy, agx_d11_res *src, uint32_t sslice, const agx_d11_box *box)
{
    const uint8_t *base, *luma, *chroma;
    uint32_t l, t, r, b;
    int rc;
    int32_t hr;
    const int whole = box == NULL && dx == 0 && dy == 0;

    if (!dst || !src || src->planar != 3 || (dst->planar != 1 && dst->planar != 2) || sslice >= src->array || (whole && (dst->width != src->width || dst->height != src->height)))
        return AGX_D11_E_INVALIDARG;
    rc = nv12_box(src, box, &l, &t, &r, &b);
    if (rc < 0)
        return AGX_D11_E_INVALIDARG;
    if (rc > 0 || ((dx | dy) & 1u) || dx + (r - l) > dst->width || dy + (b - t) > dst->height) {
        LOG(d, "d3d11 res: NV12 copy of an unaligned / outside box (%u,%u)-(%u,%u) to (%u,%u): ignored", (unsigned)l, (unsigned)t, (unsigned)r, (unsigned)b, (unsigned)dx, (unsigned)dy);
        return 0;
    }
    if ((hr = agx_d11_decsurf_lock(d, src, sslice, &base)) != 0)
        return hr;
    luma = base + (size_t)sslice * src->dec_slice_bytes;
    chroma = luma + src->dec_uv_off;
    if (dst->planar == 2) {
        for (uint32_t y = t; y < b; y++)
            memcpy(dst->nv12blk + (size_t)(dy + y - t) * dst->nv12_pitch + dx, luma + (size_t)y * src->dec_pitch + l, r - l);
        for (uint32_t y = t / 2u; y < b / 2u; y++)
            memcpy(dst->nv12blk + (size_t)(dst->height + dy / 2u + y - t / 2u) * dst->nv12_pitch + dx, chroma + (size_t)y * src->dec_pitch + l, r - l);
        hr = 0;
    } else {
        hr = nv12_upload(d, dst, dx, dy, l, t, r, b, luma + (size_t)t * src->dec_pitch + l, chroma + (size_t)(t / 2u) * src->dec_pitch + l, src->dec_pitch, whole);
    }
    agx_d11_decsurf_unlock(d, src);
    return hr;
}

int32_t agx_d11_res_create(agx_d11_dev *d, agx_d11_res *res, const agx_d11_create *c)
{
    int rc;

    agx_fmt_yuy2_on = 1;   /* YUY2FMT (VIDEO.md C2): the packed video formats have a memory-only layout */
    if (c->dxgi_format == 103u && (rc = agx_d11_nv12_create(d, res, c)) != 1)
        return rc;
    res_from_create(res, c);
    rc = c->primary ? agx_d11_primary_create(d, res, c->primary, c->driver_flags_out) : agx_d11_ident_create(d, res, NULL);
    if (rc != 0) {
        res->magic = 0;
        /* INTEGRATION.md 152: a resource the generators cannot make (rc -1: a format / mip / array class outside them, e.g. the 32x32 A8_UNORM render target with GENERATE_MIPS that the session-0 probe of run 151 created
         * 124 times) is a failed create the application sees, like an allocation failure: E_OUTOFMEMORY is non-fatal for d3d11.dll, E_INVALIDARG removed the device (the runtime has validated the arguments already) */
        return AGX_D11_E_OUTOFMEMORY;
    }
    if (agx_d11_res_cpuside(res) && c->init_all) {           /* GG1: every subresource of a memory-only texture (the DDI array: level + layer * mips; a 3-D texture one per level) */
        const uint32_t nsub = res->dim == AGX_D11_DIM_TEX3D ? res->mips : res->mips * (res->dim == AGX_D11_DIM_CUBE && (res->array % 6u) ? res->array * 6u : res->array);
        uint32_t i;

        for (i = 0; i < nsub && i < c->ninit; i++) {
            int32_t hr;

            if (!c->init_all[i].data)
                continue;
            hr = mem_update(d, res, i, NULL, c->init_all[i].data, c->init_all[i].row_pitch, c->init_all[i].slice_pitch);
            if (hr != 0) {
                agx_d11_res_destroy(d, res);
                return hr;
            }
        }
        return 0;
    }
    if (c->init_data) {                                      /* the identity is fresh and idle: the write-now path (N1.6 path A; GPU-only: a recorded upload) */
        int32_t hr = agx_d11_update(d, res, 0, NULL, c->init_data, c->init_row_pitch, c->init_slice_pitch, AGX_D11_COPY_DISCARD | AGX_D11_COPY_NO_OVERWRITE);

        if (hr != 0) {
            agx_d11_res_destroy(d, res);
            return hr;
        }
    }
    return 0;
}

int32_t agx_d11_res_open(agx_d11_dev *d, agx_d11_res *res, void *rt_resource, const void *priv, uint32_t priv_size, uint64_t kmt_handle)
{
    agx_shared_desc sd;
    agx_kmt_alloc a;
    const char *why = "";
    agx_d11_ident *id;

    memset(res, 0, sizeof *res);
    memset(&a, 0, sizeof a);
    if (!priv || agx_shared_open(d->k, priv, priv_size, kmt_handle, &sd, &a, &why) != 0) {
        LOG(d, "d3d11 res: open handle 0x%llx refused: %s", (unsigned long long)kmt_handle, why && why[0] ? why : "no private data");
        return AGX_D11_E_INVALIDARG;
    }
    if (!(id = ident_new(d))) {
        (void)agx_kmt_close_opened(d->k, &a);
        return AGX_D11_E_OUTOFMEMORY;
    }
    res->magic = AGX_D11_MAGIC_RES;
    res->rt_resource = rt_resource;
    res->opened = 1;
    res->shared = 1;
    res->usage = AGX_D11_USAGE_DEFAULT;
    res->dim = sd.is_buffer ? AGX_D11_DIM_BUFFER : AGX_D11_DIM_TEX2D;
    res->width = sd.is_buffer ? (uint32_t)sd.size_bytes : sd.width;
    res->height = sd.is_buffer ? 1u : sd.height;
    res->depth = res->mips = res->array = res->samples = 1;
    res->dxgi_format = sd.dxgi_format;
    id->kind = AGX_D11_ID_OPENED;
    id->alloc = a;
    id->gpu_only = (uint8_t)(sd.gpu_only != 0);
    id->linrt = (uint8_t)(sd.layout == AGX_LAYOUT_LINEAR && sd.kind == AGX_ALLOC_KIND_TARGET);   /* closes the DISPLAY.md 12.9.2 gap: opened resources carry linrt */
    id->va = a.gpu_va;
    id->size = a.size;
    id->layout = sd.layout;
    id->pitch = sd.pitch_bytes;
    if (!sd.is_buffer && sd.kind == AGX_ALLOC_KIND_TARGET && sd.layout == AGX_LAYOUT_COMPRESSED && sd.pitch_bytes == 0) {
        /* OPENPITCH (CYANPROBE2 bug A): the creator's private data carries pitch 0 for a compressed target (agx_d11_res_create); the submit validator wants pitch >= width * bpp
         * (agx_submit_abi.c E_TARGET), so a pass into the opened surface was dropped.  The creator's own derivation: the row bytes of the logical size. */
        const agx_gen1_rtfmt *orf = agx_gen1_rt_format(sd.dxgi_format);

        if (orf && sd.width)
            id->pitch = sd.width * orf->bpp;
    }
    id->width = res->width; id->height = res->height; id->dxgi_format = sd.dxgi_format; id->mips = 1; id->array = 1;
    if ((agx_gg_bits() & AGX_GG_SHAREDPLAIN) && sd.plain && !sd.is_buffer && sd.gpu_only) {   /* RIBBON5: the creator stored it plain twiddled: read / render it with the plain states, never the tag plane */
        id->nocomp = 1;
    }
    if (make_resident(d, a.handle) != 0) {
        (void)agx_kmt_close_opened(d->k, &id->alloc);
        ident_give_back(d, id);
        res->magic = 0;
        return AGX_D11_E_OUTOFMEMORY;
    }
    if (!id->gpu_only) {
        (void)agx_front_heap_register(d->front, &id->alloc);   /* buffers and textures alike: opened CPU-visible surfaces can be read by the generator */
        (void)agx_front_mem_register(d->front, &id->alloc);
    }
    id->id = next_id(d);
    if (id->nocomp && agx_front_nocomp_set(d->front, id->id, 1) != 0) {
        LOG(d, "d3d11 res: SHAREDPLAIN: no room to register plain identity %u (opened)", (unsigned)id->id);
        id->nocomp = 0;
    }
    res->cur = id;
    LOG(d, "d3d11 res: open handle 0x%llx %ux%u fmt %u layout %u%s%s -> ident %u va 0x%llx", (unsigned long long)kmt_handle, (unsigned)res->width, (unsigned)res->height, (unsigned)sd.dxgi_format,
        (unsigned)sd.layout, id->linrt ? " LinearRT" : "", id->nocomp ? " plain (SHAREDPLAIN)" : "", (unsigned)id->id, (unsigned long long)id->va);
    return 0;
}

/* P9HANG round 22: the private data of a shared texture carries its storage (AGX_FMT_*), and A8_UNORM is the r8 storage, so an opened A8 surface decodes as R8_UNORM (agx_shared_decode takes
 * the first row of that storage).  A view or a copy stays inside the resource's format family and A8_UNORM has no other member, so an A8_UNORM view or copy partner of an opened "R8_UNORM"
 * resource says it is A8: it takes that format (170: dwm refused 945 lists that sample the shared A8 glyph surfaces of explorer / XAML through A8 views, "sampled in its own format") */
void agx_d11_res_opened_format(agx_d11_res *res, uint32_t fmt)
{
    if (!res || !res->opened || fmt != AGX_DXGI_A8_UNORM || res->dxgi_format != AGX_DXGI_R8_UNORM)
        return;
    res->dxgi_format = fmt;
    if (res->cur)
        res->cur->dxgi_format = fmt;
}

void agx_d11_res_destroy(agx_d11_dev *d, agx_d11_res *res)
{
    if (!res || res->magic != AGX_D11_MAGIC_RES)
        return;
    if (res->planar) {
        nv12_destroy(d, res);
        return;
    }
    if (res->mapped) {
        LOG(d, "d3d11 res: DestroyResource of a mapped resource (unmapped here)");
        (void)agx_d11_unmap(d, res, res->map_sub);
    }
    if (res->cur)
        agx_d11_dev_retire(d, res->cur);
    for (uint32_t i = 0; i < res->nspare; i++)
        agx_d11_dev_retire(d, res->spare[i]);
    res->cur = NULL;
    res->nspare = 0;
    res->magic = 0;                                          /* the runtime frees `res` itself after we return */
    agx_d11_dev_retire_drain(d);
}

/* ------------------------------------------------------------------------------------------------ */
/* staging areas, recorded copies */

/* a CPU-writable staging area of `bytes`: a SUB area, or a temporary OWN buffer above AGX_D11_SUB_MAX; retired by the caller after the copy */
static int stage_get(agx_d11_dev *d, uint64_t bytes, agx_d11_ident **out)
{
    agx_d11_res tmp;
    agx_d11_ident *id = NULL;

    if (bytes <= AGX_D11_SUB_MAX) {
        if (agx_d11_sub_alloc(d, bytes, &id) != 0)
            return -1;
        id->width = (uint32_t)bytes; id->height = 1; id->mips = 1; id->array = 1;
        *out = id;
        return 0;
    }
    if (bytes > 0xffffffffull)
        return -1;
    memset(&tmp, 0, sizeof tmp);
    tmp.magic = AGX_D11_MAGIC_RES;
    tmp.dim = AGX_D11_DIM_BUFFER;
    tmp.usage = AGX_D11_USAGE_DYNAMIC;
    tmp.width = (uint32_t)bytes;
    tmp.height = tmp.depth = tmp.mips = tmp.array = tmp.samples = 1;
    if (agx_d11_ident_create(d, &tmp, NULL) != 0)
        return -1;
    *out = tmp.cur;
    return 0;
}

static void touch(agx_d11_dev *d, agx_d11_ident *id, uint32_t access)
{
    if (dctx(d))
        agx_d11_touch(dctx(d), id, access);
}

static int tex_geometry(const agx_d11_res *res, uint32_t *bpp, const agx_gen1_texfmt **btf)
{
    *btf = agx_gen1_tex_format(res->dxgi_format);
    *bpp = *btf ? (*btf)->bpp : agx_front_format_bytes(res->dxgi_format);
    if (*bpp == 0) {                                         /* REMOVAL2: a typeless member (R16_TYPELESS of a depth texture, Wine test_format_compatibility) has the size of its family, no sampled / target row */
        const agx_fmt *f = agx_fmt_get(res->dxgi_format);

        if (f && f->cls != AGX_FMTC_BLOCK && f->bw == 1 && f->bh == 1)
            *bpp = f->bytes;
    }
    return *bpp != 0;
}

/* the agx_copy_texture of an upload of a staged footprint (tight rows, `spitch`) into level `sub` of dst at (x, y) */
static void fill_copy_tex(agx_copy_texture *c, const agx_d11_res *res, const agx_d11_ident *dst, const agx_d11_ident *src, uint32_t sub, uint32_t x, uint32_t y, uint32_t cw, uint32_t ch, uint32_t spitch)
{
    memset(c, 0, sizeof *c);
    c->dst_resource_id = dst->id;
    c->dst_subresource = sub;
    c->dst_x = x; c->dst_y = y;
    c->dst_width = res->width;
    c->dst_height = res->dim == AGX_D11_DIM_TEX1D ? 1u : res->height;
    c->dst_format = res->dxgi_format;
    c->src_va = src->va;
    c->src_resource_id = src->id;
    c->src_format = res->dxgi_format;
    c->src_width = cw; c->src_height = ch; c->src_depth = 1;
    c->src_row_pitch = spitch;
    c->src_slice_pitch = spitch * ch;
    c->dst_va = dst->va;
    c->dst_pitch = dst->pitch;
    c->dst_layout = dst->layout;
    c->dst_mips = dst->mips;
}

/* P9HANG round 20: a GPU-only target (VidMm refused it CPU-visible, rule 0x33bb: dwm's / explorer's shared surfaces) has no CPU view, so a CPU op on it (run_upload, run_uav_clear) can never run
 * and fails the whole list (168: 54 class-3 lists in dwm, 12 in explorer).  Its writes go through the copy pass instead: the bytes sit in a CPU-written linear staging area, sampled point-wise
 * and written through the PBE into the target box (agx_flist_blit, DWMCOPY.md), ordered like a draw.  0 = recorded, -1 = no copy-pass form (nothing recorded). */
static int gpu_only_blit_from(agx_d11_dev *d, agx_d11_ident *dst, agx_d11_ident *stage, uint32_t sw, uint32_t sh, uint32_t spitch, uint32_t dxgi, const agx_rect *sr, const agx_rect *dr)
{
    agx_d11_ctx *c = dctx(d);
    const agx_gen1_rtfmt *rf = agx_gen1_rt_format(dxgi);
    agx_srv s;
    agx_target t;

    if (!c || !rf || !stage || !dst)
        return -1;
    memset(&s, 0, sizeof s);
    s.resource_id = stage->id;
    s.gpu_va = stage->va;
    s.size_bytes = (uint64_t)spitch * sh;
    s.width = sw;
    s.height = sh;
    s.pitch_bytes = spitch;
    s.dxgi_format = s.view_format = dxgi;
    s.layout = AGX_LAYOUT_LINEAR;
    s.mip_levels = 1;
    s.swizzle = 0x1688u;                                     /* D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING */
    s.res_mips = 1;
    memset(&t, 0, sizeof t);
    t.gpu_va = dst->va;
    t.size_bytes = dst->size;
    t.width = dst->width;
    t.height = dst->height;
    t.pitch_bytes = dst->pitch;
    t.format = agx_gen1_rt_abi(rf);
    t.resource_id = dst->id;
    t.layout = dst->layout;
    t.dxgi_format = dxgi;
    t.linrt = dst->linrt;
    t.nocomp = dst->nocomp;                                  /* TYPELESS2 */
    agx_d11_set_kind(c, AGX_D11_KIND_RENDER);
    agx_d11_touch(c, stage, AGX_D11_A_GR);
    if (stage->kind == AGX_D11_ID_SUB && stage->chunk)
        agx_d11_touch_chunk(c, stage->chunk);                /* the chunk belongs to the list that reads it */
    agx_d11_touch(c, dst, AGX_D11_A_GW);
    agx_d11_set_kind(c, AGX_D11_KIND_RENDER);                /* after the touches: a flush inside them resets the kind */
    if (agx_flist_blit(&c->list, &s, sr, &t, dr, 0) != 0)
        return -1;
    c->passes_since_flush++;
    c->ops_since_flush++;
    return 0;
}

static int gpu_only_upload(agx_d11_dev *d, agx_d11_ident *dst, agx_d11_ident *stage, const agx_copy_texture *c)
{
    agx_rect sr, dr;

    if (c->dst_subresource != 0 || dst->mips > 1u || dst->array > 1u || c->src_format != c->dst_format)
        return -1;
    sr.left = 0; sr.top = 0; sr.right = (int32_t)c->src_width; sr.bottom = (int32_t)c->src_height;
    dr.left = (int32_t)c->dst_x; dr.top = (int32_t)c->dst_y; dr.right = (int32_t)(c->dst_x + c->src_width); dr.bottom = (int32_t)(c->dst_y + c->src_height);
    return gpu_only_blit_from(d, dst, stage, c->src_width, c->src_height, c->src_row_pitch, c->dst_format, &sr, &dr);
}

/* the clear of rectangles of a GPU-only texture (ClearView / ClearUnorderedAccessView on dwm's shared 1024x1024 target, 168): one staging texel holding the packed clear value, stretched over each
 * rectangle by the copy pass (point sampling of a 1x1 source: the same value everywhere).  No rectangle = the whole level.  0 = recorded, -1 = no copy-pass form (logged by the caller). */
int agx_d11_gpu_only_fill(agx_d11_dev *d, agx_d11_ident *id, uint64_t va, uint32_t w, uint32_t h, uint32_t dxgi, const uint8_t pat[16], uint32_t elem, const agx_rect *rects, uint32_t nrects)
{
    agx_d11_ident *stage = NULL;
    agx_rect full, sr;
    uint8_t *p;
    uint32_t i, n = nrects ? nrects : 1u;
    int rc = 0;

    if (!d || !id || va != id->va || elem == 0 || elem > 16 || !agx_gen1_rt_format(dxgi))
        return -1;                                           /* a slice other than 0, or a format with no target form */
    if (stage_get(d, 16, &stage) != 0)
        return -1;
    if (!(p = ident_cpu_begin(d, stage))) {
        agx_d11_dev_retire(d, stage);
        return -1;
    }
    memset(p, 0, 16);
    memcpy(p, pat, elem);
    ident_cpu_end(d, stage, 1);
    full.left = 0; full.top = 0; full.right = (int32_t)w; full.bottom = (int32_t)h;
    sr.left = 0; sr.top = 0; sr.right = 1; sr.bottom = 1;
    for (i = 0; i < n && rc == 0; i++) {
        agx_rect r = nrects ? rects[i] : full;

        if (r.left < 0) r.left = 0;
        if (r.top < 0) r.top = 0;
        if (r.right > (int32_t)w) r.right = (int32_t)w;
        if (r.bottom > (int32_t)h) r.bottom = (int32_t)h;
        if (r.right <= r.left || r.bottom <= r.top)
            continue;
        rc = gpu_only_blit_from(d, id, stage, 1, 1, 16, dxgi, &sr, &r);
    }
    agx_d11_dev_retire(d, stage);
    return rc;
}

/* VIDGPU: `n` bytes of `data` copied into a stage identity at an `align`-aligned address (retire the identity with agx_d11_dev_retire once the list entry that reads it is recorded); *off = the byte offset of
 * the copy inside the identity (its address is stage->va + *off).  0 + *stage, or -1 */
int agx_d11_stage_bytes(agx_d11_dev *d, const void *data, uint32_t n, uint32_t align, agx_d11_ident **stage, uint32_t *off)
{
    uint8_t *p;
    uint32_t o;

    if (!d || !data || !n || !align || (align & (align - 1)) || !stage || !off || stage_get(d, (uint64_t)n + align, stage) != 0)
        return -1;
    if (!(p = ident_cpu_begin(d, *stage))) {
        agx_d11_dev_retire(d, *stage);
        *stage = NULL;
        return -1;
    }
    o = (uint32_t)((((*stage)->va + align - 1) & ~(uint64_t)(align - 1)) - (*stage)->va);
    memset(p, 0, (size_t)n + align);
    memcpy(p + o, data, n);
    ident_cpu_end(d, *stage, 1);
    *off = o;
    return 0;
}

/* path C / fallback of a texture upload: touch (the tracker may flush first), then record */
static int record_upload(agx_d11_dev *d, agx_d11_res *res, agx_d11_ident *dst, agx_d11_ident *stage, const agx_copy_texture *c)
{
    agx_copy_texture cc = *c;

    if (!dctx(d))
        return -1;
    if (dst->gpu_only) {                                     /* P9HANG round 20: no CPU view, the copy pass writes it */
        static unsigned logged;

        if (gpu_only_upload(d, dst, stage, c) == 0) {
            if (logged++ < 16)
                LOG(d, "d3d11 res: upload of %ux%u texels at %u,%u into the GPU-only ident %u (%ux%u fmt %u) by a copy pass", (unsigned)c->src_width, (unsigned)c->src_height, (unsigned)c->dst_x,
                    (unsigned)c->dst_y, (unsigned)dst->id, (unsigned)dst->width, (unsigned)dst->height, (unsigned)c->dst_format);
            return 0;
        }
        LOG(d, "d3d11 res: upload into the GPU-only ident %u (fmt %u, subresource %u) has no copy-pass form: dropped (the list keeps running)", (unsigned)dst->id, (unsigned)c->dst_format,
            (unsigned)c->dst_subresource);
        return 0;
    }
    touch(d, dst, AGX_D11_A_PRE_W);
    touch(d, stage, AGX_D11_A_PRE_R);
    if (stage->kind == AGX_D11_ID_SUB && stage->chunk)
        agx_d11_touch_chunk(dctx(d), stage->chunk);          /* a flush inside the touches moved the open list: the chunk belongs to the list that reads it */
    cc.dst_va = dst->va + (c->dst_va - dst->va);             /* REMOVAL2: keep the offset of an array slice (fill_copy_tex names the identity's own va + the slice stride) */
    cc.dst_resource_id = dst->id; cc.src_va = stage->va; cc.src_resource_id = stage->id;
    (void)res;
    agx_flist_copy_texture(&dctx(d)->list, &cc);
    dctx(d)->ops_since_flush++;
    return 0;
}

static int record_buffer_copy(agx_d11_dev *d, agx_d11_ident *dst, uint64_t dst_off, agx_d11_ident *stage, uint64_t bytes)
{
    agx_copy_buffer c;

    if (!dctx(d))
        return -1;
    touch(d, dst, AGX_D11_A_PRE_W);
    touch(d, stage, AGX_D11_A_PRE_R);
    if (stage->kind == AGX_D11_ID_SUB && stage->chunk)
        agx_d11_touch_chunk(dctx(d), stage->chunk);
    memset(&c, 0, sizeof c);
    c.dst_resource_id = dst->id;
    c.src_resource_id = stage->id;
    c.dst_va = dst->va + dst_off;
    c.src_va = stage->va;
    c.bytes = bytes;
    agx_flist_copy_buffer(&dctx(d)->list, &c);
    dctx(d)->ops_since_flush++;
    return 0;
}

/* ------------------------------------------------------------------------------------------------ */
/* GG1: memory-only textures (no GPU path): CPU access through agx_layout */

static uint32_t minify1(uint32_t v, uint32_t l) { v = l >= 32 ? 0 : v >> l; return v ? v : 1u; }

/* subresource s = level + layer * mips (a 3-D texture: one subresource per level).  0 = ok, -1 = out of range */
static int mem_sub(const agx_d11_res *res, const agx_layout *L, uint32_t sub, uint32_t *level, uint32_t *layer)
{
    const uint32_t mips = L->levels ? L->levels : 1u;

    if (res->dim == AGX_D11_DIM_TEX3D) {
        if (sub >= mips)
            return -1;
        *level = sub;
        *layer = 0;
        return 0;
    }
    *level = sub % mips;
    *layer = sub / mips;
    return *layer < L->layers ? 0 : -1;
}

/* LAYOUT3D (AGX_GG_LAYOUT3D): the CPU side of a codec allocation (agx_d11_ident.l3d).  Subresource (level, slice) of Apple's packed layout (agx_rtview_make, G4B R3: the slice's chain at the
 * layer stride, the tag plane behind every slice, a level's tags behind the earlier levels') is read and written as one surface of the level's extent: compressed levels through agx_fbc
 * (decode / raw-record encode, the D.24 / D.29 codec of single-level targets), plain levels (a side under 16 px, or a level past the tag loop) as Morton texels.  slice = array layer / cube face /
 * 3-D slice of that level */
static uint32_t l3d_layers(const agx_d11_res *r)
{
    if (r->dim == AGX_D11_DIM_TEX3D)
        return r->depth ? r->depth : 1u;
    return (r->array ? r->array : 1u) * (r->dim == AGX_D11_DIM_CUBE && (r->array % 6u) != 0 ? 6u : 1u);
}

typedef struct l3d_sub {
    struct agx_fbc_surf s;
    uint64_t data_off, tag_off, data_max;
    uint32_t bpp;
} l3d_sub;

static int l3d_sub_make(const agx_d11_res *r, uint32_t level, uint32_t slice, l3d_sub *o)
{
    agx_rtview v;
    unsigned fbc;
    int comp;

    if (agx_front_rt_fbc_format(r->dxgi_format, &fbc) != 0 ||
        agx_rtview_make(r->dim, r->width, r->height, l3d_layers(r), r->mips ? r->mips : 1u, agx_fmt_get(r->dxgi_format), level, slice, &v) != 0)
        return -1;
    comp = agx_gen1_rt_compressed(r->width, r->height) && v.level_comp;
    if (agx_fbc_layout(&o->s, v.w, v.h, fbc, 1, (unsigned)comp) != AGX_OK)
        return -1;
    o->data_off = v.base_off + v.level_off;
    o->data_max = v.level_bytes;
    o->tag_off = v.tag_off + v.level_tag_off;
    o->bpp = agx_fbc_bpp(fbc);
    if (comp && (o->s.data_bytes > v.level_bytes || o->tag_off + o->s.tag_bytes > v.alloc_bytes))
        return -1;
    return 0;
}

/* the rectangle (x, y, w, h) of (level, slice) <-> `lin` (rows of w texels, `pitch` bytes apart); store = 1 writes the allocation at `base`.  0 = ok */
static int l3d_rect(const agx_d11_res *r, uint8_t *base, uint32_t level, uint32_t slice, uint8_t *lin, uint32_t pitch, uint32_t x, uint32_t y, uint32_t w, uint32_t h, int store)
{
    l3d_sub u;
    uint8_t *img, *data;
    size_t n;
    uint32_t i, j;
    int rc = -1;

    if (l3d_sub_make(r, level, slice, &u) != 0 || x + w > u.s.w || y + h > u.s.h)
        return -1;
    data = base + u.data_off;
    if (!u.s.compressed) {
        for (j = 0; j < h; j++)
            for (i = 0; i < w; i++) {
                const uint64_t off = agx_fbc_plain_off(&u.s, x + i, y + j);
                uint8_t *l = lin + (uint64_t)j * pitch + (uint64_t)i * u.bpp;

                if (off + u.bpp > u.data_max)
                    return -1;
                if (store)
                    memcpy(data + off, l, u.bpp);
                else
                    memcpy(l, data + off, u.bpp);
            }
        return 0;
    }
    n = (size_t)u.s.w * u.s.h * u.bpp;
    if (!(img = (uint8_t *)calloc(1, n)))
        return -1;
    if ((!store || x || y || w != u.s.w || h != u.s.h) &&
        agx_fbc_decode(&u.s, data, u.s.data_bytes, base + u.tag_off, u.s.tag_bytes, img, n, NULL) != AGX_OK)
        goto out;
    for (j = 0; j < h; j++) {
        uint8_t *p = img + ((size_t)(y + j) * u.s.w + x) * u.bpp, *l = lin + (uint64_t)j * pitch;

        if (store)
            memcpy(p, l, (size_t)w * u.bpp);
        else
            memcpy(l, p, (size_t)w * u.bpp);
    }
    rc = store ? (agx_fbc_encode(&u.s, img, n, 0, data, u.s.data_bytes, base + u.tag_off, u.s.tag_bytes) == AGX_OK ? 0 : -1) : 0;
out:
    free(img);
    return rc;
}

/* GENMIPS3 (AGX_GG_GENMIPS, a log must be listening, no output byte changes): the raw bytes of every level of slice 0 of an rtview chain, summarised in one line per level: data bytes != 0 and a hash,
 * the tag plane as counts of 0x7f (raw), 0x03 (solid), other non-zero and zero, and a hash.  Logged once at the end of genmips_gpu ("recorded": what the CPU wrote, the GPU has not run yet) and once in the
 * readback copy after its flush and fence wait ("after"), so the two lines of a level say whether the GPU changed any byte of it (GENMIPS3.md) */
static const agx_d11_ident *g_gm_raw_id;

void agx_d11_rtview_raw_log(agx_d11_dev *d, agx_d11_res *r, const char *when)
{
    agx_d11_ident *id;
    uint8_t *base;
    uint32_t k;

    if (!d || !d->log || !r || !(id = r->cur) || !id->l3d)
        return;
    if (!strcmp(when, "after") && g_gm_raw_id != id)
        return;
    if (!(base = ident_cpu_begin(d, id)))
        return;
    if (!strcmp(when, "recorded"))
        g_gm_raw_id = id;
    else
        g_gm_raw_id = NULL;
    for (k = 0; k < (r->mips ? r->mips : 1u); k++) {
        l3d_sub u;
        uint64_t i, h = 1469598103934665603ull, th = 1469598103934665603ull, nz = 0, t7f = 0, t03 = 0, tot = 0, tz = 0;
        uint32_t tb;

        if (l3d_sub_make(r, k, 0, &u) != 0)
            continue;
        for (i = 0; i < u.data_max && i < 0x100000u; i++) {
            nz += base[u.data_off + i] != 0;
            h = (h ^ base[u.data_off + i]) * 1099511628211ull;
        }
        tb = u.s.compressed ? u.s.tag_bytes : 0u;
        for (i = 0; i < tb; i++) {
            const uint8_t t = base[u.tag_off + i];

            t7f += t == 0x7f; t03 += t == 3; tz += t == 0; tot += t != 0 && t != 0x7f && t != 3;
            th = (th ^ t) * 1099511628211ull;
        }
        LOG(d, "d3d11 genmips raw (%s): identity %u level %u %s: data %llu of %llu bytes non-zero (hash %016llx); tags %u: 0x7f %llu, 0x03 %llu, other %llu, zero %llu (hash %016llx)", when, (unsigned)id->id,
            (unsigned)k, u.s.compressed ? "compressed" : "plain", (unsigned long long)nz, (unsigned long long)(u.data_max < 0x100000u ? u.data_max : 0x100000u), (unsigned long long)h, (unsigned)tb,
            (unsigned long long)t7f, (unsigned long long)t03, (unsigned long long)tot, (unsigned long long)tz, (unsigned long long)th);
    }
    ident_cpu_end(d, id, 0);
}

/* the slice a (layer, z) pair of the CPU paths names in a codec allocation */
static uint32_t l3d_slice(const agx_d11_res *r, uint32_t layer, uint32_t z)
{
    return r->dim == AGX_D11_DIM_TEX3D ? z : layer + z;
}

/* the CPU-visible side of a copy: a MEMORY identity (its own layout), or a one-level STAGING texture of the old linear form (the same rows as agx_layout's LINEAR level 0).  0 = ok */
static int mem_side(const agx_d11_res *res, agx_layout *L)
{
    const agx_d11_ident *id = res->cur;

    if (!id || res->dim == AGX_D11_DIM_BUFFER)
        return -1;
    if (id->gpu_class == AGX_D11_GPU_MEMORY || id->tiled || id->uavtex || id->l3d) {   /* UAVFIX: a UAVTEX identity's LINEAR layout; LAYOUT3D: the GPU layout of the checks (the codec moves the texels) */
        *L = id->lay;
        return 0;
    }
    if (res->usage != AGX_D11_USAGE_STAGING || id->gpu_only || id->layout != AGX_LAYOUT_LINEAR || id->linrt || res->mips > 1u || res->array > 1u || res->dim == AGX_D11_DIM_TEX3D)
        return -1;
    return mem_layout(res, L);
}

/* COPYFMT: a plain linear sampled texture (DEFAULT / IMMUTABLE, SRV only, one level, one slice, rows at the identity's pitch) is a CPU side of a copy with a memory-only / GPU-tiled texture: its rows are the
 * authoritative texels (the front keeps an in-place twiddled copy derived from them), so reading them is exact; after a write the copy re-twiddles level 0 (agx_front_retwiddle_level0).  0 = ok */
static int mem_side_plain(const agx_d11_res *res, agx_layout *L)
{
    const agx_d11_ident *id = res->cur;

    if (mem_side(res, L) == 0)
        return 0;
    if (!id || (res->dim != AGX_D11_DIM_TEX2D && res->dim != AGX_D11_DIM_TEX1D) || id->gpu_class == AGX_D11_GPU_MEMORY || id->gpu_only || id->layout != AGX_LAYOUT_LINEAR ||
        id->linrt || id->zshape || id->l3d || id->tiled || res->usage == AGX_D11_USAGE_STAGING || (res->bind & (AGX_D11_BIND_RT | AGX_D11_BIND_DS | AGX_D11_BIND_UAV)) || res->mips > 1u ||
        res->samples > 1u || res->shared || res->opened || res->is_primary)
        return -1;
    if (mem_layout(res, L) != 0 || L->row_bytes[0] != id->pitch || L->size > id->size)
        return -1;
    if (res->array > 1u) {                                   /* a sampled array texture: the slices follow each other at the pitch * height stride (not agx_layout's 256-aligned layer stride) */
        L->layer_stride = (uint64_t)id->pitch * L->rows[0];
        L->size = L->layer_stride * L->layers;
        if (L->size > id->size)
            return -1;
    }
    return 0;
}

/* the block rectangle of a texel box inside one level: first block column / row, blocks per row, rows */
static void mem_blocks(const agx_fmt *f, uint32_t x0, uint32_t y0, uint32_t cw, uint32_t ch, uint32_t *bx, uint32_t *by, uint32_t *nbx, uint32_t *nby)
{
    *bx = x0 / f->bw;
    *by = y0 / f->bh;
    *nbx = (x0 + cw + f->bw - 1) / f->bw - *bx;
    *nby = (y0 + ch + f->bh - 1) / f->bh - *by;
}

static void mem_side_sync(agx_d11_dev *d, agx_d11_res *r);

/* write rows of `src` (row pitch rp, slice pitch sp) into the box of (sub) of a MEMORY identity.  0 = ok, else an HRESULT */
static int32_t mem_update(agx_d11_dev *d, agx_d11_res *res, uint32_t sub, const agx_d11_box *box, const void *src, uint32_t row_pitch, uint32_t depth_pitch)
{
    agx_d11_ident *cur = res->cur;
    const agx_layout *L = &cur->lay;
    const agx_fmt *f = agx_fmt_get(res->dxgi_format);
    uint32_t level, layer, lw, lh, ld, x0 = 0, y0 = 0, z0 = 0, cw, ch, cd, bx, by, nbx, nby, rowb, z;
    uint8_t *base;

    if (!f || mem_sub(res, L, sub, &level, &layer) != 0)
        return AGX_D11_E_INVALIDARG;
    lw = minify1(res->width, level);
    lh = res->dim == AGX_D11_DIM_TEX1D ? 1u : minify1(res->height, level);
    ld = res->dim == AGX_D11_DIM_TEX3D ? minify1(res->depth, level) : 1u;
    cw = lw; ch = lh; cd = ld;
    if (box) {
        if (box->left < 0 || box->top < 0 || box->front < 0 || box->right <= box->left || box->bottom <= box->top || box->back <= box->front)
            return AGX_D11_E_INVALIDARG;
        x0 = (uint32_t)box->left; y0 = (uint32_t)box->top; z0 = (uint32_t)box->front;
        cw = (uint32_t)(box->right - box->left); ch = (uint32_t)(box->bottom - box->top); cd = (uint32_t)(box->back - box->front);
        if (res->dim == AGX_D11_DIM_TEX1D) { y0 = 0; ch = 1; }
        if (x0 + cw > lw || y0 + ch > lh || z0 + cd > ld)
            return AGX_D11_E_INVALIDARG;
    }
    mem_blocks(f, x0, y0, cw, ch, &bx, &by, &nbx, &nby);
    rowb = nbx * f->bytes;
    if (rowb > L->row_bytes[level])
        return AGX_D11_E_INVALIDARG;
    if (row_pitch == 0)
        row_pitch = rowb;
    if (depth_pitch == 0)
        depth_pitch = row_pitch * nby;
    if (cur->tiled || cur->uavtex || cur->l3d)
        mem_side_sync(d, res);                               /* GG2C3: the GPU may still read the texture: the open list is flushed and its fence awaited before the CPU rewrites it (UAVFIX: a UAVTEX one too) */
    if (!(base = ident_cpu_begin(d, cur)))
        return AGX_D11_E_FAIL;
    for (z = 0; z < cd; z++) {
        const uint8_t *sp = (const uint8_t *)src + (uint64_t)z * depth_pitch;
        uint8_t *dp;
        uint32_t y;

        if (cur->l3d) {                                      /* LAYOUT3D: through the codec of the subresource */
            if (l3d_rect(res, base, level, l3d_slice(res, layer, z0 + z), (uint8_t *)(uintptr_t)sp, row_pitch, x0, y0, cw, ch, 1) != 0) {
                ident_cpu_end(d, cur, 1);
                return AGX_D11_E_FAIL;
            }
            continue;
        }
        if (cur->tiled) {                                    /* GG2C3: the CPU tiler writes the rectangle (texels of the level; layer + z is the layer of an array / cube, the slice of a 3-D texture) */
            agx_tile_store(L, level, layer + z0 + z, sp, row_pitch, x0, y0, cw, ch, base);
            continue;
        }
        dp = base + agx_layout_sub_off(L, level, layer, z0 + z) + (uint64_t)by * L->row_bytes[level] + (uint64_t)bx * f->bytes;

        for (y = 0; y < nby; y++)
            memcpy(dp + (uint64_t)y * L->row_bytes[level], sp + (uint64_t)y * row_pitch, rowb);
    }
    ident_cpu_end(d, cur, 1);
    return 0;
}

/* GENMIPS3D (AGX_GG_GENMIPS3D): GenerateMips of a memory-only (or codec) Texture3D of a 4 x 8-bit format by a CPU 2x2x2 box filter: levels first+1 .. last from `first`.  Plane `z` of a level is read / written through
 * g3_get / g3_put (linear rows, the CPU tiler, or the LAYOUT3D codec).  Per-channel rounding of the mean of up to 8 texels.  0 = done, -1 = refused (unsupported shape / format, nothing written for it) */
static int g3_get(agx_d11_res *res, uint8_t *base, uint32_t level, uint32_t z, uint8_t *buf, uint32_t w, uint32_t h)
{
    agx_d11_ident *cur = res->cur;
    uint32_t y;

    if (cur->l3d)
        return l3d_rect(res, base, level, l3d_slice(res, 0, z), buf, w * 4u, 0, 0, w, h, 0);
    if (cur->tiled) {
        agx_tile_load(&cur->lay, level, z, buf, w * 4u, 0, 0, w, h, base);
        return 0;
    }
    for (y = 0; y < h; y++)
        memcpy(buf + (uint64_t)y * w * 4u, base + agx_layout_sub_off(&cur->lay, level, 0, z) + (uint64_t)y * cur->lay.row_bytes[level], (size_t)w * 4u);
    return 0;
}

static int g3_put(agx_d11_res *res, uint8_t *base, uint32_t level, uint32_t z, const uint8_t *buf, uint32_t w, uint32_t h)
{
    agx_d11_ident *cur = res->cur;
    uint32_t y;

    if (cur->l3d)
        return l3d_rect(res, base, level, l3d_slice(res, 0, z), (uint8_t *)(uintptr_t)buf, w * 4u, 0, 0, w, h, 1);
    if (cur->tiled) {
        agx_tile_store(&cur->lay, level, z, buf, w * 4u, 0, 0, w, h, base);
        return 0;
    }
    for (y = 0; y < h; y++)
        memcpy(base + agx_layout_sub_off(&cur->lay, level, 0, z) + (uint64_t)y * cur->lay.row_bytes[level], buf + (uint64_t)y * w * 4u, (size_t)w * 4u);
    return 0;
}

int agx_d11_mem_genmips3d(agx_d11_dev *d, agx_d11_res *res, uint32_t first, uint32_t last)
{
    agx_d11_ident *cur = res ? res->cur : NULL;
    uint32_t nm, lv;
    uint8_t *base;
    int rc = 0;

    if (!d || !cur || res->dim != AGX_D11_DIM_TEX3D || res->samples > 1u)
        return -1;
    switch (res->dxgi_format) {                               /* R8G8B8A8 TYPELESS / UNORM / SRGB, B8G8R8A8 / B8G8R8X8 TYPELESS / UNORM / SRGB: 4 x u8, the mean is taken per byte */
    case 27: case 28: case 29: case 87: case 88: case 90: case 91: case 92: case 93:
        break;
    default:
        LOG(d, "d3d11 genmips3d: refused, format %u", (unsigned)res->dxgi_format);
        return -1;
    }
    nm = res->mips ? res->mips : 1u;
    if (last >= nm)
        last = nm - 1u;
    if (first >= last || last >= cur->lay.levels) {
        LOG(d, "d3d11 genmips3d: refused, levels %u..%u of %u (layout %u)", (unsigned)first, (unsigned)last, (unsigned)nm, (unsigned)cur->lay.levels);
        return -1;
    }
    if (cur->gpu_class != AGX_D11_GPU_MEMORY && !cur->l3d && !cur->tiled) {
        LOG(d, "d3d11 genmips3d: refused, the identity is not CPU memory");
        return -1;
    }
    mem_side_sync(d, res);
    if (!(base = ident_cpu_begin(d, cur)))
        return -1;
    for (lv = first + 1u; lv <= last && rc == 0; lv++) {
        const uint32_t sw = minify1(res->width, lv - 1u), sh = minify1(res->height, lv - 1u), sd = minify1(res->depth, lv - 1u);
        const uint32_t dw = minify1(res->width, lv), dh = minify1(res->height, lv), dd = minify1(res->depth, lv);
        uint8_t *a = (uint8_t *)malloc((size_t)sw * sh * 4u), *b = (uint8_t *)malloc((size_t)sw * sh * 4u), *o = (uint8_t *)malloc((size_t)dw * dh * 4u);
        uint32_t z, x, y, c;

        if (!a || !b || !o) {
            rc = -1;
        } else {
            for (z = 0; z < dd && rc == 0; z++) {
                const uint32_t z0 = z * 2u, z1 = (z0 + 1u < sd) ? z0 + 1u : z0;

                if (g3_get(res, base, lv - 1u, z0, a, sw, sh) != 0 || g3_get(res, base, lv - 1u, z1, b, sw, sh) != 0) {
                    rc = -1;
                    break;
                }
                for (y = 0; y < dh; y++)
                    for (x = 0; x < dw; x++) {
                        const uint32_t x0 = x * 2u, x1 = (x0 + 1u < sw) ? x0 + 1u : x0, y0 = y * 2u, y1 = (y0 + 1u < sh) ? y0 + 1u : y0;
                        const uint8_t *p[8] = { a + ((size_t)y0 * sw + x0) * 4u, a + ((size_t)y0 * sw + x1) * 4u, a + ((size_t)y1 * sw + x0) * 4u, a + ((size_t)y1 * sw + x1) * 4u,
                                                b + ((size_t)y0 * sw + x0) * 4u, b + ((size_t)y0 * sw + x1) * 4u, b + ((size_t)y1 * sw + x0) * 4u, b + ((size_t)y1 * sw + x1) * 4u };

                        for (c = 0; c < 4; c++) {
                            uint32_t sum = 0, k;

                            for (k = 0; k < 8; k++)
                                sum += p[k][c];
                            o[((size_t)y * dw + x) * 4u + c] = (uint8_t)((sum + 4u) / 8u);
                        }
                    }
                if (g3_put(res, base, lv, z, o, dw, dh) != 0)
                    rc = -1;
            }
        }
        free(a); free(b); free(o);
    }
    ident_cpu_end(d, cur, 1);
    return rc;
}

static int32_t map_mem(agx_d11_dev *d, agx_d11_res *res, uint32_t sub, uint32_t type, agx_d11_mapped *out)
{
    agx_d11_ident *id = res->cur;
    uint32_t level, layer;
    uint8_t *p;

    if ((id->use_list == d->open_list || id->busy_fence)) {   /* D24STG: a GPU depth readback may still be writing the staging rows (a CPU-only texture never has a use list / fence) */
        if (id->use_list == d->open_list && dctx(d))
            agx_d11_flush(dctx(d), AGX_D11_FR_MAP);
        wait_fence(d, id->busy_fence);
    }
    if (mem_sub(res, &id->lay, sub, &level, &layer) != 0) {
        agx_skip_note(AGX_SK_MAP_MEMONLY);
        LOG(d, "d3d11 res: Map of subresource %u of a memory-only texture (%u levels, %u layers) refused", (unsigned)sub, (unsigned)id->lay.levels, (unsigned)id->lay.layers);
        return AGX_D11_E_INVALIDARG;
    }
    if (!(p = ident_cpu_begin(d, id)))
        return AGX_D11_E_FAIL;
    res->map_ptr = p;
    out->data = p + agx_layout_sub_off(&id->lay, level, layer, 0);
    out->row_pitch = id->lay.row_bytes[level];
    out->depth_pitch = id->lay.row_bytes[level] * id->lay.rows[level];
    res->mapped = 1;
    res->map_type = type;
    res->map_sub = sub;
    return 0;
}

/* a CPU copy of one box between two CPU-visible sides.  The boxes are validated against both levels; 0 = copied, -1 = refused (the caller logs) */
static int mem_copy_box(agx_d11_dev *d, agx_d11_res *dst, uint32_t dsub, uint32_t dx, uint32_t dy, uint32_t dz, agx_d11_res *src, uint32_t ssub, const agx_d11_box *box, const char **why)
{
    agx_layout DL, SL;
    const agx_fmt *df = agx_fmt_get(dst->dxgi_format), *sf = agx_fmt_get(src->dxgi_format);
    uint32_t dlv, dly, slv, sly, slw, slh, sld, dlw, dlh, dld, x0 = 0, y0 = 0, z0 = 0, cw, ch, cd, bx, by, nbx, nby, dbx, dby, z, y;
    uint8_t *db, *sb;
    int same = dst->cur == src->cur;

    const int elem = df && sf && (df->cls == AGX_FMTC_COLOUR || df->cls == AGX_FMTC_BLOCK) && (sf->cls == AGX_FMTC_COLOUR || sf->cls == AGX_FMTC_BLOCK) && df->bytes == sf->bytes && sf->bw <= 4 && df->bw <= 4 && sf->bh <= 4 && df->bh <= 4;   /* COPYFMT: element copy (the runtime filtered the pair) */
    const int cross = elem && (df->bw != sf->bw || df->bh != sf->bh);      /* block <-> texel */
    uint32_t dcw, dch;

    if (!df || !sf || df->bytes != sf->bytes || ((df->bw != sf->bw || df->bh != sf->bh) && !cross)) { *why = "formats differ in element size / block size"; return -1; }
    if (df->family != sf->family && !elem) { *why = "formats of different families (a byte copy is not a D3D11 cast)"; return -1; }
    if (mem_side_plain(dst, &DL) != 0 || mem_side_plain(src, &SL) != 0) { *why = "a side has no CPU layout"; return -1; }
    if (mem_sub(dst, &DL, dsub, &dlv, &dly) != 0 || mem_sub(src, &SL, ssub, &slv, &sly) != 0) { *why = "subresource out of range"; return -1; }
    slw = minify1(src->width, slv); slh = src->dim == AGX_D11_DIM_TEX1D ? 1u : minify1(src->height, slv); sld = src->dim == AGX_D11_DIM_TEX3D ? minify1(src->depth, slv) : 1u;
    dlw = minify1(dst->width, dlv); dlh = dst->dim == AGX_D11_DIM_TEX1D ? 1u : minify1(dst->height, dlv); dld = dst->dim == AGX_D11_DIM_TEX3D ? minify1(dst->depth, dlv) : 1u;
    cw = slw; ch = slh; cd = sld;
    if (box) {
        if (box->left < 0 || box->top < 0 || box->front < 0 || box->right <= box->left || box->bottom <= box->top || box->back <= box->front) { *why = "empty / negative box"; return -1; }
        x0 = (uint32_t)box->left; y0 = (uint32_t)box->top; z0 = (uint32_t)box->front;
        cw = (uint32_t)(box->right - box->left); ch = (uint32_t)(box->bottom - box->top); cd = (uint32_t)(box->back - box->front);
        if (src->dim == AGX_D11_DIM_TEX1D) { y0 = 0; ch = 1; }
    }
    mem_blocks(sf, x0, y0, cw, ch, &bx, &by, &nbx, &nby);
    dcw = cross ? nbx * df->bw : cw;                         /* COPYFMT: the destination box in destination texels: as many elements as the source box has */
    dch = cross ? nby * df->bh : ch;
    if (cross && (x0 % sf->bw || y0 % sf->bh || dx % df->bw || dy % df->bh)) { *why = "a box / destination offset off the block grid"; return -1; }
    if (x0 + cw > slw || y0 + ch > slh || z0 + cd > sld || dz + cd > dld || (!cross && (dx + cw > dlw || dy + ch > dlh)) ||
        (cross && (dx + dcw > ((dlw + df->bw - 1) / df->bw) * df->bw || dy + dch > ((dlh + df->bh - 1) / df->bh) * df->bh))) { *why = "box outside a level"; return -1; }
    dbx = dx / df->bw;
    dby = dy / df->bh;
    if (nbx * sf->bytes > SL.row_bytes[slv] || (dbx + nbx) * df->bytes > DL.row_bytes[dlv]) { *why = "row wider than the layout"; return -1; }
    if (!(sb = ident_cpu_begin(d, src->cur)))
        { *why = "no CPU view of the source"; return -1; }
    if (same)
        db = sb;
    else if (!(db = ident_cpu_begin(d, dst->cur))) {
        ident_cpu_end(d, src->cur, 0);
        *why = "no CPU view of the destination";
        return -1;
    }
    if (SL.tiling == AGX_TILING_GPU || DL.tiling == AGX_TILING_GPU) {   /* GG2C3: a GPU-tiled side: through a linear rectangle (agx_tile_load / agx_tile_store; a linear side is its rows) */
        const uint32_t pitch = nbx * sf->bytes;
        uint8_t *tmp = (uint8_t *)malloc((size_t)pitch * nby);

        if (!tmp) {
            if (!same)
                ident_cpu_end(d, dst->cur, 0);
            ident_cpu_end(d, src->cur, 0);
            *why = "out of memory";
            return -1;
        }
        for (z = 0; z < cd; z++) {
            if (src->cur->l3d) {                             /* LAYOUT3D: a codec side */
                if (l3d_rect(src, sb, slv, l3d_slice(src, sly, z0 + z), tmp, pitch, x0, y0, cw, ch, 0) != 0) {
                    *why = "the codec side does not decode";
                    break;
                }
            } else if (SL.tiling == AGX_TILING_GPU)
                agx_tile_load(&SL, slv, sly + z0 + z, tmp, pitch, x0, y0, cw, ch, sb);
            else
                for (y = 0; y < nby; y++)
                    memcpy(tmp + (uint64_t)y * pitch, sb + agx_layout_sub_off(&SL, slv, sly, z0 + z) + (uint64_t)(by + y) * SL.row_bytes[slv] + (uint64_t)bx * sf->bytes, pitch);
            if (dst->cur->l3d) {
                if (l3d_rect(dst, db, dlv, l3d_slice(dst, dly, dz + z), tmp, pitch, dx, dy, dcw, dch, 1) != 0) {
                    *why = "the codec side does not encode";
                    break;
                }
            } else if (DL.tiling == AGX_TILING_GPU)
                agx_tile_store(&DL, dlv, dly + dz + z, tmp, pitch, dx, dy, dcw, dch, db);
            else
                for (y = 0; y < nby; y++)
                    memcpy(db + agx_layout_sub_off(&DL, dlv, dly, dz + z) + (uint64_t)(dby + y) * DL.row_bytes[dlv] + (uint64_t)dbx * df->bytes, tmp + (uint64_t)y * pitch, pitch);
        }
        free(tmp);
        if (!same)
            ident_cpu_end(d, dst->cur, 1);
        ident_cpu_end(d, src->cur, same);
        return z < cd ? -1 : 0;
    }
    for (z = 0; z < cd; z++)
        for (y = 0; y < nby; y++) {
            const uint8_t *sp = sb + agx_layout_sub_off(&SL, slv, sly, z0 + z) + (uint64_t)(by + y) * SL.row_bytes[slv] + (uint64_t)bx * sf->bytes;
            uint8_t *dp = db + agx_layout_sub_off(&DL, dlv, dly, dz + z) + (uint64_t)(dby + y) * DL.row_bytes[dlv] + (uint64_t)dbx * df->bytes;

            memmove(dp, sp, (size_t)nbx * sf->bytes);
        }
    if (!same)
        ident_cpu_end(d, dst->cur, 1);
    ident_cpu_end(d, src->cur, same);
    return 0;
}

static void mem_side_sync(agx_d11_dev *d, agx_d11_res *r)
{
    agx_d11_ident *id = r->cur;

    if (id->gpu_class == AGX_D11_GPU_MEMORY)
        return;                                              /* never used by the GPU */
    if (id->use_list == d->open_list && dctx(d))
        agx_d11_flush(dctx(d), AGX_D11_FR_MAP);
    wait_fence(d, id->busy_fence);                           /* a readback copy of the GPU may still be writing the staging rows */
}

/* D24STG (AGX_GG_D24STG): a GPU depth texture of a packed texel format (D24_UNORM_S8_UINT 45, D32_FLOAT_S8X24_UINT 20; D24S8 is stored as D32S8, KREJ2) copied to a one-subresource STAGING texture of the same
 * format.  That staging texture is memory-only (the front's colour table has no bytes for a depth format), so the copy was skipped as "the other side has no CPU form".  The decode already exists in the
 * front (DEPTHRB: depth plane + stencil plane -> unorm24 | stencil << 24, or float depth + stencil byte at +4) and writes through the linear rows of the staging identity (pitch = its layout row bytes);
 * the copy only has to take the regular path (agx_d11_copy) instead of the CPU one.  1 = take it */
static int d24stg_gpu_depth_readback(const agx_d11_res *dst, const agx_d11_res *src)
{
    const agx_d11_ident *di = dst->cur, *si = src->cur;

    /* DSCOPYSRV (vkd3d stencil.shader_test:30, UMD log "copy.memonly": dst fmt 22, src fmt 20): the same one-subresource copy into a default-usage typeless SRV texture of the stencil / depth plane
     * pair (X32_TYPELESS_G8X24_UINT 22 for D32_FLOAT_S8X24_UINT 20, X24_TYPELESS_G8_UINT 47 for D24_UNORM_S8_UINT 45): the texel layout (float depth / unorm24 + stencil at +4 / <<24) is the DEPTHRB decode */
    const int srvdst = ((src->dxgi_format == 20u && dst->dxgi_format == 22u) || (src->dxgi_format == 45u && dst->dxgi_format == 47u)) && dst->usage != AGX_D11_USAGE_STAGING;

    return (dst->usage == AGX_D11_USAGE_STAGING || srvdst) && dst->dim == AGX_D11_DIM_TEX2D && src->dim == AGX_D11_DIM_TEX2D && (src->dxgi_format == 45u || src->dxgi_format == 20u) &&
           (dst->dxgi_format == src->dxgi_format || srvdst) && dst->mips <= 1u && dst->array <= 1u && dst->samples <= 1u &&
           (di->gpu_class == AGX_D11_GPU_MEMORY || srvdst) && di->layout == AGX_LAYOUT_LINEAR && !di->gpu_only &&
           si->layout == AGX_LAYOUT_COMPRESSED && !si->gpu_only && si->gpu_class != AGX_D11_GPU_MEMORY && !agx_d11_res_cpuside(src);
}

/* D16COPY: a whole-texture copy between a compressed D16 depth plane (dxgi 55 / 53 with DS) and a CPU-side 2-byte texture (tiled / memory-only / plain rows) of the same extent.  1 = served */
static int is_d16_plane(const agx_d11_res *r)
{
    return r->cur && (r->dxgi_format == 55u || r->dxgi_format == 53u) && (r->bind & AGX_D11_BIND_DS) && r->cur->layout == AGX_LAYOUT_COMPRESSED && !r->cur->gpu_only && r->dim == AGX_D11_DIM_TEX2D &&
           r->mips <= 1u && r->array <= 1u && r->samples <= 1u && !r->cur->zshape && !r->cur->l3d;
}

static int d16_copy_whole(agx_d11_dev *d, agx_d11_res *dst, agx_d11_res *src)
{
    agx_d11_res *dep = is_d16_plane(src) ? src : (is_d16_plane(dst) ? dst : NULL), *oth;
    agx_layout L;
    uint8_t *tmp, *b;
    const uint32_t w = src->width, h = src->height, pitch = w * 2u;
    uint32_t y;
    int rc = 0;

    if (!dep || (is_d16_plane(src) && is_d16_plane(dst)) || dst->width != w || dst->height != h || dst->dim != AGX_D11_DIM_TEX2D || src->dim != AGX_D11_DIM_TEX2D)
        return 0;
    oth = dep == src ? dst : src;
    if (agx_fmt_get(oth->dxgi_format) == NULL || agx_fmt_get(oth->dxgi_format)->bytes != 2u || agx_fmt_get(oth->dxgi_format)->bw != 1u || mem_side_plain(oth, &L) != 0)
        return 0;
    if (!(tmp = (uint8_t *)calloc(1, (size_t)pitch * h)))
        return 0;
    mem_side_sync(d, src);
    if (dst != src)
        mem_side_sync(d, dst);
    if (dep == src) {                                        /* depth plane -> CPU rows -> the other side */
        if (agx_front_d16_rows(d->front, dep->cur->id, dep->cur->va, w, h, tmp, 0) != 0)
            rc = -1;
        else if (!(b = ident_cpu_begin(d, oth->cur)))
            rc = -1;
        else {
            if (L.tiling == AGX_TILING_GPU)
                agx_tile_store(&L, 0, 0, tmp, pitch, 0, 0, w, h, b);
            else
                for (y = 0; y < h; y++)
                    memcpy(b + agx_layout_sub_off(&L, 0, 0, 0) + (uint64_t)y * L.row_bytes[0], tmp + (uint64_t)y * pitch, pitch);
            ident_cpu_end(d, oth->cur, 1);
            if (mem_side(oth, &L) != 0 && oth->array <= 1u)
                (void)agx_front_retwiddle_level0(d->front, oth->cur->va, oth->width, oth->height, oth->dxgi_format, oth->mips);
        }
    } else {                                                 /* the other side -> CPU rows -> the depth plane */
        if (!(b = ident_cpu_begin(d, oth->cur)))
            rc = -1;
        else {
            if (L.tiling == AGX_TILING_GPU)
                agx_tile_load(&L, 0, 0, tmp, pitch, 0, 0, w, h, b);
            else
                for (y = 0; y < h; y++)
                    memcpy(tmp + (uint64_t)y * pitch, b + agx_layout_sub_off(&L, 0, 0, 0) + (uint64_t)y * L.row_bytes[0], pitch);
            ident_cpu_end(d, oth->cur, 0);
            if (agx_front_d16_rows(d->front, dep->cur->id, dep->cur->va, w, h, tmp, 1) != 0)
                rc = -1;
        }
    }
    free(tmp);
    LOG(d, "d3d11 copy: S3 D16 plane %s CPU rows (%ux%u): %s", dep == src ? "->" : "<-", (unsigned)w, (unsigned)h, rc ? "FAILED" : "done");
    return rc == 0 ? 1 : 0;
}

static int copy_mem_impl(agx_d11_dev *d, agx_d11_res *dst, uint32_t dsub, uint32_t dx, uint32_t dy, uint32_t dz, agx_d11_res *src, uint32_t ssub, const agx_d11_box *box, int whole);

/* NATIVE-PERF S0 (agxumd_ledger.h): a CPU copy of memory-only resources, counted only when this call did the copy (a GPU-side copy returns 0 here) */
int agx_d11_copy_mem(agx_d11_dev *d, agx_d11_res *dst, uint32_t dsub, uint32_t dx, uint32_t dy, uint32_t dz, agx_d11_res *src, uint32_t ssub, const agx_d11_box *box, int whole)
{
    const uint64_t t0 = AGX_UL_T0();
    const int r = copy_mem_impl(d, dst, dsub, dx, dy, dz, src, ssub, box, whole);

    if (r)
        AGX_UL_END(AGX_ULE_CPUCOPY, t0, 0);
    return r;
}

static int copy_mem_impl(agx_d11_dev *d, agx_d11_res *dst, uint32_t dsub, uint32_t dx, uint32_t dy, uint32_t dz, agx_d11_res *src, uint32_t ssub, const agx_d11_box *box, int whole)
{
    const char *why = "";
    static unsigned logged;
    uint32_t n, i;

    if (!d || !dst || !src || !dst->cur || !src->cur)
        return 0;
    if (!agx_d11_res_cpuside(dst) && !agx_d11_res_cpuside(src)) {
        agx_layout pd, ps;

        /* COPYFMT: a copy of a subresource other than mip 0 / slice 0 between two plain linear sampled textures (array slices) is a CPU copy of their rows */
        if (whole || (dsub == 0 && ssub == 0) || mem_side_plain(dst, &pd) != 0 || mem_side_plain(src, &ps) != 0)
            return 0;
    }
    if (whole && d16_copy_whole(d, dst, src))
        return 1;
    if (dst->dim == AGX_D11_DIM_BUFFER || src->dim == AGX_D11_DIM_BUFFER) {
        why = "a buffer and a memory-only texture";
        goto skip;
    }
    {
        agx_layout dl, sl;

        if (mem_side_plain(dst, &dl) != 0 || mem_side_plain(src, &sl) != 0) {
            if (d24stg_gpu_depth_readback(dst, src))
                return 0;                                    /* D24STG: the regular copy path decodes the depth planes into the staging texel (front run_readback, DEPTHRB) */
            if (!agx_d11_res_memonly(dst) && !agx_d11_res_tiled(dst) && !agx_d11_res_memonly(src) && !agx_d11_res_tiled(src))
                return 0;                                    /* UAVFIX: only a UAVTEX side is CPU-side and the other has no CPU form: the caller's regular path (a linear texture copy), as before the fix */
            why = "the other side has no CPU form (GPU-only or GPU-laid-out texture; phase 2 adds the GPU path)";
            goto skip;
        }
        n = whole ? (dl.levels * dl.layers < sl.levels * sl.layers ? dl.levels * dl.layers : sl.levels * sl.layers) : 1u;
        if (src->dim == AGX_D11_DIM_TEX3D && whole)
            n = dl.levels < sl.levels ? dl.levels : sl.levels;
    }
    mem_side_sync(d, src);
    if (dst != src)
        mem_side_sync(d, dst);
    agx_d11_rtview_raw_log(d, src, "after");
    for (i = 0; i < n; i++)
        if (mem_copy_box(d, dst, whole ? i : dsub, whole ? 0 : dx, whole ? 0 : dy, whole ? 0 : dz, src, whole ? i : ssub, whole ? NULL : box, &why) != 0)
            goto skip;
    {                                                    /* COPYFMT: a write into a plain linear sampled texture: its in-place twiddled copy is derived from the rows */
        agx_layout own;

        if (mem_side(dst, &own) != 0 && dst->array <= 1u && dst->dim == AGX_D11_DIM_TEX2D)
            (void)agx_front_retwiddle_level0(d->front, dst->cur->va, dst->width, dst->height, dst->dxgi_format, dst->mips);
    }
    return 1;
skip:
    agx_skip_note_why(AGX_SK_COPY_MEMONLY, why);
    if (logged++ < 32)
        LOG(d, "d3d11 copy: a copy with a memory-only texture (dst fmt %u dim %u, src fmt %u dim %u, subresource %u -> %u) is skipped: %s", (unsigned)dst->dxgi_format, (unsigned)dst->dim,
            (unsigned)src->dxgi_format, (unsigned)src->dim, (unsigned)ssub, (unsigned)dsub, why);
    return 1;
}

int agx_d11_mem_fill(agx_d11_dev *d, agx_d11_res *res, uint32_t level, uint32_t layer, uint32_t z, const uint8_t *pat, uint32_t elem, const agx_rect *rects, uint32_t nrects)
{
    agx_d11_ident *id = res ? res->cur : NULL;
    const agx_fmt *f = agx_fmt_get(res ? res->dxgi_format : 0);
    uint32_t lw, lh, i, n = nrects ? nrects : 1u;
    uint8_t *base;

    if (!id || (id->gpu_class != AGX_D11_GPU_MEMORY && !id->uavtex && !id->l3d) || !f || f->bw != 1 || f->bh != 1 || elem != f->bytes || level >= id->lay.levels || layer >= id->lay.layers)
        return -1;
    if (id->uavtex || id->l3d)
        mem_side_sync(d, res);                               /* UAVFIX: a UAVTEX identity may be in use by the open list (a dispatch's stores): flushed and awaited before the CPU fill */
    lw = minify1(res->width, level);
    lh = res->dim == AGX_D11_DIM_TEX1D ? 1u : minify1(res->height, level);
    if (!(base = ident_cpu_begin(d, id)))
        return -1;
    for (i = 0; i < n; i++) {
        int32_t l = 0, t = 0, r = (int32_t)lw, b = (int32_t)lh, y;
        uint8_t *row;

        if (nrects) {
            l = rects[i].left < 0 ? 0 : rects[i].left; t = rects[i].top < 0 ? 0 : rects[i].top;
            r = rects[i].right > (int32_t)lw ? (int32_t)lw : rects[i].right; b = rects[i].bottom > (int32_t)lh ? (int32_t)lh : rects[i].bottom;
        }
        if (id->l3d && l < r && t < b) {                     /* LAYOUT3D: the filled rectangle goes through the codec of the subresource */
            const uint32_t pitch = (uint32_t)(r - l) * elem;
            uint8_t *tmp = (uint8_t *)malloc((size_t)pitch * (uint32_t)(b - t));
            int rc;

            if (!tmp) {
                ident_cpu_end(d, id, 0);
                return -1;
            }
            agx_fill_pattern(tmp, (uint64_t)pitch * (uint32_t)(b - t), pat, elem);
            rc = l3d_rect(res, base, level, l3d_slice(res, layer, z), tmp, pitch, (uint32_t)l, (uint32_t)t, (uint32_t)(r - l), (uint32_t)(b - t), 1);
            free(tmp);
            if (rc != 0) {
                ident_cpu_end(d, id, 1);
                return -1;
            }
            continue;
        }
        if (id->l3d)
            continue;
        /* CPUBURN.md: the first row of the rectangle by doubling copies, the other rows copied from it (the old code: a memcpy per texel and a layout lookup per row; same bytes) */
        if (l < r && t < b) {
            uint8_t *first = base + agx_layout_sub_off(&id->lay, level, layer, z) + (uint64_t)t * id->lay.row_bytes[level] + (uint64_t)l * elem;
            const uint64_t span = (uint64_t)(r - l) * elem;

            agx_fill_pattern(first, span, pat, elem);
            for (y = t + 1; y < b; y++) {
                row = base + agx_layout_sub_off(&id->lay, level, layer, z) + (uint64_t)y * id->lay.row_bytes[level] + (uint64_t)l * elem;
                memcpy(row, first, span);
            }
        }
    }
    ident_cpu_end(d, id, 1);
    return 0;
}

/* ------------------------------------------------------------------------------------------------ */
/* Map / Unmap */

int agx_d11_is_staging_busy(agx_d11_dev *d, agx_d11_res *res)
{
    return res && res->cur && (res->cur->use_list == d->open_list || !agx_d11_fence_done(d, res->cur->busy_fence));
}

static int32_t map_impl(agx_d11_dev *d, agx_d11_res *res, uint32_t sub, uint32_t type, uint32_t flags, agx_d11_mapped *out);

/* NATIVE-PERF S0: Map for read is a readback (the time includes the flush and the fence wait it forces), the others are Map for write */
int32_t agx_d11_map(agx_d11_dev *d, agx_d11_res *res, uint32_t sub, uint32_t type, uint32_t flags, agx_d11_mapped *out)
{
    const uint64_t t0 = AGX_UL_T0();
    const int32_t r = map_impl(d, res, sub, type, flags, out);

    if (r == 0)
        AGX_UL_END(type == AGX_D11_MAP_READ || type == AGX_D11_MAP_READWRITE ? AGX_ULE_MAPRD : AGX_ULE_MAPWR, t0, 0);
    return r;
}

static int32_t map_impl(agx_d11_dev *d, agx_d11_res *res, uint32_t sub, uint32_t type, uint32_t flags, agx_d11_mapped *out)
{
    agx_d11_ident *id;
    uint8_t *p;

    if (res && res->magic == AGX_D11_MAGIC_RES && res->planar && out && sub == 0) {      /* NV12PLANES */
        memset(out, 0, sizeof *out);
        return agx_d11_nv12_map(d, res, type, out);
    }
    if (!res || res->magic != AGX_D11_MAGIC_RES || !out || res->mapped || !res->cur)
        return AGX_D11_E_INVALIDARG;
    memset(out, 0, sizeof *out);
    res->cur->gpu_touched = 1;                         /* LOADZERO: a map may write */
    /* KREJ: a DEFAULT buffer created with CPU access flags. The D3D11.2 runtime creates SRV / UAV buffers of that form even with MapOnDefaultBuffers 0 (Wine test_resource_access tests 3 / 7)
     * and then calls Map on them; the runtime has already checked the map type against the flags. Our buffers are CPU-visible allocations, so it is the STAGING path below
     * (flush, fence wait, the pointer of the current identity). A refusal here was a device error and removed the device */
    const int default_cpu_buffer = res->usage == AGX_D11_USAGE_DEFAULT && res->dim == AGX_D11_DIM_BUFFER && res->cpu_access != 0;

    if (res->usage != AGX_D11_USAGE_DYNAMIC && res->usage != AGX_D11_USAGE_STAGING && !default_cpu_buffer) {
        LOG(d, "d3d11 res: Map of a DEFAULT / IMMUTABLE resource without CPU access refused");
        return AGX_D11_E_INVALIDARG;
    }
    if (res->shared || res->opened || res->is_primary) {
        LOG(d, "d3d11 res: Map of a shared / opened / primary resource refused");
        return AGX_D11_E_INVALIDARG;
    }
    if (res->dim != AGX_D11_DIM_BUFFER && res->cur->gpu_class == AGX_D11_GPU_MEMORY)   /* GG1: a pointer into the memory-only layout, any map type, no staging area */
        return map_mem(d, res, sub, type, out);
    if (res->usage == AGX_D11_USAGE_DYNAMIC) {
        if (type != AGX_D11_MAP_WRITE_DISCARD && type != AGX_D11_MAP_WRITE_NOOVERWRITE && type != AGX_D11_MAP_WRITE) {
            LOG(d, "d3d11 res: Map type %u of a DYNAMIC resource refused", (unsigned)type);
            return AGX_D11_E_INVALIDARG;
        }
        if (res->dim == AGX_D11_DIM_BUFFER) {
            if (sub != 0)
                return AGX_D11_E_INVALIDARG;
            if (type == AGX_D11_MAP_WRITE_DISCARD && !agx_d11_ident_idle(d, res->cur) && do_rename(d, res) != 0)
                return AGX_D11_E_OUTOFMEMORY;
            id = res->cur;
            if (!(p = ident_cpu_begin(d, id)))
                return AGX_D11_E_FAIL;
            res->map_ptr = p;
            out->data = p;
            out->row_pitch = out->depth_pitch = res->width;
        } else {
            uint32_t bpp, rowp;
            uint64_t bytes;
            const agx_gen1_texfmt *btf;
            agx_d11_ident *stage = NULL;

            /* MISC170: `btf` is any sampled format (BGRA8 / RGBA8 too), so `|| btf` refused every colour DYNAMIC texture (169: 26 refusals of XAML's 120x30 RGBA8, each a device error);
             * only a block format (no row form of the staging area) is refused */
            if (type != AGX_D11_MAP_WRITE_DISCARD || sub != 0 || !tex_geometry(res, &bpp, &btf) || (btf && btf->bw > 1)) {
                LOG(d, "d3d11 res: Map type %u subresource %u of a DYNAMIC texture (fmt %u) refused: WRITE_DISCARD of subresource 0 of a colour format only", (unsigned)type, (unsigned)sub,
                    (unsigned)res->dxgi_format);
                return AGX_D11_E_INVALIDARG;
            }
            rowp = (uint32_t)ALIGN_UP((uint64_t)res->width * bpp, 16);
            bytes = (uint64_t)rowp * (res->dim == AGX_D11_DIM_TEX1D ? 1u : res->height);
            if (stage_get(d, bytes, &stage) != 0)
                return AGX_D11_E_OUTOFMEMORY;
            if (!(p = ident_cpu_begin(d, stage))) {
                agx_d11_dev_retire(d, stage);
                return AGX_D11_E_FAIL;
            }
            res->map_stage = stage;
            res->map_ptr = p;
            out->data = p;
            out->row_pitch = rowp;
            out->depth_pitch = (uint32_t)bytes;
        }
    } else {                                                 /* STAGING (N1.6), and a DEFAULT buffer with CPU access (KREJ) */
        id = res->cur;
        if (id->use_list == d->open_list && dctx(d))
            agx_d11_flush(dctx(d), AGX_D11_FR_MAP);
        if (!agx_d11_fence_done(d, id->busy_fence)) {
            if (flags & AGX_D11_MAP_FLAG_DONOTWAIT)
                return AGX_D11_ERR_WASSTILLDRAWING;          /* after the flush, so a spinning caller makes progress */
            wait_fence(d, id->busy_fence);
        }
        if (type == AGX_D11_MAP_READ || type == AGX_D11_MAP_READWRITE)
            (void)agx_kmt_defer_settle(d->k, id->va, id->size);
        if (!(p = ident_cpu_begin(d, id)))
            return AGX_D11_E_FAIL;
        res->map_ptr = p;
        out->data = p;
        if (res->dim == AGX_D11_DIM_BUFFER) {
            out->row_pitch = out->depth_pitch = res->width;
        } else {
            out->row_pitch = id->pitch;
            out->depth_pitch = id->pitch * id->height;
        }
        if (sub != 0) {                                      /* only level 0 / slice 0 is laid out (the sizes rule has no staging chain) */
            ident_cpu_end(d, id, 0);
            LOG(d, "d3d11 res: Map of subresource %u of a STAGING resource refused", (unsigned)sub);
            res->map_ptr = NULL;
            memset(out, 0, sizeof *out);
            return AGX_D11_E_INVALIDARG;
        }
    }
    res->mapped = 1;
    res->map_type = type;
    res->map_sub = sub;
    return 0;
}

int32_t agx_d11_unmap(agx_d11_dev *d, agx_d11_res *res, uint32_t sub)
{
    (void)sub;
    if (!res || res->magic != AGX_D11_MAGIC_RES || !res->mapped)
        return AGX_D11_E_INVALIDARG;
    res->mapped = 0;
    res->map_ptr = NULL;
    if (res->planar)                                       /* NV12PLANES: the flat block of a STAGING parent is plain CPU memory */
        return 0;
    if (res->dim != AGX_D11_DIM_BUFFER && res->cur->gpu_class == AGX_D11_GPU_MEMORY) {
        ident_cpu_end(d, res->cur, res->map_type != AGX_D11_MAP_READ);
        return 0;
    }
    if (res->usage == AGX_D11_USAGE_STAGING) {
        ident_cpu_end(d, res->cur, res->map_type != AGX_D11_MAP_READ);
        return 0;
    }
    if (res->dim == AGX_D11_DIM_BUFFER) {
        ident_cpu_end(d, res->cur, 1);
        return 0;
    }
    {   /* a DYNAMIC texture: the staging area becomes the texture's content */
        agx_d11_ident *stage = res->map_stage;
        agx_copy_texture c;
        uint32_t bpp = 0, rowp, h = res->dim == AGX_D11_DIM_TEX1D ? 1u : res->height;
        const agx_gen1_texfmt *btf;

        res->map_stage = NULL;
        ident_cpu_end(d, stage, 1);
        (void)tex_geometry(res, &bpp, &btf);
        rowp = (uint32_t)ALIGN_UP((uint64_t)res->width * bpp, 16);
        if (!agx_d11_ident_idle(d, res->cur) && do_rename(d, res) != 0) {
            agx_d11_dev_retire(d, stage);
            return AGX_D11_E_OUTOFMEMORY;
        }
        fill_copy_tex(&c, res, res->cur, stage, 0, 0, 0, res->width, h, rowp);
        if (agx_front_upload_now(d->front, &c) != 0 && record_upload(d, res, res->cur, stage, &c) != 0) {
            agx_d11_dev_retire(d, stage);
            return AGX_D11_E_FAIL;
        }
        agx_d11_dev_retire(d, stage);
    }
    return 0;
}

/* ------------------------------------------------------------------------------------------------ */
/* UpdateSubresourceUP (N1.6 paths A / B / C) */

static int32_t update_impl(agx_d11_dev *d, agx_d11_res *res, uint32_t sub, const agx_d11_box *box, const void *src, uint32_t row_pitch, uint32_t depth_pitch, uint32_t copy_flags);

/* NATIVE-PERF S0: UpdateSubresource (the CPU write into the resource's memory) */
int32_t agx_d11_update(agx_d11_dev *d, agx_d11_res *res, uint32_t sub, const agx_d11_box *box, const void *src, uint32_t row_pitch, uint32_t depth_pitch, uint32_t copy_flags)
{
    const uint64_t t0 = AGX_UL_T0();
    const int32_t r = update_impl(d, res, sub, box, src, row_pitch, depth_pitch, copy_flags);

    if (r == 0)
        AGX_UL_END(AGX_ULE_UPDATE, t0, 0);
    return r;
}

static int32_t update_impl(agx_d11_dev *d, agx_d11_res *res, uint32_t sub, const agx_d11_box *box, const void *src, uint32_t row_pitch, uint32_t depth_pitch, uint32_t copy_flags)
{
    agx_d11_ident *cur;
    uint8_t *p;
    const int cpu_ok = res && res->cur && !res->cur->gpu_only;

    if (res && res->magic == AGX_D11_MAGIC_RES && res->planar == 3) {                        /* AVDDEC: only the decoder writes a decoder array */
        LOG(d, "d3d11 res: UpdateSubresource of a decoder array: ignored");
        return 0;
    }
    if (res && res->magic == AGX_D11_MAGIC_RES && res->planar == 1 && src && sub == 0)       /* NV12PLANES: the box on the luma plane and the chroma plane */
        return agx_d11_nv12_update(d, res, box, src, row_pitch);
    if (!res || res->magic != AGX_D11_MAGIC_RES || !res->cur || !src)
        return AGX_D11_E_INVALIDARG;
    res->cur->gpu_touched = 1;                         /* LOADZERO: a CPU write */
    /* KREJ: D3D11 UpdateSubresource: "an empty box results in a no-op" (left >= right, top >= bottom or front >= back). Wine test_update_subresource passes (4,4,0)-(3,1,1) and a box with
     * back 0; refusing them was a device error (0x80070057) that removed the device */
    if (box && (box->right <= box->left || box->bottom <= box->top || box->back <= box->front))
        return 0;
    cur = res->cur;
    if (res->dim != AGX_D11_DIM_BUFFER && (cur->gpu_class == AGX_D11_GPU_MEMORY || cur->tiled || cur->uavtex || cur->l3d))      /* LAYOUT3D: a codec allocation too.  GG1: no GPU path, never in a list: the rows are written in place (UAVFIX: UAVTEX, after a sync) */
        return mem_update(d, res, sub, box, src, row_pitch, depth_pitch);
    if (res->dim == AGX_D11_DIM_BUFFER) {
        const uint64_t left = box ? (uint64_t)(uint32_t)box->left : 0, right = box ? (uint64_t)(uint32_t)box->right : res->width, n = right - left;

        if (sub != 0 || right > res->width || right <= left || (box && box->left < 0))
            return AGX_D11_E_INVALIDARG;
        /* A. write now */
        if (cpu_ok && (agx_d11_ident_idle(d, cur) || (copy_flags & AGX_D11_COPY_NO_OVERWRITE))) {
            if ((p = ident_cpu_begin(d, cur))) {
                memcpy(p + left, src, (size_t)n);
                ident_cpu_end(d, cur, 1);
                return 0;
            }
        }
        /* B. rename and write (D2D / DWM constant buffers: no pass split) */
        if (cpu_ok && !res->shared && !res->opened && !res->is_primary &&
            (cur->use_list != d->open_list || (cur->use_bits & (AGX_D11_U_GW | AGX_D11_U_PRE | AGX_D11_U_POST_R | AGX_D11_U_POST_W)) == 0) && agx_d11_fence_done(d, cur->wfence)) {
            agx_d11_ident *nw = NULL;
            int to_ring = 0;

            if (rename_ident(d, res, &nw, &to_ring, 0) == 0) {
                uint8_t *pn = ident_cpu_begin(d, nw);
                uint8_t *po = (n == res->width || (copy_flags & AGX_D11_COPY_DISCARD)) ? NULL : ident_cpu_begin(d, cur);

                if (pn && (po || n == res->width || (copy_flags & AGX_D11_COPY_DISCARD))) {
                    if (po) {
                        memcpy(pn, po, res->width);          /* copy forward: the open list only READS the old identity */
                        ident_cpu_end(d, cur, 0);
                    }
                    memcpy(pn + left, src, (size_t)n);
                    ident_cpu_end(d, nw, 1);
                    res->cur = nw;
                    park_old(d, res, cur, to_ring);
                    res_changed(d, res);
                    return 0;
                }
                /* a view failed: undo, fall through to C (the new identity is returned to the ring / retired) */
                if (pn)
                    ident_cpu_end(d, nw, 0);
                if (po)
                    ident_cpu_end(d, cur, 0);
                park_old(d, res, nw, to_ring);
            }
        }
        /* C. a recorded copy */
        {
            agx_d11_ident *stage = NULL;

            if (stage_get(d, n, &stage) != 0)
                return AGX_D11_E_OUTOFMEMORY;
            if (!(p = ident_cpu_begin(d, stage))) {
                agx_d11_dev_retire(d, stage);                   /* the temporary staging area must not leak */
                return AGX_D11_E_OUTOFMEMORY;
            }
            memcpy(p, src, (size_t)n);
            ident_cpu_end(d, stage, 1);
            if (record_buffer_copy(d, cur, left, stage, n) != 0) {
                agx_d11_dev_retire(d, stage);
                return AGX_D11_E_FAIL;
            }
            agx_d11_dev_retire(d, stage);
            return 0;
        }
    }
    if (cur->rtview) {
        /* RTVFIX3: an rtview allocation of a format without a CPU codec (no l3d).  The texture branch below writes a one-level LINEAR / compressed form that is not the packed layout, and its
         * E_INVALIDARG for an array removed the device (P191: render_target_views 4-slice array, generate_mips 4 x 6 chain).  UpdateSubresource has no error to report: skipped */
        static unsigned logged;

        agx_skip_note(AGX_SK_UPDATE_RTVIEW);
        if (logged++ < 32)
            LOG(d, "d3d11 update: subresource %u of a render-target allocation of its own (format %u, AGX_GG_RTVIEW) is not written: the CPU codec has no form for the format", (unsigned)sub, (unsigned)res->dxgi_format);
        return 0;
    }
    {   /* a texture */
        uint32_t bpp, mips = res->mips ? res->mips : 1u, h0 = res->dim == AGX_D11_DIM_TEX1D ? 1u : res->height;
        const agx_gen1_texfmt *btf;
        uint32_t lw, lh, x0, y0, cw, ch, rowb, rows, spitch;
        uint64_t bytes;
        agx_d11_ident *stage = NULL;
        agx_copy_texture c;

        uint32_t layer = 0;

        if (!tex_geometry(res, &bpp, &btf) || sub >= (res->array > 1 ? res->array * mips : mips) || res->dim == AGX_D11_DIM_TEX3D)
            return AGX_D11_E_INVALIDARG;
        /* REMOVAL2: D3D11 subresource = mip + slice * mips; a cube is the 6 slices of a 2-D array.  The sampled array texture of the sizes rule is a one-level stack of linear slices
         * (pitch * height apart); an array with a mip chain is memory-only and took mem_update above.  Wine test_cube_maps updates the faces of an R32_FLOAT cube */
        if (res->array > 1) {
            if (mips != 1 || cur->layout != AGX_LAYOUT_LINEAR)
                return AGX_D11_E_INVALIDARG;
            layer = sub;
            sub = 0;
        }
        lw = res->width >> sub ? res->width >> sub : 1u;
        lh = h0 >> sub ? h0 >> sub : 1u;
        x0 = box ? (uint32_t)box->left : 0; y0 = box ? (uint32_t)box->top : 0;
        cw = box ? (uint32_t)(box->right - box->left) : lw;
        ch = box ? (uint32_t)(box->bottom - box->top) : lh;
        if (box && (box->left < 0 || box->top < 0 || box->right <= box->left || box->bottom <= box->top || box->front != 0 || box->back > 1 || x0 + cw > lw || y0 + ch > lh))
            return AGX_D11_E_INVALIDARG;
        rowb = btf ? agx_gen1_tex_row_bytes(btf, cw) : cw * bpp;
        rows = btf ? agx_gen1_tex_rows(btf, ch) : ch;
        spitch = (uint32_t)ALIGN_UP(rowb, 16);
        bytes = (uint64_t)spitch * rows;
        /* REMOVAL2: no check of the source row pitch.  D3D11 reads the rows `row_pitch` apart, a pitch of 0 repeats row 0 (Wine test_copy_subresource_region: UpdateSubresource1 of a 4x4 texture with pitch 0
         * expects every texel = the first row); refusing it was a device error.  The reads stay inside the span rows * row_pitch + rowb, never past the caller's data */
        if (cpu_ok && cur->layout == AGX_LAYOUT_COMPRESSED && !cur->nocomp && cur->busy_fence && !cur->rtview && !cur->msaa && !cur->zshape && !cur->linrt && !cur->l3d &&
            !res->is_primary && !res->shared && res->dim == AGX_D11_DIM_TEX2D && mips == 1u && res->array <= 1u && res->samples <= 1u) {
            /* UPLOADPLAIN: the GPU has used this target: its tag cache would not see the CPU's raw tags (agx_front_make_plain).  Idle first: the open list may hold passes recorded with the compressed form */
            if (cur->use_list == d->open_list && dctx(d))
                agx_d11_flush(dctx(d), AGX_D11_FR_MAP);
            wait_fence(d, cur->busy_fence);
            if (agx_d11_ident_idle(d, cur) && agx_front_make_plain(d->front, cur->va, cur->id, res->width, res->height, res->dxgi_format) == 0)
                cur->nocomp = 1;
        }
        if (stage_get(d, bytes, &stage) != 0)
            return AGX_D11_E_OUTOFMEMORY;
        if (!(p = ident_cpu_begin(d, stage))) {
            agx_d11_dev_retire(d, stage);                       /* the temporary staging area must not leak */
            return AGX_D11_E_OUTOFMEMORY;
        }
        for (uint32_t y = 0; y < rows; y++)
            memcpy(p + (uint64_t)y * spitch, (const uint8_t *)src + (uint64_t)y * row_pitch, rowb);
        ident_cpu_end(d, stage, 1);
        fill_copy_tex(&c, res, cur, stage, sub, x0, y0, cw, ch, spitch);
        /* G4B (TEXFIX.md open 1, AGX_GG_RTVIEW): the slices of a one-level linear array are rows at slice x height x pitch, no twiddled copy (slice 0 included) */
        if (res->array > 1)
            c.dst_layers = res->array;
        if (layer) {
            c.dst_va = cur->va + (uint64_t)layer * cur->pitch * h0;      /* slice `layer` of the stack */
            c.has_box = 1;                                       /* the scene reads a copy without a box as level 0 of the texture (slice 0): this one is a rectangle of another slice, read from the allocation */
            c.box[0] = 0; c.box[1] = 0; c.box[2] = 0; c.box[3] = (int32_t)cw; c.box[4] = (int32_t)ch; c.box[5] = 1;
        }
        /* A. write now: the destination is idle (or the caller promises no overwrite of what the list uses) */
        if (cpu_ok && (agx_d11_ident_idle(d, cur) || (copy_flags & AGX_D11_COPY_NO_OVERWRITE)) && agx_front_upload_now(d->front, &c) == 0) {
            agx_d11_dev_retire(d, stage);
            return 0;
        }
        /* C. record the upload through the tracker */
        if (record_upload(d, res, cur, stage, &c) != 0) {
            agx_d11_dev_retire(d, stage);
            return AGX_D11_E_FAIL;
        }
        agx_d11_dev_retire(d, stage);
        return 0;
    }
}

/* ------------------------------------------------------------------------------------------------ */
/* RotateResourceIdentities (N1.7).  The DXGI entry itself is T4's (agxumd_d11dxgi.c); the portable body lives here because the identity pointers are this file's. */
int32_t agx_d11_rotate_idents(agx_d11_dev *d, agx_d11_res *const *r, uint32_t n)
{
    static unsigned logged;
    agx_d11_ident *t;
    uint32_t i;

    if (!r || n < 2)
        return AGX_D11_E_INVALIDARG;
    for (i = 0; i < n; i++) {
        if (!r[i] || r[i]->magic != AGX_D11_MAGIC_RES || !r[i]->cur || r[i]->mapped)
            return AGX_D11_E_INVALIDARG;
        if (r[i]->dim != r[0]->dim || r[i]->dxgi_format != r[0]->dxgi_format || r[i]->width != r[0]->width || r[i]->height != r[0]->height || r[i]->mips != r[0]->mips || r[i]->array != r[0]->array) {
            LOG(d, "d3d11 Rotate: resource %u differs from resource 0 in description (dim/format/extent/mips/array): refused", (unsigned)i);
            return AGX_D11_E_INVALIDARG;
        }
    }
    t = r[0]->cur;                                           /* no flush: recorded ops captured VAs, use tracking moves with the memory */
    for (i = 0; i + 1 < n; i++)
        r[i]->cur = r[i + 1]->cur;
    r[n - 1]->cur = t;
    for (i = 0; i < n; i++) {
        r[i]->rotated = 1;
        res_changed(d, r[i]);
    }
    if (logged < 32 || (logged % 64) == 0) {
        LOG(d, "d3d11 Rotate #%u: n %u: res[0] ident %u (was %u)", logged, (unsigned)n, (unsigned)r[0]->cur->id, (unsigned)t->id);
    }
    logged++;
    return 0;
}

/* bytes of one element of a buffer view by DXGI format (the uncompressed families; the front's table lacks the UINT / SINT / TYPELESS members); 0 = unknown */
static uint32_t buf_view_format_bytes(uint32_t f)
{
    uint32_t fb = agx_front_format_bytes(f);

    if (fb)
        return fb;
    if (f >= 1 && f <= 4) return 16;
    if (f >= 5 && f <= 8) return 12;
    if ((f >= 9 && f <= 14) || (f >= 15 && f <= 18) || (f >= 19 && f <= 22)) return 8;
    if ((f >= 23 && f <= 47) || f == 67 || f == 68 || f == 69 || f == 87 || f == 88 || f == 89 || (f >= 90 && f <= 93)) return 4;
    if ((f >= 48 && f <= 59) || f == 85 || f == 86 || f == 115) return 2;
    if (f >= 60 && f <= 65) return 1;
    return 0;
}

uint32_t agx_d11_buf_elem_bytes(const agx_d11_res *r, uint32_t dxgi_format, int raw)
{
    uint32_t fb;

    if (raw)
        return 4u;
    if (dxgi_format) {
        fb = buf_view_format_bytes(dxgi_format);
        return fb ? fb : 4u;
    }
    return r && r->byte_stride ? r->byte_stride : 4u;          /* structured */
}
