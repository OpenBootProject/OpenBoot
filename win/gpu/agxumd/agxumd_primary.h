// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* PRIMARYLOSS.md: the d3d12core gate that decides whether DWM's fullscreen buffers reach the UMD as primaries.
 *
 * d3d11on12 Resource::CreateResource (0x18000e1c0) turns a DXGI primary desc (D3D11DDIARG_CREATERESOURCE.pPrimaryDesc) into D3D12_HEAP_FLAG_ALLOW_DISPLAY.  d3d12core
 * CDevice::CreateTestResourceAndHeap_Worker (0x18008ec74..0x18008ed44) then keeps that flag on the heap it hands to the DDI (CLayeredHeapCreationArgs, 0x180019dc0: ALLOW_DISPLAY ->
 * D3D12DDI_HEAP_FLAG_PRIMARY) only when
 *   (CDevice+0x105c || the heap is SHARED_CROSS_ADAPTER)  and  the format is displayable,
 * where CDevice+0x105c = KMTQAITYPE_ADAPTERTYPE.DisplaySupported && KMTQAITYPE_DIRECTFLIP_SUPPORT.Supported (LLOCompleteLayerConstruction 0x18002b050..0x18002b0b8).  Otherwise the flag
 * is cleared without an error and the heap arrives with RT_DS_TEXTURES (0x20) only (134).  The format part: D3D12_FORMAT_SUPPORT1_DISPLAY from the D3D11 scan-out table (or SUPPORT2_DISPLAYABLE).
 *
 * Portable: the Windows side (agxumd_kmt_win.c) fills the inputs from D3DKMTQueryAdapterInfo and logs the prediction next to the heap flags the runtime really passed. */
#ifndef AGXUMD_PRIMARY_H
#define AGXUMD_PRIMARY_H

#include <stdint.h>

struct agx_primary_gate_in {
    int known;               /* the adapter answers below were read (0: the KMT queries failed or did not run) */
    int display_supported;   /* KMTQAITYPE_ADAPTERTYPE bit 1 */
    int direct_flip;         /* KMTQAITYPE_DIRECTFLIP_SUPPORT.Supported (dxgkrnl: DRIVERCAPS.SupportDirectFlip, cleared when VidMmUseDirectFlip says no) */
    int cross_adapter;       /* the heap is SHARED_CROSS_ADAPTER (D3D12DDI_RESOURCE_FLAG_0003_CROSS_ADAPTER on the resource) */
    uint32_t dxgi_format;
};

/* D3D12_FORMAT_SUPPORT1_DISPLAY at every feature level of d3d12core's CD3D11FormatHelper::DisplayScanOutSupport table (0x1804d1644 / 0x1804d3a44 / 0x1804d4344 / 0x1804d3144, value 1 = required):
 * R16G16B16A16_FLOAT, R10G10B10A2_UNORM, R8G8B8A8_UNORM(_SRGB), R10G10B10_XR_BIAS_A2_UNORM, B8G8R8A8_UNORM(_SRGB) */
static inline int agx_primary_format_displayable(uint32_t f)
{
    return f == 10u || f == 24u || f == 28u || f == 29u || f == 87u || f == 89u || f == 91u;
}

/* 1 = d3d12core keeps ALLOW_DISPLAY (the heap reaches the UMD with D3D12DDI_HEAP_FLAG_PRIMARY), 0 = it strips it; *why names the deciding input; -1 = the adapter inputs are unknown */
static inline int agx_primary_gate(const struct agx_primary_gate_in *in, const char **why)
{
    const char *w;
    int r;

    if (!in->known) {
        w = "adapter answers unknown (D3DKMTQueryAdapterInfo not read)";
        r = -1;
    } else if (!in->cross_adapter && !in->display_supported) {
        w = "KMTQAITYPE_ADAPTERTYPE.DisplaySupported 0: d3d12core strips ALLOW_DISPLAY";
        r = 0;
    } else if (!in->cross_adapter && !in->direct_flip) {
        w = "KMTQAITYPE_DIRECTFLIP_SUPPORT 0 (agxkmd DRIVERCAPS.SupportDirectFlip, or VidMmUseDirectFlip): d3d12core strips ALLOW_DISPLAY";
        r = 0;
    } else if (!agx_primary_format_displayable(in->dxgi_format)) {
        w = "format not in the scan-out table: d3d12core strips ALLOW_DISPLAY";
        r = 0;
    } else {
        w = in->cross_adapter ? "cross-adapter heap with a scan-out format: ALLOW_DISPLAY kept" : "DisplaySupported, DirectFlip and a scan-out format: ALLOW_DISPLAY kept";
        r = 1;
    }
    if (why)
        *why = w;
    return r;
}

#endif
