// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DISPLAY.md stage 2A: the pure part of agxkmd as a display adapter (one source, one integrated panel on the POST framebuffer, flips copied into it by the CPU).
 * Nothing here maps memory, touches a register or calls Windows: the glue (wddm/agx_disp.c) owns every pointer. Host-tested in tests/agxkmd_host/test_disp.c.
 *   timing     the panel mode Windows is told (POST geometry, 60 Hz, the blanking of openboot/src/edid.c so the EDID and the VidPN modes agree with the GOP's EDID)
 *   EDID       a 128-byte EDID 1.4 base block, byte-identical to openboot/src/edid.c edid_build (the one the GOP handle publishes)
 *   scan-out   the plan and the copy of one primary allocation (agx_alloc_priv description) into the 32 bpp B G R X scan-out buffer: linear rows, or the framebuffer-codec decode of a
 *              compressed target (core/agx_fbc.c) into a staging buffer and then rows; R/B swizzle for the R G B A formats
 *   scan line  DxgkDdiGetScanLine's answer from the time since the last simulated vsync */
#ifndef AGX_DISP_H
#define AGX_DISP_H

#include "agx.h"
#include "agx_fbc.h"
#include "agx_fb.h"
#include "agx_m2.h"

#define AGX_EDID_BYTES 128u
#define AGX_DISP_PPI_MILLI 254600u /* openboot/src/edid.h EDID_PPI_FALLBACK_MILLI: arm-io/disp0/dot-pitch-float = 254.6 ppi */
#define AGX_DISP_HZ 60u            /* the EDID's DTD refresh (openboot/src/edid.c EDID_REFRESH); the panel itself ran at 64 Hz under BasicDisplay (display-120hz backlog): not used here */
#define AGX_DISP_H_BLANK 160u      /* openboot/src/edid.c, invented blanking (the DCP timing is not read in stage 2A) */
#define AGX_DISP_H_FRONT 48u
#define AGX_DISP_H_SYNC 32u
#define AGX_DISP_V_BLANK 141u
#define AGX_DISP_V_FRONT 3u
#define AGX_DISP_V_SYNC 10u

struct agx_disp_timing {
    uint32_t w, h;               /* active */
    uint32_t htotal, vtotal;     /* w + H_BLANK, h + V_BLANK */
    uint32_t hz;                 /* vertical refresh */
    uint64_t pixel_hz;           /* htotal * vtotal * hz */
    uint32_t hsync_hz;           /* vtotal * hz */
    uint32_t period_us;          /* 1e6 / hz, rounded */
};
/* AGX_EINVAL for w or h of 0 or above 4095 (the EDID limit) or hz outside 1..240 */
agx_status agx_disp_timing(struct agx_disp_timing *t, uint32_t w, uint32_t h, uint32_t hz);

/* EDID 1.4 base block, one native DTD at 60 Hz, name "OpenBoot", no extension: the same bytes as openboot/src/edid.c edid_build(out, w, h, milli_ppi). 0 with out untouched when the geometry cannot
 * be encoded (w or h 0 or > 4095, milli_ppi 0, a size of 0 or > 4095 mm or > 255 cm, a pixel clock above 655.35 MHz). */
_Bool agx_edid_build(uint8_t out[AGX_EDID_BYTES], uint32_t w, uint32_t h, uint32_t milli_ppi);

enum agx_disp_how {
    AGX_DISP_COPY_ROWS = 1,      /* a linear surface: pitch_bytes rows (w * 4 when the description says 0) */
    AGX_DISP_COPY_DECODE = 2,    /* an AGX-compressed target: agx_fbc_decode into the staging buffer, then rows */
};
struct agx_disp_plan {
    unsigned how;                /* enum agx_disp_how */
    _Bool swiz_rb;               /* the stored bytes are R G B A: bytes 0 and 2 are exchanged into the B G R X scan-out buffer */
    uint32_t sw, sh;             /* the surface */
    uint32_t cw, ch;             /* the pixels copied: the overlap of surface and mode (top left) */
    uint32_t src_pitch;          /* ROWS: bytes per source row */
    uint64_t span;               /* bytes of the allocation that are read */
    uint64_t staging;            /* DECODE: staging bytes needed (sw * sh * 4), else 0 */
    struct agx_fbc_surf s;       /* DECODE: the codec layout (one level, compressed) */
};
/* What a scan-out of the allocation described by d (agx_m2_alloc_priv_check's output, alloc_bytes the allocation size) into a mode_w x mode_h buffer does. AGX_EINVAL with *why when the
 * allocation is not a 2-D target, has a format other than RGBA8 / BGRA8 (UNORM or sRGB) / BGRX8, a pitch below one row, or is smaller than its own layout. */
agx_status agx_disp_plan_make(struct agx_disp_plan *p, const struct agx_m2_alloc *d, uint64_t alloc_bytes, uint32_t mode_w, uint32_t mode_h, const char **why);

/* The copy itself: src = the allocation's CPU view (src_len >= p->span), dst = the scan-out buffer (dst_pitch >= p->cw * 4, at least p->ch rows), staging >= p->staging for DECODE.
 * Checks every length before the first byte is written: AGX_EINVAL and dst untouched on a short buffer; a decode refusal (malformed tag plane) is AGX_EINVAL too, with dst untouched.
 * st (may be NULL) receives the decoder's record counts. */
agx_status agx_disp_scanout(const struct agx_disp_plan *p, const uint8_t *src, uint64_t src_len, uint8_t *dst, uint32_t dst_pitch, uint8_t *staging, uint64_t staging_len,
                            struct agx_fbc_stats *st);

/* KBLT: the CPU blt of DxgkDdiPresent with a COMPRESSED source (an app's GPU-rendered backbuffer, agx_alloc_priv layout AGX_LAYOUT_COMPRESSED) into a linear destination of any RGBA8 / BGRA8 / BGRX8
 * format. Everything the decoder needs is in the two descriptions (agx_m2_alloc): width, height, format, layout. The geometry is the UMD's (agx_front rt_layout: compressed data + tag plane from
 * 16x16 up, plain twiddled below; the tag plane follows the data plane inside the allocation), so the result equals the UMD's readback. The source is decoded one 16-row band at a time
 * into `band` (sw * 16 * 4 bytes, at most AGX_DISP_BLT_BAND_MAX) and only the rectangle rows are copied: no surface-sized temporary, no write outside the rectangles. */
#define AGX_DISP_BLT_BAND_MAX (16384u * 16u * 4u)
struct agx_disp_blt {
    _Bool swiz_rb;               /* source and destination differ in R / B order */
    uint32_t cw, ch;             /* the overlap of source and destination (top left): the extent the rectangles are checked against */
    uint32_t sw;                 /* source width (the band's row length in pixels) */
    uint64_t span;               /* bytes of the source allocation that are read (data + tag plane, or the plain data plane) */
    uint64_t band_bytes;         /* scratch needed: sw * 16 * 4 */
    struct agx_fbc_surf s;       /* the source's codec layout */
};
/* sd = the source's description (layout AGX_LAYOUT_COMPRESSED, kind target, RGBA8 / sRGB / BGRA8 / BGRX8), dd = the destination's (linear, same format family), src_alloc_bytes the source allocation's
 * size. AGX_EINVAL with *why (never NULL after the call) for any other source / destination. */
agx_status agx_disp_blt_plan(struct agx_disp_blt *b, const struct agx_m2_alloc *sd, const struct agx_m2_alloc *dd, uint64_t src_alloc_bytes, const char **why);
/* Copies the rectangles (rects inside [0,cw)x[0,ch), n >= 1) of the decoded source into dst (rows of dst_pitch bytes). Checks every length first: AGX_EINVAL and dst untouched for a short buffer or a
 * bad rectangle; a decode refusal (malformed tag plane) is AGX_EINVAL and leaves the rows decoded so far written. st (may be NULL) receives the record counts. */
agx_status agx_disp_blt_decode(const struct agx_disp_blt *b, const uint8_t *src, uint64_t src_len, uint8_t *dst, uint32_t dst_pitch, const struct agx_fb_rect *rects, unsigned n,
                               uint8_t *band, uint64_t band_len, struct agx_fbc_stats *st);

/* DxgkDdiGetScanLine from the simulated vsync: now_us and vsync_us on one clock (vsync_us = the last vsync, <= now_us). the vsync is the start of the blank: *line = h at vsync_us, runs to vtotal - 1, wraps to 0 for the active lines; *vblank = line >= h.
 * A zero period (no timing) answers line 0, not in vblank. */
void agx_disp_scanline(uint64_t now_us, uint64_t vsync_us, const struct agx_disp_timing *t, uint32_t *line, _Bool *vblank);

/* The copy pacing of stage 2A (DISPLAY.md 8, 048): the copy thread copies the newest shown frame at most hz times a second and skips the frames in between (nothing is queued). Registry DisplayCopyHz, default 10
 * (AGX_DISP_COPY_DEFAULT_HZ), clamped to 1..max_hz (the mode's refresh). The budget: a copy is never started less than one period after the previous one started, nor less than its own duration after it
 * ended, so the copy thread uses at most half of one core even when a copy is slower than the period. The watchdog: a copy that took more than AGX_DISP_COPY_SLOW_US drops the rate to
 * AGX_DISP_COPY_SAFE_HZ (if it was higher) for the rest of the start. */
#define AGX_DISP_COPY_DEFAULT_HZ 10u
#define AGX_DISP_COPY_SAFE_HZ 10u
#define AGX_DISP_COPY_SLOW_US 100000u
struct agx_disp_pace {
    uint32_t hz;                 /* in effect */
    uint32_t asked_hz;           /* DisplayCopyHz after the clamp */
    uint32_t period_us;          /* 1e6 / hz */
    uint64_t next_ok_us;         /* no copy starts before this time (0 = at once) */
    uint32_t slow;               /* copies above AGX_DISP_COPY_SLOW_US */
    uint64_t max_us;             /* the longest copy */
};
/* asked 0 = the default; the result is in 1..max_hz (max_hz 0 counts as AGX_DISP_HZ) */
void agx_disp_pace_init(struct agx_disp_pace *p, uint32_t asked_hz, uint32_t max_hz);
/* 1 when a copy may start at now_us */
_Bool agx_disp_pace_due(const struct agx_disp_pace *p, uint64_t now_us);
/* after a copy that ran from start_us to end_us: sets the next start, counts slow copies, 1 when this copy made the watchdog lower the rate */
_Bool agx_disp_pace_done(struct agx_disp_pace *p, uint64_t start_us, uint64_t end_us);

/* DISPLAY.md 8 (055): the panel-path probe. DisplayTestPattern paints eight vertical colour bars (white, yellow, cyan, green, magenta, red, blue, black; B G R X bytes, X = 0xff) into the
 * w x h scan-out buffer, each bar w / 8 pixels wide (the last one takes the remainder). AGX_EINVAL and nothing written for a NULL buffer, w or h 0, or a pitch below w * 4. */
#define AGX_DISP_BARS 8u
uint32_t agx_disp_bar_pixel(uint32_t x, uint32_t w);
agx_status agx_disp_bars(uint8_t *fb, uint32_t pitch, uint32_t w, uint32_t h);
/* A sample of a 32 bpp surface: AGX_DISP_SAMPLE_ROWS rows spread over the height (row i * (h - 1) / (rows - 1)), every pixel of each row. sum is the 32-bit sum of the pixels with the X / A
 * byte masked off (byte 3), nonzero counts the pixels whose B G R bytes are not all 0, n the pixels read. All 0 for a NULL surface, w or h 0 or a pitch below w * 4. The same rows are read from a
 * source and from the scan-out buffer, so a linear unswizzled copy gives equal sums. */
#define AGX_DISP_SAMPLE_ROWS 5u
struct agx_disp_sample {
    uint32_t sum;
    uint32_t nonzero;
    uint32_t n;
};
void agx_disp_sample(const uint8_t *p, uint32_t pitch, uint32_t w, uint32_t h, struct agx_disp_sample *out);

/* DISPLAY.md 8 (058): dwmcore composes on a D3D11 device of the adapter that owns the output (CD3DDevice::CreateD3D11Device, D3D11CreateDevice on that adapter). After 61 failed frames it fails fast
 * with 0x889800b0 (0x889800b1..b4 for Intel, AMD, NVIDIA, Qualcomm). d3d11.dll gets a D3D11 device on agxkmd only through its built-in D3D11On12, and only when dxgkrnl refuses the DX11 name query,
 * i.e. when the DX11 slot of UserModeDriverName is empty or the two characters "<>" (D3D11-PATH.md, "Why d3d11 rejects agxkmd"); a file name there (agxumd.dll has no OpenAdapter10_2) is
 * DXGI_ERROR_UNSUPPORTED. UserModeDriverName is a REG_MULTI_SZ split by position, index = KMTUMDVERSION (DX9 0, DX10 1, DX11 2, DX12 3); an empty string keeps its position.
 * agx_disp_msz_slot: the span of string idx in msz (n UTF-16 units, the value as read; a missing final terminator is tolerated): *off / *len, 0 / 0 when the value has fewer strings.
 * agx_disp_dx11_on12: 1 when the DX11 slot lets d3d11.dll fall back to D3D11On12 (empty, "<>" or no such slot), 0 when it names a file. */
#define AGX_UMD_SLOT_DX10 1u
#define AGX_UMD_SLOT_DX11 2u
void agx_disp_msz_slot(const uint16_t *msz, size_t n, unsigned idx, size_t *off, size_t *len);
_Bool agx_disp_dx11_on12(const uint16_t *msz, size_t n);
/* agx_disp_dwm_fl_probe (D3D11-PATH.md "DWM"): 1 when the DX10 slot names a file.  dwmcore asks dxgi CheckInterfaceSupport(ID3D10Device1), which needs a UMD name in the DX10 slot (or a later one) and a FL 10_1
 * D3D11CreateDevice that d3d11.dll serves only through a DX11 or DX10 UMD (never D3D11On12); without it DWM asks for FL 10_0 at most and the D3D11On12 fallback of the "<>" DX11 slot is never tried. */
_Bool agx_disp_dwm_fl_probe(const uint16_t *msz, size_t n);

/* the research notes Q3 (140): DxgkDdiDescribeAllocation's answer for a 2-D target. dxgkrnl's DXGDEVICE::SetDisplayMode (28000 0x29f858) refuses the primary when Width / Height differ from the source
 * mode, when RefreshRate.Denominator is 0 (line 0x1bf7; for DWM the rate must also be within tolerance of the mode's vsync, line 0x1c16), when Rotation is neither left as passed in nor the mode's
 * (line 0x1bd6: the glue leaves it as dxgkrnl passed it) and when PrivateDriverFormatAttribute differs from the mode's (line 0x1be2: ours is always 0). So on a display adapter (disp_on) a target
 * carries the committed source mode's refresh mode_hz / 1, single-sampled (count 0, quality 0), attribute 0. Without a display (or mode_hz 0) the refresh stays 0 / 0 as before (nothing is scanned out).
 * fmt: the D3DDDIFORMAT of the stored byte order (dxgkrnl compares it with the source mode, A8R8G8B8 = X8R8G8B8 for that check): BGRA8 / BGRA8 sRGB 21 (A8R8G8B8), BGRX8 22 (X8R8G8B8), other 32
 * (A8B8G8R8: RGBA8, bytes R G B A in memory). */
#define AGX_D3DFMT_A8R8G8B8 21u
#define AGX_D3DFMT_X8R8G8B8 22u
#define AGX_D3DFMT_A8B8G8R8 32u
struct agx_disp_describe {
    uint32_t width, height, fmt;
    uint32_t ms_count, ms_quality;
    uint32_t rr_num, rr_den;
    uint32_t pdfa;
};
void agx_disp_describe_target(struct agx_disp_describe *o, const struct agx_m2_alloc *d, _Bool disp_on, uint32_t mode_hz);

/* 140b: DxgkDdiPresent's allocation list. DXGKARG_PRESENT.pAllocationList is a union (d3dkmddi.h): a context WITHOUT GPU VA (our CDD context, DisableGdiContextGpuVa) gets DXGK_ALLOCATIONLIST
 * entries (0x18 bytes: hDeviceSpecificAllocation +0, {WriteOperation:1, SegmentId:5} +8, PhysicalAddress +0x10), a GPU-VA context (every application context: CreateContextVirtual,
 * DXGCONTEXT+0x1b2 m_bUseGpuVa, passed to us as DXGK_CREATECONTEXTFLAGS.VirtualAddressing) gets DXGK_PRESENTALLOCATIONINFO entries (0x20 bytes: hDeviceSpecificAllocation +0,
 * AllocationVirtualAddress +8, PhysicalAddress +0x10, SegmentId (WORD) +0x18). dxgkrnl 28000 DXGCONTEXT::SubmitPresent (0x2eeb98) builds a flip's list on its stack: entry 1 (the source) =
 * {source handle, GPU VA, PhysicalAddress ~0 under dxgmms2, segment 0xffff}, entries 0 and 2 zero. Read with the legacy stride, entry 2's "handle" is the source's PhysicalAddress ~0: the 0x3B of 140.
 * Entry index: DXGK_PRESENT_SOURCE_INDEX 1, DXGK_PRESENT_DESTINATION_INDEX 2. pa_known is 0 for ~0 (no physical address: dxgmms2's GPU-VA lists). */
#define AGX_PRESENT_LIST_STRIDE 0x18u
#define AGX_PRESENT_INFO_STRIDE 0x20u
#define AGX_PRESENT_INDEX_SOURCE 1u
#define AGX_PRESENT_INDEX_DEST 2u
struct agx_disp_present_ent {
    const void *hdev;  /* hDeviceSpecificAllocation (OpenAllocation's per-device handle) or NULL */
    uint64_t va;       /* GPU-VA list only, else 0 */
    uint64_t pa;
    uint32_t seg;
    _Bool pa_known;
};
void agx_disp_present_entry(const void *list, _Bool gpuva, unsigned index, struct agx_disp_present_ent *e);

/* 140b: what DxgkDdiPresent does with one call. Flip (FlipOnVSyncMmIo): no DMA work, dxgkrnl's scheduler calls SetVidPnSourceAddress itself; the source must be one of our 2-D targets
 * (src_target: OpenAllocation's description kind 1, AGX_ALLOC_KIND_TARGET), else the flip is refused with an error (never guessed). Blt: the CPU copy (the CDD's 2A blts) needs both
 * descriptions and both physical addresses. Anything else (colour fill, a flip without a list) is skipped: nothing written, logged. */
enum agx_disp_present_act {
    AGX_PRESENT_ACT_BLT,     /* copy by the CPU */
    AGX_PRESENT_ACT_FLIP,    /* success, no DMA work */
    AGX_PRESENT_ACT_SKIP,    /* success, not executed (the old answer for what is not a blt) */
    AGX_PRESENT_ACT_REFUSE,  /* an error: STATUS_INVALID_PARAMETER */
};
enum agx_disp_present_act agx_disp_present_plan(_Bool blt, _Bool flip, _Bool has_list, _Bool src_desc, _Bool src_target, _Bool dst_desc, _Bool src_pa, _Bool dst_pa, const char **why);

/* MPO3.md: DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3 with one plane (no hardware overlays: MaxOverlayPlanes 1, no MPO caps DDI). dxgkrnl 28000 sends every MMIO flip
 * through it once it is registered (DXGADAPTER::ReadConfig sets adapter+0xcb9 = VIDSCH_GLOBAL+0xa4) and disables planes through it (ADAPTER_DISPLAY::DisableMPOPlanes, no NULL check).
 * One plane as the glue read it from DXGK_MULTIPLANE_OVERLAY_PLANE3 (ppContextData[0] for the allocation): */
struct agx_mpo3_plane {
    uint32_t layer;          /* LayerIndex */
    _Bool enabled;           /* InputFlags.Enabled */
    const void *h;           /* ppContextData[0]->hAllocation, NULL without context data */
    uint32_t seg;            /* ppContextData[0]->SegmentId */
    int64_t addr;            /* ppContextData[0]->SegmentAddress */
    uint64_t pid;            /* PresentId */
    uint32_t in_flags;       /* InputFlags.Value */
};
enum agx_mpo3_kind {
    AGX_MPO3_NONE = 0,       /* plane 0 is not in the call (only other, disabled planes): nothing is latched */
    AGX_MPO3_FLIP = 1,       /* plane 0 enabled with an allocation: exactly what SetVidPnSourceAddress(h, seg, addr) latches */
    AGX_MPO3_NULL = 2,       /* plane 0 disabled, or enabled without an allocation: the NULL flip (DISPLAY.md 19, boot framebuffer first) */
};
struct agx_mpo3_pick {
    enum agx_mpo3_kind kind;
    const void *h;
    uint32_t seg;
    int64_t addr;            /* FLIP: the plane's address; NULL: 0 */
    uint64_t pid;
    uint32_t in_flags;
    uint32_t idx;            /* the index of plane 0 in the call (FLIP / NULL) */
};
/* AGX_OK with *out; AGX_EINVAL (*why) for an enabled plane other than layer 0, a layer >= max_planes, layer 0 twice, n above max_planes + 8 or a NULL plane pointer: the DDI answers
 * STATUS_INVALID_PARAMETER and latches nothing. Disabled planes other than 0 are accepted and ignored (DisableMPOPlanes walks every plane below MaxOverlayPlanes). */
agx_status agx_disp_mpo3_pick(const struct agx_mpo3_plane *const *p, uint32_t n, uint32_t max_planes, struct agx_mpo3_pick *out, const char **why);

#endif
