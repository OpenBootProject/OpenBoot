// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_d3d11.c - see agxumd_d3d11.h */
#include <string.h>
#include <time.h>
#include "agxumd_d3d11.h"
#include "agxumd_gg.h"
#include "agxumd_gen1.h"
#include "agxumd_front.h"
#include "agxumd_video.h"
#include "agxumd_msaa.h"
#include "agxumd_rtc.h"
#include "agxumd_fmt.h"
#include "agxumd_fmt_hw.h"

/* FMTALL: a render row (agx_gen1_rt_format) is a real target only when the front can size and decode it (agx_front_format_bytes): a row without a codec (R32G32_*, R11G11B10_FLOAT) made memory-only
 * resources whose draws were skipped.  Bit clear: the row alone, as before */
int agx_rt_format_real(uint32_t dxgi)
{
    if (agx_gen1_rt_format(dxgi) == NULL)
        return 0;
    return agx_front_format_bytes(dxgi) != 0;
}

/* FMTALL: a colour format that the texture path serves from the Apple-derived table alone: GG2C3 (AGX_GG_TEXGPU) gives a sampled-only DEFAULT / IMMUTABLE texture of a format with a hardware row its own GPU-tiled
 * allocation and the real texture descriptor (agx_fmt_hw).  Claimed for the Apple rows of a float / unorm / snorm type (texcode type field 0 / 1 / 4: the sampler returns floats) and the block rows; the integer rows (type 2 / 3)
 * are Load-only and stay unclaimed (no sampled-integer capture, see the comment below), as do depth / stencil, block (the generator's own rows) and typeless formats */
static int sampled_from_table(uint32_t dxgi)
{
    const agx_fmt *f = agx_fmt_get(dxgi);
    const agx_fmt_hw *h = agx_fmt_hw_get(dxgi);
    unsigned type;

    if (!f || !h || f->typeless || h->src != 0)
        return 0;
    if (f->cls == AGX_FMTC_BLOCK)                   /* BC2, the sRGB / SNORM / SF16 members: the block bytes (8 / 16) and the 4 x 4 block of BC1 / BC3 / BC4 / BC5 / BC6H / BC7, the sRGB bit or the type from the row */
        return 1;
    if (f->cls != AGX_FMTC_COLOUR || f->bw != 1)
        return 0;
    type = (h->texcode >> 5) & 7u;
    return type == 0 || type == 1 || type == 4;
}

/* CheckFormatSupport: exactly what the paths do.
 *   RENDERTARGET   a render-target format of the generator (agx_gen1_rt_format: the 8-bit six + rgba16f, rg16f, r16f, r32f, rgba32f, rgb10a2, bgra8 sRGB, bgrx8): compressed target, readback decode, compiler epilogue
 *                  (AGX3_RTF_*); D32_FLOAT as the depth plane; D32_FLOAT_S8X24_UINT and D24_UNORM_S8_UINT as depth32_float + stencil8 (CAPTURE-G-GEN 9)
 *   SHADER_SAMPLE  a sampled format of the generator (agx_gen1_tex_format: the colour rows above + BC1 / BC3 / BC4 / BC5 / BC6H_UF16 / BC7), linear upload storage
 *   VERTEX_BUFFER  the formats of the vertex classes the front accepts: the six 8-bit rows (as before) and the float32 vectors
 * Not claimed: R32_UINT / integer (render target: another pass structure, no sampled-integer capture), R32G32_FLOAT as a target or texture (no capture), BC2, BC sRGB / SNORM / BC6H_SF16 (no capture), typeless formats. */
uint32_t agx_format_support(uint32_t dxgi)
{
    uint32_t sup = 0;

    if (agx_rt_format_real(dxgi))
        sup |= AGX_FSUP_RENDERTARGET;
    if (agx_gen1_tex_format(dxgi) != NULL && dxgi != 42u && dxgi != 30u && dxgi != 62u && dxgi != 57u && dxgi != 59u && dxgi != 36u && dxgi != 16u)    /* rounds 21a / 26 / 28: the integer rows and rg32_float are for texel-buffer Loads only (not sampled; the caps stay as before) */
        sup |= AGX_FSUP_SHADER_SAMPLE;
    switch (dxgi) {
    case AGX_DXGI_R8G8B8A8_UNORM:
    case AGX_DXGI_R8G8B8A8_UNORM_SRGB:
    case AGX_DXGI_R8G8B8A8_SNORM:
    case AGX_DXGI_B8G8R8A8_UNORM:
    case AGX_DXGI_B8G8R8X8_UNORM:
    case AGX_DXGI_R8G8_UNORM:
    case AGX_DXGI_R8_UNORM:
    case AGX_DXGI_R32G32_FLOAT:
    case AGX_DXGI_R32G32B32_FLOAT:
    case AGX_DXGI_R32G32B32A32_FLOAT:
        sup |= AGX_FSUP_VERTEX_BUFFER;
        break;
    case 38: case 36: case 14: case 12: case 32: case 30:   /* D3D11-PATH D.14: R16G16_SINT / UINT, R16G16B16A16_SINT / UINT, R8G8B8A8_SINT / UINT: fetch forms of the oracle (agx_rtc_vfmt) */
        sup |= AGX_FSUP_VERTEX_BUFFER;
        break;
    case 63: case 62: case 64: case 51: case 52: case 56: case 58: case 26: case 25:   /* GG2SPEC B.3: the added fetch formats (agx_rtc_vfmt), only with AGX_GG_VFMT */
        sup |= AGX_FSUP_VERTEX_BUFFER;
        break;
    case AGX_DXGI_D32_FLOAT_S8X24:  /* CAPTURE-G-GEN 9: depth32_float + stencil8 (Metal's Depth32Float_Stencil8); D24S8 is built the same way (no 24-bit depth on the GPU) */
    case AGX_DXGI_D24_UNORM_S8_UINT:
    case AGX_DXGI_D16_UNORM:        /* CAPTURE-G-GEN 10: depth16_unorm (Metal's Depth16Unorm) */
    case AGX_DXGI_D32_FLOAT:        /* a depth target (the compressed plane of the generator).  The DDI has no depth-stencil bit: the runtime reads RENDERTARGET for it; not sampleable (no depth SRV) */
        sup |= AGX_FSUP_RENDERTARGET;
        break;
    default:
        break;
    }
    {                               /* the compiler blends these storages (agx3_isel.c blend_refusal compares the target format name; CAPTURE-G-COMPILER 19: r8 / rg8 / rgba16f from the oracle) */
        const agx_gen1_rtfmt *rf = agx_gen1_rt_format(dxgi);

        if (rf && (!strcmp(rf->name, "rgba8_unorm") || !strcmp(rf->name, "bgra8_unorm") || !strcmp(rf->name, "r8_unorm") || !strcmp(rf->name, "rg8_unorm") || !strcmp(rf->name, "rgba16_float")))
            sup |= AGX_FSUP_BLENDABLE;
    }
    switch (dxgi) {                 /* DISPLAY.md 2A: scan-out of a primary is the KMD's CPU copy / decode into the POST buffer (agxkmd core/agx_disp.c disp_fmt): byte order B G R A or R G B A, 8 bits */
    case AGX_DXGI_B8G8R8A8_UNORM:
    case AGX_DXGI_B8G8R8A8_UNORM_SRGB:
    case AGX_DXGI_B8G8R8X8_UNORM:
    case AGX_DXGI_R8G8B8A8_UNORM:
    case AGX_DXGI_R8G8B8A8_UNORM_SRGB:
        if (sup & AGX_FSUP_RENDERTARGET)
            sup |= AGX_FSUP_DISPLAY;
        break;
    default:
        break;
    }
    {                                               /* FMTALL (retired): the claims follow what the paths have, from their own tables */
        uint32_t nc, by;

        if (sampled_from_table(dxgi))
            sup |= AGX_FSUP_SHADER_SAMPLE;
        sup = (sup & ~AGX_FSUP_VERTEX_BUFFER) | (agx_rtc_vfmt(dxgi, &nc, &by) >= 0 ? AGX_FSUP_VERTEX_BUFFER : 0u);   /* the fetch forms the pipeline compiler has (agx_rtc_vfmt) */
    }
    if (agx_vid_input_format(dxgi))                 /* VIDEO.md step 2: the CPU video processor (NV12: linear planes, no SRV of a plane yet, so NV12 is only a processor input) */
        sup |= AGX_FSUP_VP_INPUT;
    if (dxgi == AGX_VID_DXGI_NV12)                  /* AVD-WDDM.md B2: the D3D12 AVD decode output (a decoder exists only with VideoDecode on); the D3D11 table strips it (agx_d3d11_format_support: AVDDEC + a node only) */
        sup |= AGX_FSUP_DECODER_OUTPUT;
    if (agx_vid_output_format(dxgi) || agx_vid_output_format_nv12(dxgi))     /* VIDEO11: NV12 as a processor output (agx_vid_convert_nv12) */
        sup |= AGX_FSUP_VP_OUTPUT;
    if (dxgi == AGX_VID_DXGI_NV12)     /* VIDEO11: ffmpeg scale_d3d11 creates its NV12 output pool with BIND_VIDEO_ENCODER; the runtime refuses the bind (E_INVALIDARG, before the UMD) without this bit */
        sup |= AGX_FSUP_VIDEO_ENCODER;
    return sup;
}

int agx_d3d10probe_versions(uint32_t *n, uint64_t *list)
{
    if (!n)
        return -1;
    if (!list) {
        *n = 1;
        return 0;
    }
    if (*n < 1)
        return -1;
    list[0] = AGX_D3D10_1_DDI_SUPPORTED;
    *n = 1;
    return 0;
}

int agx_d3d10probe_caps(uint32_t type, void *data, uint32_t size)
{
    if (data && size)
        memset(data, 0, size);
    if (type != AGX_D3D10_CAPS_3DPIPELINESUPPORT)
        return 0;
    if (!data || size < sizeof(uint32_t))
        return -1;
    *(uint32_t *)data = AGX_D3D10_PROBE_PIPELINE_CAPS;
    return 0;
}

int agx_uav_build(const agx_uav_in *in, agx_uav *out, const char **why)
{
    const char *w = "";
    int rc = AGX_UAV_OK;

    memset(out, 0, sizeof *out);
    out->dimension = in->dimension;
    out->format = in->view_format;
    out->hw_state_valid = 0;
    if (!in->has_res) {                 /* the NULL UAV: valid for every dimension, reads return 0 and writes are dropped; nothing to resolve */
        out->is_null = 1;
        goto done;
    }
    out->resource_id = in->res_id;
    out->gpu_va = in->res_gpu_va;
    switch (in->dimension) {
    case AGX_UAVDIM_BUFFER: {
        uint64_t stride, total, end;

        if (!in->res_is_buffer) { w = "buffer UAV of a texture"; rc = AGX_UAV_E_INVALID; break; }
        stride = in->raw ? 4u : in->stride;
        if (!stride) {                  /* typed: the format's element size (the eight-bit formats and the 32-bit float ones are what we know) */
            {   /* INTEGRATION.md 102: the element bytes the UAV clear packs for the format (16- / 32-bit channel formats, R10G10B10A2 ...) */
                const uint32_t zu[4] = {0, 0, 0, 0};
                const float zf[4] = {0, 0, 0, 0};
                uint8_t pat[16];
                uint32_t nb = 0;
                const char *wy = "";

                if (in->view_format && agx_uav_clear_pack(in->view_format, 0, 0, zu, zf, pat, &nb, &wy) == 0)
                    stride = nb;
            }
            if (!stride)
                stride = agx_front_format_bytes(in->view_format);
            if (!stride && (in->view_format == AGX_DXGI_R32G32_FLOAT)) stride = 8;
            if (!stride && (in->view_format == AGX_DXGI_R32G32B32A32_FLOAT)) stride = 16;
            if (!stride) stride = 4;    /* a typed format we cannot size: 4 bytes, the GPU never reads this descriptor yet */
        }
        total = in->res_size_bytes / stride;
        end = in->first_element + in->num_elements;
        if (end < in->first_element || end > total) { w = "buffer UAV range exceeds the buffer"; rc = AGX_UAV_E_INVALID; break; }
        out->stride = (uint32_t)stride;
        out->num_elements = in->num_elements;
        out->first_element = in->first_element;
        out->raw = in->raw;
        out->gpu_va = in->res_gpu_va + in->first_element * stride;
        out->size_bytes = (uint64_t)in->num_elements * stride;
        break;
    }
    case AGX_UAVDIM_TEXTURE2D:
        if (in->res_is_buffer) { w = "texture UAV of a buffer"; rc = AGX_UAV_E_INVALID; break; }
        out->mip = in->mip; out->first_slice = in->first_slice; out->array_size = in->array_size; out->plane_or_wsize = in->plane_or_wsize;
        out->size_bytes = in->res_size_bytes;
        break;
    default:                            /* 1D / 3D: CreateResource refuses those, so no resource of the dimension exists */
        w = "UAV of a texture dimension no resource has";
        rc = AGX_UAV_E_INVALID;
        break;
    }
done:
    if (why)
        *why = w;
    return rc;
}

uint32_t agx_query_elem_size(uint32_t type)
{
    switch (type) {
    case AGX_QTYPE_OCCLUSION:
    case AGX_QTYPE_BINARY_OCCLUSION:
    case AGX_QTYPE_TIMESTAMP:
        return 8;
    case AGX_QTYPE_PIPELINE_STATS:
        return 11 * 8;                  /* D3D12DDI_QUERY_DATA_PIPELINE_STATISTICS */
    case AGX_QTYPE_PIPELINE_STATS1:
        return 13 * 8;                  /* ..._STATISTICS1 (MSInvocations / ASInvocations added) */
    default:
        if (type >= AGX_QTYPE_SO_STATS_0 && type <= AGX_QTYPE_SO_STATS_3)
            return 16;                  /* NumPrimitivesWritten, PrimitivesStorageNeeded */
        return 0;
    }
}

static uint64_t (*g_clock_now)(void);
static uint64_t g_clock_freq;

void agx_query_set_clock(uint64_t (*now)(void), uint64_t ticks_per_sec)
{
    g_clock_now = ticks_per_sec ? now : NULL;
    g_clock_freq = ticks_per_sec;
}

uint64_t agx_query_ticks_per_sec(void)
{
    return g_clock_now ? g_clock_freq : 1000000000ull;
}

uint64_t agx_query_now_ticks(void)
{
    struct timespec ts;

    if (g_clock_now)
        return g_clock_now();
    if (timespec_get(&ts, TIME_UTC) == 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

size_t agx_query_fill(uint32_t type, uint8_t *dst, uint32_t count, uint64_t ticks)
{
    uint32_t es = agx_query_elem_size(type), i;

    if (!es || !dst)
        return 0;
    memset(dst, 0, (size_t)es * count);
    for (i = 0; i < count; i++) {
        uint64_t v = 0;

        if (type == AGX_QTYPE_OCCLUSION || type == AGX_QTYPE_BINARY_OCCLUSION)
            v = 1;                      /* sane: something passed, so nothing is culled on a predicate */
        else if (type == AGX_QTYPE_TIMESTAMP)
            v = ticks + i;              /* strictly increasing inside one resolve */
        else
            continue;
        memcpy(dst + (size_t)i * es, &v, 8);
    }
    return (size_t)es * count;
}

int agx_shared_decode(const void *priv, uint32_t priv_size, agx_shared_desc *out, const char **why)
{
    const agx_alloc_priv *p = (const agx_alloc_priv *)priv;
    const char *w = "";

    memset(out, 0, sizeof *out);
    if (!p || priv_size < sizeof *p) { w = "no agx_alloc_priv on the opened allocation"; goto bad; }
    if (p->magic != AGX_ALLOC_MAGIC || p->version != AGX_PRIV_VERSION || p->size_bytes == 0) { w = "agx_alloc_priv magic / version / size"; goto bad; }
    out->size_bytes = p->size_bytes;
    out->kind = p->kind;
    out->layout = p->layout;
    out->width = p->width;
    out->height = p->height;
    out->pitch_bytes = p->pitch_bytes;
    out->fixed_va = (p->flags & AGX_ALLOC_FLAG_FIXED_VA) != 0;
    out->gpu_only = (p->flags & AGX_ALLOC_FLAG_GPU_ONLY) != 0;
    out->plain = (p->flags & AGX_ALLOC_FLAG_PREFILL) != 0 && p->kind == AGX_ALLOC_KIND_TARGET && p->layout == AGX_LAYOUT_COMPRESSED && AGX_PREFILL_TAG(p->prefill) == AGX_PREFILL_PLAIN_TAG;
    if (p->width == 0 && p->height == 0 && p->format == 0) {
        out->is_buffer = 1;
    } else {
        const agx_gen1_rtfmt *rf = agx_gen1_rt_format_abi(p->format);

        if (p->format == AGX_FMT_D32_FLOAT)
            out->dxgi_format = AGX_DXGI_D32_FLOAT;
        else if (rf)
            out->dxgi_format = rf->dxgi;
        else { w = "the shared texture's format is none of the generator's"; goto bad; }
    }
    if (why) *why = w;
    return 0;
bad:
    if (why) *why = w;
    return -1;
}

int agx_shared_open(agx_kmt *k, const void *priv, uint32_t priv_size, uint64_t kmt_handle, agx_shared_desc *sd, agx_kmt_alloc *out, const char **why)
{
    if (agx_shared_decode(priv, priv_size, sd, why) != 0)
        return -1;
    if (agx_kmt_open_alloc(k, kmt_handle, sd->size_bytes, sd->kind, sd->gpu_only ? AGX_KMT_ALLOC_GPU_ONLY : AGX_KMT_ALLOC_CPU_VISIBLE, out) != AGX_KMT_OK) {
        if (why)
            *why = "the opened allocation could not be mapped here";
        return -1;
    }
    return 0;
}

#define HLOG(...) do { if (logf_) logf_(__VA_ARGS__); } while (0)

/* D3D11-PATH D.27: one try of a request.  A fixed VA that agx_kmt_va_taken reports taken is skipped without a runtime call (and without the kmt's "refused" line: 838 of them per 30 s of dwm on
 * 104); a VidMm refusal of the allocation itself (AGX_KMT_E_DENIED: rule 0x33bb, a shared target that may not be CPU-visible) is remembered in *denied: no other VA of the same request can pass */
static int try_req(agx_kmt *k, const agx_kmt_alloc_req *rq, agx_kmt_alloc *out, int *denied)
{
    int rc;

    if (rq->fixed && agx_kmt_va_taken(k, rq->gpu_va, rq->size))
        return AGX_KMT_E_TAKEN;
    rc = agx_kmt_alloc_ex(k, rq, out);
    if (rc == AGX_KMT_E_DENIED)
        *denied = 1;
    return rc;
}

/* up to `tries` runtime calls at the next free VAs of the swapchain window (wraps at its end: the buffers of an earlier, resized swapchain are gone).  D.27: the taken slots are stepped over without
 * a call; the scan stops after one turn of the window or at a VidMm refusal of the allocation (another VA would be refused the same way) */
static int swap_window_try(agx_kmt *k, agx_kmt_alloc_req *rq, uint64_t *swap_va_next, int tries, agx_kmt_alloc *out, int *denied)
{
    const uint64_t span = ((rq->size + AGX_VIDMM_PAGE - 1) & ~(uint64_t)(AGX_VIDMM_PAGE - 1)) + AGX_VIDMM_PAGE;
    uint64_t steps = span ? (AGX_GEN1_SWAP_VA_END - AGX_GEN1_SWAP_VA_BASE) / span + 1 : 1;

    for (int t = 0; t < tries && steps > 0 && !*denied; steps--) {
        int rc;

        if (*swap_va_next == 0 || *swap_va_next + span > AGX_GEN1_SWAP_VA_END)
            *swap_va_next = AGX_GEN1_SWAP_VA_BASE;
        rq->fixed = 1;
        rq->gpu_va = *swap_va_next;
        *swap_va_next += span;
        rc = try_req(k, rq, out, denied);
        if (rc == AGX_KMT_OK)
            return 0;
        if (rc != AGX_KMT_E_TAKEN)
            t++;
    }
    return -1;
}

/* The allocation ladder of an application heap (D3D11-PATH D.9, D.27).  CPU-visible first: the requested VA (the layout VA of a render target), the swapchain window, a VA VidMm chooses; then, for a
 * render target of a resource, the GPU-only retry (the swapchain window for a layout-VA target, else the requested VA) and a VA VidMm chooses.  Every fixed-VA step falls back to the VidMm-chosen VA;
 * a taken VA costs no call; a VidMm refusal of the CPU-visible allocation goes straight to the GPU-only retry. */
int agx_heap_alloc(agx_kmt *k, const agx_heap_alloc_in *in, uint64_t *swap_va_next, agx_kmt_alloc *out, int *gpu_only, agx_logf_fn logf_)
{
    agx_kmt_alloc_req rq = in->first;
    const int at_layout = rq.fixed && rq.gpu_va == AGX_GEN1_RT_VA && in->target;
    int denied = 0, rc;

    *gpu_only = 0;
    rc = try_req(k, &rq, out, &denied);
    if (rc == AGX_KMT_OK)
        return 0;
    if (at_layout && !denied) {
        /* D3D11-PATH D.7 / D.9: a second colour target (DWM's offscreen surfaces, an application's window next to the back buffer): the layout VA is taken */
        if (swap_window_try(k, &rq, swap_va_next, 2, out, &denied) == 0) {
            HLOG("CreateHeapAndResource: the layout VA is taken: render target placed in the swapchain window at 0x%llx", (unsigned long long)rq.gpu_va);
            return 0;
        }
        rq.gpu_va = AGX_GEN1_RT_VA;
    }
    if (rq.fixed && !denied) {
        HLOG("CreateHeapAndResource: the render target was refused at the layout VA 0x%llx (taken): trying a VA VidMm chooses", (unsigned long long)rq.gpu_va);
        rq.fixed = 0;
        rq.gpu_va = 0;
        if (try_req(k, &rq, out, &denied) == AGX_KMT_OK)
            return 0;
    }
    if (denied)
        HLOG("CreateHeapAndResource: VidMm refused the CPU-visible allocation (rule 0x33bb, a shared target): no other VA is tried CPU-visible");
    if (in->target && in->first.rt_resource) {
        int d2 = 0;

        rq = in->first;
        rq.flags = AGX_KMT_ALLOC_GPU_ONLY | (in->first.flags & AGX_KMT_ALLOC_PRIMARY);     /* a primary stays one */
        rq.prefill = in->layout == AGX_LAYOUT_COMPRESSED ? agx_front_prefill_desc(in->width, in->height, in->dxgi_format, rq.size) : 0;
        HLOG("CreateHeapAndResource: CPU-visible target refused (a shared resource: VidMm rule 0x33bb): retry GPU-only, %ux%u fmt %u layout %u prefill 0x%llx", (unsigned)in->width,
             (unsigned)in->height, (unsigned)in->dxgi_format, (unsigned)in->layout, (unsigned long long)rq.prefill);
        if (in->plain && rq.prefill != 0)   /* RIBBON5: the tag plane is not used: the tag byte tells the opener the storage is plain */
            rq.prefill = (rq.prefill & ~(0xffull << 48)) | ((uint64_t)AGX_PREFILL_PLAIN_TAG << 48);
        if (in->layout == AGX_LAYOUT_COMPRESSED && rq.prefill == 0) {
            HLOG("CreateHeapAndResource: no pre-fill description for this compressed target: GPU-only retry skipped");
            return -1;
        }
        if (at_layout) {   /* agx-p1: every back buffer of a swapchain at a VA of its own in the swapchain window (the generator places the pass's target there) */
            if (swap_window_try(k, &rq, swap_va_next, 1, out, &d2) == 0) {
                *gpu_only = 1;
                return 0;
            }
        } else if (try_req(k, &rq, out, &d2) == AGX_KMT_OK) {
            *gpu_only = 1;
            return 0;
        }
        if (rq.fixed && !d2) {
            rq.fixed = 0;
            rq.gpu_va = 0;
            if (try_req(k, &rq, out, &d2) == AGX_KMT_OK) {
                *gpu_only = 1;
                return 0;
            }
        }
        HLOG("CreateHeapAndResource: GPU-only retry refused too (another VidMm rule than 0x33bb, or an agxkmd older than D3D11-PATH D.9 with SharedGpuOnly 0)");
    }
    return -1;
}
