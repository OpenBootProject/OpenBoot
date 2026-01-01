// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_fmt.h - one record per DXGI format (GLOBALGEN.md 3.1 / 5.1 item 1).  Portable C, no Windows header.
 * Phase 1 uses the memory columns (element / block bytes, block size, class, alpha, typeless family) and the CPU clear pack; the hardware columns (texture code, swizzle, tile word) come in phase 2.
 * Sizes are the DXGI specification's: bytes per element, or per block for BC formats. */
#ifndef AGXUMD_FMT_H
#define AGXUMD_FMT_H

#include <stdint.h>

enum {
    AGX_FMTC_COLOUR = 0,
    AGX_FMTC_DEPTH,           /* D32_FLOAT, D16_UNORM */
    AGX_FMTC_DEPTH_STENCIL,   /* D32_FLOAT_S8X24_UINT, D24_UNORM_S8_UINT */
    AGX_FMTC_BLOCK,           /* BC1 .. BC7 */
    AGX_FMTC_VIDEO            /* planar / video formats: agx_fmt_get returns NULL for them (refused, as before) */
};

/* how agx_fmt_pack_rgba writes one element */
enum {
    AGX_FMTP_NONE = 0,        /* not packable on the CPU (sRGB, SNORM, packed bit fields, depth, block, typeless): the clear is skipped and logged */
    AGX_FMTP_UNORM8,
    AGX_FMTP_FLOAT16,
    AGX_FMTP_FLOAT32,
    AGX_FMTP_UINT8,
    AGX_FMTP_UINT16,
    AGX_FMTP_UINT32,
    AGX_FMTP_SRGB8            /* SRGBCLR: RGB channels linear -> sRGB UNORM8, alpha linear UNORM8; only agx_d11_clear_memonly picks it (rows 29 / 91 / 93 stay NONE) */
};

typedef struct agx_fmt {
    uint32_t dxgi;            /* DXGI_FORMAT_* number */
    const char *name;
    uint8_t  bytes;           /* bytes per element, or per block for BC */
    uint8_t  bw, bh;          /* block size in texels (1, 1 for non-BC; 2, 1 for the packed 4:2:2 R8G8_B8G8 / G8R8_G8B8) */
    uint8_t  cls;             /* AGX_FMTC_* */
    uint8_t  has_alpha;       /* 0 for the formats with no alpha channel: *X8, R* / RG*, R11G11B10, R9G9B9E5, depth, BC4 / 5 / 6H */
    uint8_t  typeless;        /* 1 for *_TYPELESS */
    uint8_t  pack;            /* AGX_FMTP_* */
    uint8_t  nch;             /* channels written by the CPU clear pack (1..4) */
    uint8_t  bgr;             /* pack: channel 0 / 2 are swapped (B8G8R8A8 / B8G8R8X8) */
    uint32_t family;          /* the TYPELESS dxgi of its family (R8G8B8A8_TYPELESS for 27..32), itself for typeless and for formats with no typeless sibling */
} agx_fmt;

/* NULL only for UNKNOWN / out of range / R1_UNORM / the planar video formats */
extern int agx_fmt_yuy2_on;                          /* YUY2FMT: nonzero makes agx_fmt_get(107) answer */
const agx_fmt *agx_fmt_get(uint32_t dxgi);

/* bytes of one row of `w` texels / rows of `h` texels of the format (block rows for BC) */
uint32_t agx_fmt_row_bytes(const agx_fmt *f, uint32_t w);
uint32_t agx_fmt_rows(const agx_fmt *f, uint32_t h);

/* CPU clear: packs rgba (ClearRenderTargetView order R G B A) into one element of the format (f->bytes bytes at out).  Returns f->bytes, or 0 when the format has no trivial pack.
 * UINT formats take the float values as integers (the clear value of a UINT view is its integer value), clamped to the channel range. */
uint32_t agx_fmt_pack_rgba(const agx_fmt *f, const float rgba[4], uint8_t *out);

#endif /* AGXUMD_FMT_H */
