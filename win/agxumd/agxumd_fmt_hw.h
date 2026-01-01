// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_fmt_hw.h - the hardware columns of agx_fmt (GG2SPEC C.1): texture code, component count and read swizzle per DXGI format.
 * Portable C.  The rows are generated (gen_fmt_hw.py, from Apple's TextureFormatTable dump).  They live next to agx_fmt instead of inside it, so that the UMD binary does not change
 * until the round that wires them in (GG2C3); then the columns can move into agx_fmt by a one-line change of the generator. */
#ifndef AGXUMD_FMT_HW_H
#define AGXUMD_FMT_HW_H

#include <stdint.h>

#define AGX_SWZ_R 0u              /* values of enum agx3_swizzle3 (agx3_desc_pack.h) */
#define AGX_SWZ_G 1u
#define AGX_SWZ_B 2u
#define AGX_SWZ_A 3u
#define AGX_SWZ_ONE 4u
#define AGX_SWZ_ZERO 5u

typedef struct agx_fmt_hw {
    uint32_t dxgi;
    const char *name;
    uint16_t texcode;         /* (channels & 3) << 8 | type << 5 | channels >> 2: the descriptor's format_hi << 8 | format_lo */
    uint8_t  ncomp;
    uint8_t  valid;           /* 0: typeless / no hardware code (agx_fmt_hw_get returns NULL) */
    uint8_t  src;             /* 0 = a row of Apple's table, 1 = derived by the C.1 / C.4 rule (BGRX, depth / stencil plane views) */
    uint8_t  swz[4];          /* read swizzle of the view, AGX_SWZ_* per output channel */
    uint8_t  srgb;            /* the sRGB bit of the descriptor */
    uint8_t  rt_w8;           /* GG3R R.3: the tile-buffer (PBE) pixel format of the render column (tft w8): unorm8 3, snorm8 2, uint8 5, f16 0xc, f32 0x11, rgb10a2 0x13, rg11b10f 0x15 ...; 0 = not renderable */
    uint8_t  bytes;           /* GG3R R.3: bytes per pixel of the format (tft w12 >> 8) */
} agx_fmt_hw;

/* NULL when the format has no hardware texture code (typeless, R32G32B32, 4:2:2, XR_BIAS, unknown) */
const agx_fmt_hw *agx_fmt_hw_get(uint32_t dxgi);
/* every generated row, valid or not (tests) */
unsigned agx_fmt_hw_count(void);
const agx_fmt_hw *agx_fmt_hw_row(unsigned i);

#endif /* AGXUMD_FMT_HW_H */
