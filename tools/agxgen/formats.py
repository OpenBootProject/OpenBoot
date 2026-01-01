#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen render-target formats: texture-state codes, bytes per pixel, tag-plane pre-fill and the allocation size of a compressed render target.

Ported from tools/agx3asm/texfmt.py (FMT table, `build_state`: 44 captured states byte for byte, reference 5.9) and reference 6.1-6.3.  Status: P for the rows with a capture
(named in texfmt.py), I for the rows built by the same rules.  Only what a render target needs is here; the M2 builder uses rgba8 (r2_t0, r_tri).

    FORMATS[name]            scenedesc format name -> Format(bpp, code, rswz, wswz, srgb, tag_fill)
    rt_layout(fmt, w, h)     -> (data bytes, tag-plane bytes, allocation bytes)       compressed render target, tiles of 64x64 at 4 B/px (reference 6.1)
"""
import collections

try:
    from . import fbc
except ImportError:
    import fbc

Format = collections.namedtuple('Format', 'bpp code rswz wswz srgb tag_fill')

# code = byte1 | (byte0 >> 6) << 8 of texture word 0; rswz = read swizzle (12 bits, 3 per channel: 0 R 1 G 2 B 3 A 4 one 5 zero), wswz = write swizzle (8 bits, 2 per channel).
# tag_fill = the raw tag the driver pre-fills a compressed render target with (reference 6.3: 0x1f 1 B, 0x3f 2 B, 0x7f 4 B, 0xff 8 and 16 B)
FORMATS = {
    'rgba8_unorm':      Format(4, 0x00a, 0x688, 0xe4, False, 0x7f),
    'rgba8_unorm_srgb': Format(4, 0x00a, 0x688, 0xe4, True, 0x7f),
    'bgra8_unorm':      Format(4, 0x00a, 0x60a, 0xc6, False, 0x7f),
    'r8_unorm':         Format(1, 0x000, 0x968, 0x00, False, 0x1f),
    'rg8_unorm':        Format(2, 0x202, 0x948, 0x04, False, 0x3f),
    'r16_float':        Format(2, 0x182, 0x968, 0x00, False, 0x3f),
    'rgba16_float':     Format(8, 0x28c, 0x688, 0xe4, False, 0xff),
    'r32_float':        Format(4, 0x188, 0x968, 0x00, False, 0x7f),
    'rgba32_float':     Format(16, 0x08e, 0x688, 0xe4, False, 0xff),
    'rg16_float':       Format(4, 0x388, 0x948, 0x04, False, 0x7f),
    'rgba16_unorm':     Format(8, 0x20c, 0x688, 0xe4, False, 0xff),
    'r16_unorm':        Format(2, 0x102, 0x968, 0x00, False, 0x3f),
    'r32_uint':         Format(4, 0x148, 0x968, 0x00, False, 0x7f),
    'rg16_unorm':       Format(4, 0x308, 0x948, 0x04, False, 0x7f),
    'rgba32_sint':      Format(16, 0x06e, 0x688, 0xe4, False, 0xff),
    'rgba8_snorm':      Format(4, 0x02a, 0x688, 0xe4, False, 0x7f),
    'rgba8_uint':       Format(4, 0x04a, 0x688, 0xe4, False, 0x7f),
    'rgb10a2_unorm':    Format(4, 0x209, 0x688, 0xe4, False, 0x7f),
    'rg11b10_float':    Format(4, 0x189, 0x888, 0xe4, False, 0x7f),
    # depth planes (reference 5.6, 6.1): 4 bytes per pixel like rgba8, tag plane pre-filled 0x7f; no texture state (code 0 is a placeholder, a depth plane has no read / write state)
    'depth32_float':    Format(4, 0x000, 0x000, 0x00, False, 0x7f),
    'depth16_unorm':    Format(2, 0x000, 0x000, 0x00, False, 0x3f),     # M3c: 2 bytes per pixel, tag plane pre-filled 0x3f (r_dep_d16)
    'stencil8':         Format(1, 0x000, 0x000, 0x00, False, 0x1f),     # M3c: 1 byte per pixel, raw tag 0x1f (r_dep_s8, r3_st_s8_store)
}
DEPTH_NAMES = ('depth32_float', 'depth32_float_stencil8', 'depth16_unorm', 'stencil8')


def zls_layout(fmt, w, h):
    """(depth data bytes, depth tag bytes, stencil offset or None, stencil data bytes, stencil tag bytes, allocation bytes) of the depth(-stencil) allocation.  depth32f: the plane of a 4-byte
    colour target.  depth32f_stencil8: the stencil plane follows the rounded depth allocation (CAP: depth + tag 0x4080 -> stencil data at 0x8000, tag at 0x9000 for 64x64, total 0xc000);
    stencil data = whole 64x64 tiles of 1 byte (H: only 64x64 is in the corpus), tag = data / 32 rounded up to 128.
    M3c: depth16_unorm = the plane of a 2-byte target (data 0x2000 + tag 0x80 at 64x64); stencil8 alone = the stencil plane at offset 0 (depth data / tag 0), data 0x1000 + tag 0x80 at 64x64"""
    if fmt == 'depth16_unorm':
        dd, dt, da = rt_layout('depth16_unorm', w, h)
        return dd, dt, None, 0, 0, da
    if fmt == 'stencil8':
        sd, st, sa = rt_layout('stencil8', w, h)
        return 0, 0, 0, sd, st, sa
    dd, dt, da = rt_layout('depth32_float', w, h)
    if fmt == 'depth32_float':
        return dd, dt, None, 0, 0, da
    so = da
    sd, st, _ = rt_layout('stencil8', w, h)         # M3c: the 1-byte plane is tiled 128x128 (r2_clrsz_dcs_1920x1080: tag at stencil + 0x21c000); equal to the old 64x64 rule below one tile
    return dd, dt, so, sd, st, up(so + sd + st, 0x4000)

# tile (pixels) of the GPU-tiled layout by bytes per pixel (reference 6.1)
TILE = {4: (64, 64), 1: (128, 128), 2: (128, 64), 8: (64, 32), 16: (32, 32)}


def up(x, a):
    return (x + a - 1) // a * a


# D1 attachment-set tile format word (+0x2d0 low byte, bit 8 = sRGB), one row per format of the corpus-3 clear scenes
TILE_FORMAT_WORD = {'rgba8_unorm': 0x83, 'bgra8_unorm': 0x83, 'rgba8_unorm_srgb': 0x183, 'r8_unorm': 0x23, 'rg8_unorm': 0x43, 'r16_float': 0x2c, 'r32_float': 0x31, 'rg16_float': 0x4c,
                    'rgb10a2_unorm': 0x93, 'rgba16_float': 0x8c, 'rgba16_unorm': 0x87, 'rgba32_float': 0x91,
                    'r16_unorm': 0x27, 'r32_uint': 0x2b, 'rg11b10_float': 0x75, 'rg16_unorm': 0x47, 'rgba32_sint': 0x8a, 'rgba8_snorm': 0x82, 'rgba8_uint': 0x85}
NCOMP = {'rgba8_unorm': 4, 'bgra8_unorm': 4, 'rgba8_unorm_srgb': 4, 'r8_unorm': 1, 'rg8_unorm': 2, 'r16_float': 1, 'r32_float': 1, 'rg16_float': 2, 'rgb10a2_unorm': 4, 'rgba16_float': 4,
         'rgba16_unorm': 4, 'rgba32_float': 4,
         'r16_unorm': 1, 'r32_uint': 1, 'rg11b10_float': 3, 'rg16_unorm': 2, 'rgba32_sint': 4, 'rgba8_snorm': 4, 'rgba8_uint': 4}
SUBRANGE_OFFSET = 0x5000          # kept for reference / tests: the SmallHeap offset of a block of 0x1000 bytes or more after no buffer
SUBRANGE_LIMIT = 0x4000


def rt_layout(fmt, w, h, compressed=True, lossy=False, layers=1):
    """(data bytes, tag-plane bytes, allocation bytes) of a compressed colour render target of one level, from the framebuffer codec's geometry (fbc.Layout: tiled when the level is at least one
    tile, else the next powers of two; the tag plane is one byte per 16x16 metadata tile pair, rounded up to 128).  Allocation = data + tag rounded up to 0x4000.  Checked against every
    captured allocation of corpus 3 (the clear scenes r2_clrsz_* / r2_clrfmt_*: data 0x1000 for 31x31 rgba8 and 64x64 r8, 0x2000 rg8 / r16f, 0x10000 + tag 0x100 for 64x64 rgba32f)"""
    f = FORMATS[fmt]
    L = fbc.Layout(w, h, f.bpp)
    if not compressed:                 # allowGPUOptimizedContents = NO: plain data, no tag plane (r3_fbc_off)
        return L.data, 0, up(L.data, 0x4000)
    if lossy:                          # rule lossy_target (H, r3_fbc_lossy): half the lossless data plane
        return L.data // 2, L.meta, up(L.data // 2 + L.meta, 0x4000)
    if layers > 1:                     # rule layered_target (H, r2_f_layered): the slices follow each other (slice stride = one level's data), then the tag planes of all slices (4 * 0x80)
        return L.data * layers, L.meta * layers, up(L.data * layers + L.meta * layers, 0x4000)
    return L.data, L.meta, up(L.data + L.meta, 0x4000)


def is_subrange(fmt, w, h, compressed=True):
    """H: a render target whose data plus tag plane is smaller than 16 KiB is a sub-range of the constants pool (+0x5000), not an allocation of its own (r2_clrsz_31x31, r_fmt_r8 / rg8 / r16f
    64x64, r_dep_d16 / s8: 0x1080 / 0x2080; every target of 0x4080 and more is its own allocation)"""
    d, t, a = rt_layout(fmt, w, h, compressed)
    return d + t < SUBRANGE_LIMIT


MS_FACTOR = {2: (1, 2), 4: (2, 2), 8: (4, 2)}        # samples -> (x, y) stretch of the stored surface


def ms_layout(fmt, w, h, samples):
    """(data bytes, tag bytes, segment bytes) of the private multisample surface of an MSAA pass: the surface is stored stretched (x * sx, y * sy) with the pixel-size tiles of fbc.Layout (4x: 2x2,
    2x: 1x2; 8x: 4x2 H), the tag plane sits right after the data (in the gap before the next pool), the container segment maps both rounded up to 0x4000 (g12_ms4: 0x10000 + 0x200 -> 0x14000)"""
    f = FORMATS[fmt]
    sx, sy = MS_FACTOR[samples]
    L = fbc.Layout(w * sx, h * sy, f.bpp)
    return L.data, L.meta, up(L.data + L.meta, 0x4000)
