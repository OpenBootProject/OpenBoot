// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_d3d11.h - the portable parts of what D3D11On12 (d3d11.dll's built-in D3D11 -> D3D12 layer) asks of the UMD: format capabilities, unordered access view descriptors,
 * query results, the decode of a shared allocation's private data.  No Windows header (host-tested: tests/agxumd_host/test_d3d11.c); the DDI wrappers are in agxumd_ddi_dev.c / agxumd_ddi_list.c.
 * */
#ifndef AGXUMD_D3D11_H
#define AGXUMD_D3D11_H

#include <stdint.h>
#include <stddef.h>
#include "agx_submit_abi.h"
#include "agxumd_kmt.h"

/* ---- format capabilities ---- */
/* the bit values are those of D3D12DDI_FORMAT_SUPPORT_* (d3d12umddi.h; the DDI file asserts it) */
#define AGX_FSUP_SHADER_SAMPLE   0x00000001u
#define AGX_FSUP_RENDERTARGET    0x00000002u
#define AGX_FSUP_BLENDABLE       0x00000004u  /* D3D11-PATH "DWM": the render-target formats the compiler blends (agx3_isel.c blend_refusal: the rgba8_unorm / bgra8_unorm storages) */
#define AGX_FSUP_DECODER_OUTPUT  0x00000020u  /* NV12: the AVD decoder output (AVD-WDDM.md B2) */
#define AGX_FSUP_VP_OUTPUT       0x00000040u  /* VIDEO.md step 2: the CPU video processor writes it (agxumd_video.h) */
#define AGX_FSUP_VP_INPUT        0x00000080u  /* ... reads it */
#define AGX_FSUP_VIDEO_ENCODER   0x00001000u  /* VIDEO11: NV12 as the input of a hardware MFT (bind VIDEO_ENCODER) */
#define AGX_FSUP_VERTEX_BUFFER   0x00000100u
#define AGX_FSUP_DISPLAY         0x00200000u  /* DISPLAY.md 2A: the KMD's scan-out copy takes the 32-bit B G R A / R G B A targets (core/agx_disp.c) */
/* What our paths do for `dxgi`, honestly: the sampled / rendered formats of generator v1 and the vertex formats; 0 for everything else (R16G16B16A16_FLOAT, R10G10B10A2, B8G8R8X8, BGRA sRGB, D24S8, BC*, ... are NOT
 * reported: the texture path builds eight-bit formats only and the render-target path has six).  MSAA, mips and UAV bits are never set (not proven); DISPLAY is set for the 32-bit colour targets the KMD can scan out (DISPLAY.md 2A).
 * BLENDABLE (D3D11-PATH "DWM"): on the render targets whose storage the compiler blends (rgba8_unorm / bgra8_unorm, BLEND.md: 10 blend scenes PASS on hardware for rgba8, bgra8 the same program); dwmcore's
 * CD3DDevice::GatherSupportedTextureFormats fails fast unless R8G8B8A8_UNORM, B8G8R8A8_UNORM and B8G8R8X8_UNORM each report TEXTURE2D | SHADER_SAMPLE | BLENDABLE (mask 0x8220). */
uint32_t agx_format_support(uint32_t dxgi);
int agx_rt_format_real(uint32_t dxgi);   /* FMTALL: a render row that the front can also size and decode (without the bit: the row) */

/* ---- the D3D10.1 probe adapter (D3D11-PATH "DWM") ----
 * dwmcore CD3DDevice::GetAdapterInfo takes DWM's highest feature level from IDXGIAdapter::CheckInterfaceSupport(IID_ID3D10Device1): S_OK -> 12_1, else 10_0 (or 9_3).  dxgi answers it with a UMD name for the
 * DX10 slot (or the next slot that has one) AND a D3D11CreateDevice(adapter, FL {10_1}, no device out).  d3d11.dll never takes D3D11On12 below FL 11_0, so with the DX10 and DX11 slots "<>" the probe fails, DWM asks
 * for {10_0, 9_x} only and dwmcore fails fast (0x889800b0) although the "<>" DX11 slot would give it D3D11On12 for 11_0.  agxumd.dll in the DX10 slot exports OpenAdapter10_2 for this probe alone: it reports
 * the D3D10.1 DDI version and FL 10_0 / 10_1 pipeline caps, and refuses every CreateDevice with DXGI_ERROR_UNSUPPORTED (no D3D10 device is ever made; the probe passes no device pointer, so the runtime makes none). */
#define AGX_D3D10_1_DDI_SUPPORTED ((((uint64_t)((10u << 16) | 2u)) << 32) | ((uint64_t)1u << 16))   /* d3d10umddi.h D3D10_1_DDI_SUPPORTED (interface 10.2, build 1) */
#define AGX_D3D10_PROBE_PIPELINE_CAPS 0x3u                  /* D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(10_0) | (10_1): contiguous from bit 0, as d3d11.dll's caps check requires */
#define AGX_D3D10_CAPS_3DPIPELINESUPPORT 130u               /* D3D11DDICAPS_3DPIPELINESUPPORT */
/* GetSupportedVersions: *n in = room (0 with list NULL asks for the count), out = entries; returns 0 or -1 (room too small) */
int agx_d3d10probe_versions(uint32_t *n, uint64_t *list);
/* GetCaps: fills data (size bytes) for type; returns 0 (answered: the pipeline caps, or zeros for every other type) or -1 (data too small for the pipeline caps) */
int agx_d3d10probe_caps(uint32_t type, void *data, uint32_t size);

/* ---- unordered access views ---- */
/* the values of D3D12DDI_RESOURCE_DIMENSION */
#define AGX_UAVDIM_UNKNOWN   0u
#define AGX_UAVDIM_BUFFER    1u
#define AGX_UAVDIM_TEXTURE1D 2u
#define AGX_UAVDIM_TEXTURE2D 3u
#define AGX_UAVDIM_TEXTURE3D 4u

/* what CreateUnorderedAccessView was given, resolved against the resource (res_* describe the resource; has_res = 0 is the NULL UAV D3D11On12 makes for every dimension at device init) */
typedef struct agx_uav_in {
    int has_res;
    uint32_t res_is_buffer;            /* 1 buffer, 0 2D texture (the only two kinds CreateResource accepts) */
    uint64_t res_gpu_va, res_size_bytes;
    uint32_t res_width, res_height, res_format, res_layout, res_id;
    uint32_t dimension;                /* AGX_UAVDIM_* */
    uint32_t view_format;              /* DXGI, 0 = UNKNOWN */
    uint64_t first_element;            /* buffer */
    uint32_t num_elements, stride, raw;
    uint32_t mip, first_slice, array_size, plane_or_wsize, first_w;   /* textures */
} agx_uav_in;

/* the software-side record in the descriptor slot.  hw_state_valid is 0 in this version: the 32-byte hardware WRITE state of a compute image write (nil write state at area + 0x1200 in the macOS
 * capture, 32 B, gpudb: capture-kernels-report.md) is not encoded, because no compute dispatch exists yet and the GPU never reads this descriptor.  AGX UNRESOLVED(uav-hw-state). */
typedef struct agx_uav {
    uint32_t dimension;
    uint32_t is_null;
    uint32_t hw_state_valid;
    uint32_t format;                   /* the view's DXGI format (0 = unknown / structured / raw) */
    uint64_t gpu_va;                   /* buffer: address of the first element; texture: base of the resource */
    uint64_t size_bytes;               /* buffer: bytes covered by the view */
    uint32_t stride;                   /* buffer element stride (typed: the format's bytes) */
    uint32_t num_elements, raw;
    uint64_t first_element;
    uint32_t mip, first_slice, array_size, plane_or_wsize, first_w;
    uint32_t resource_id;
} agx_uav;
#define AGX_UAV_OK          0
#define AGX_UAV_E_INVALID  (-1)        /* the description does not fit the resource: E_INVALIDARG */
int agx_uav_build(const agx_uav_in *in, agx_uav *out, const char **why);

/* ---- queries (CPU-resolved stubs) ---- */
#define AGX_QTYPE_OCCLUSION        0u        /* the values of D3D12DDI_QUERY_TYPE */
#define AGX_QTYPE_BINARY_OCCLUSION 1u
#define AGX_QTYPE_TIMESTAMP        2u
#define AGX_QTYPE_PIPELINE_STATS   3u
#define AGX_QTYPE_SO_STATS_0       4u
#define AGX_QTYPE_SO_STATS_3       7u
#define AGX_QTYPE_PIPELINE_STATS1  10u
/* the bytes of one resolved element of the type (0 = a type we do not know) */
uint32_t agx_query_elem_size(uint32_t type);
/* the timestamp clock.  The KMD answers CalibrateGpuClock with the performance counter (GpuClockCounter = CpuClockCounter = QPC, GpuFrequency = its frequency), so the runtime's GetTimestampFrequency
 * is the QPC frequency and every timestamp the UMD writes must count in QPC ticks: the Windows adapter installs QueryPerformanceCounter here at OpenAdapter12.  Without a clock (host tests) the
 * ticks are nanoseconds (frequency 1e9). */
void agx_query_set_clock(uint64_t (*now)(void), uint64_t ticks_per_sec);
uint64_t agx_query_ticks_per_sec(void);
uint64_t agx_query_now_ticks(void);
/* writes `count` elements: occlusion = 1 sample passed, binary occlusion = 1, timestamp = `ticks`, statistics = 0; returns the bytes written (0 for an unknown type) */
size_t agx_query_fill(uint32_t type, uint8_t *dst, uint32_t count, uint64_t ticks);

/* ---- shared resources ---- */
/* an allocation another process (or device) opened: the agx_alloc_priv its creator gave is all that is known.  Validates it (magic / version / size) and reconstructs what OpenHeapAndResource needs. */
typedef struct agx_shared_desc {
    int is_buffer;
    uint64_t size_bytes;
    uint32_t dxgi_format, width, height, pitch_bytes, layout, kind, fixed_va;
    int gpu_only;                  /* swap2: AGX_ALLOC_FLAG_GPU_ONLY in the creator's private data (no CPU view) */
    int plain;                     /* RIBBON5 (AGX_GG_SHAREDPLAIN): the creator stored this GPU-only colour target plain twiddled (its pre-fill tag byte is AGX_PREFILL_PLAIN_TAG) */
} agx_shared_desc;
/* RIBBON5: the pre-fill tag byte (agx_alloc_priv.prefill bits 48..55) of a plain (never compressed) shared target.  No tag plane is read for it, so the byte is free; the KMD writes it as any tag byte.
 * It differs from every agx_gen1_rtfmt.tag_fill (0x1f 0x3f 0x7f 0xff). */
#define AGX_PREFILL_PLAIN_TAG 0xa5u
int agx_shared_decode(const void *priv, uint32_t priv_size, agx_shared_desc *out, const char **why);

/* D3D11-PATH D.9: the opening side of a shared allocation, as OpenHeapAndResource does it (another device or process created it; the runtime hands over the creator's agx_alloc_priv and the
 * opened kernel handle): decodes the private data and maps the allocation here, GPU-only when the creator's was (no CPU view: never locked).  0, or -1 with *why. */
int agx_shared_open(agx_kmt *k, const void *priv, uint32_t priv_size, uint64_t kmt_handle, agx_shared_desc *sd, agx_kmt_alloc *out, const char **why);

/* D3D11-PATH D.9: the allocation ladder of CreateHeapAndResource (portable so the host tests run it against the fake kmt).
 *  1. `first` as built (a compressed render target at the layout VA AGX_GEN1_RT_VA, CPU visible);
 *  2. a colour target whose layout VA is taken (the kmt refuses a fixed request over a live resource: agxumd_vamap.h): two VAs of its own in the swapchain window, so it can still be drawn into;
 *  3. any VA;
 *  4. a render target of the application that VidMm refused as CPU visible (a SHARED one: dxgmms2 rule 0x33bb; flip-model back buffers, D3D11On12 SHARED_NTHANDLE textures, DWM's surfaces;
 *     the D3D12 DDI does not say which resource is shared, so the refusal is the signal): GPU-only (no CPU view, the KMD writes the tag-plane pre-fill at its first residency), in the swapchain
 *     window when it was meant for the layout VA, then any VA.
 * *gpu_only = 1 when step 4 made it.  0, or -1 (E_OUTOFMEMORY for the runtime).  logf_ may be NULL. */
typedef void (*agx_logf_fn)(const char *fmt, ...);
typedef struct agx_heap_alloc_in {
    agx_kmt_alloc_req first;
    int target;                            /* kind == AGX_ALLOC_KIND_TARGET */
    uint32_t width, height, dxgi_format, layout;
    int plain;                             /* RIBBON5: a GPU-only retry of this target marks its pre-fill tag byte AGX_PREFILL_PLAIN_TAG (the opening process learns the plain storage from it) */
} agx_heap_alloc_in;
int agx_heap_alloc(agx_kmt *k, const agx_heap_alloc_in *in, uint64_t *swap_va_next, agx_kmt_alloc *out, int *gpu_only, agx_logf_fn logf_);

#endif
