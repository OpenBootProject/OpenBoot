// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GPU framebuffer compression (Apple M5 Pro, AGX G17X): decoder and encoder for the lossless compressed storage of render targets and 2-D textures.
 * Format (verified by openboot-windows-drivers/tools/agxcap/agxfb.py on 265 of 267 capture textures; this file is a C port,
 * host-tested against agxfb.py pixel for pixel, openboot-windows-drivers/tests/agxkmd_host/fbc_corpus.c). Pure code: integer only, no allocation, no libc, bounded stack (about 1.2 KiB).
 *
 *   geometry   16x16-pixel tiles of 8 subtiles of 8x4 pixels; subtile k = Morton pixels 32k..32k+31 of the tile. The data plane is Mesa's GPU-tiled layout
 *              (64x64 px tiles for 4 B/px, 128x128 1 B, 128x64 2 B, 64x32 8 B, 32x32 16 B; smaller surfaces: power-of-two Morton), 16x16 tile = 256*bpp
 *              contiguous bytes. The tag plane follows the data plane: one tag byte per subtile = the record's size - 1 (see rec_size).
 *   record     size 0 (tag 0) empty, size == bpp solid (one pixel), size == 32*bpp raw (Morton pixels), else compressed (decode_rec).
 *   plain      an uncompressed surface has no tag plane: every pixel at its Morton offset (agx_fbc_plain_off).
 * A malformed input (buffer shorter than the layout, tag plane too short, a record beyond the data plane) is refused with AGX_EINVAL before any byte past a
 * buffer is read; a compressed record whose bit stream runs past its own size is counted in stats.unknown and its 32 pixels get the marker pixel. */
#ifndef AGX_FBC_H
#define AGX_FBC_H

#include <stddef.h>
#include <stdint.h>
#include "agx.h"

enum agx_fbc_fmt {
    AGX_FBC_R8 = 0, AGX_FBC_RG8, AGX_FBC_RGBA8, AGX_FBC_BGRA8, AGX_FBC_SRGBA8, AGX_FBC_STENCIL8,
    AGX_FBC_R16F, AGX_FBC_R16U, AGX_FBC_RG16F, AGX_FBC_RGBA16F, AGX_FBC_RGBA16U,
    AGX_FBC_R32F, AGX_FBC_DEPTH32F, AGX_FBC_RGBA32F, AGX_FBC_RGB10A2,
    AGX_FBC_NFMT
};

struct agx_fbc_surf {
    uint32_t w, h;
    uint8_t fmt, bpp, nch, compressed;
    uint32_t tw, th, awidth;       /* data-plane tile size in pixels and the aligned row length */
    uint32_t mw, mh;               /* tag-plane tiles (power of two), 16 B/px: mh counts 16x8 metadata tiles */
    uint32_t ntx, nty;             /* 16x16 compression tiles over the image */
    uint32_t data_bytes;           /* data plane, rounded to 128 (with the mip chain when levels > 1) */
    uint32_t tag_bytes;            /* tag plane, rounded to 128; 0 for a plain surface */
};

struct agx_fbc_stats {
    uint32_t empty, solid, raw, comp, unknown;
};

/* MTLPixelFormat code (70 rgba8, 80 bgra8, 10 r8, ...) of the formats the agxfb.py corpus uses -> enum, or -1 */
int agx_fbc_fmt_from_mtl(unsigned code);
unsigned agx_fbc_bpp(unsigned fmt);
/* name for logs: "rgba8", ... */
const char *agx_fbc_fmt_name(unsigned fmt);

/* Geometry. levels >= 1 (a mipmapped texture puts the tag plane after the whole chain). compressed = 0: plain surface, no tag plane. AGX_EINVAL for a size outside
 * 1..16384, an unknown format, or a layout above 2^31 bytes. */
agx_status agx_fbc_layout(struct agx_fbc_surf *s, uint32_t w, uint32_t h, unsigned fmt, unsigned levels, unsigned compressed);
/* byte offset of pixel (x, y) in the data plane (level 0), the Morton twiddle of the surface's tiles */
uint64_t agx_fbc_plain_off(const struct agx_fbc_surf *s, uint32_t x, uint32_t y);
/* record size in bytes of a tag byte at this bytes-per-pixel (0 = empty subtile) */
unsigned agx_fbc_rec_size(unsigned bpp, unsigned tag);

/* storage -> linear texels (rows of w*bpp bytes, out_len >= w*h*bpp). tags is the tag plane (tag_len >= s->tag_bytes) or NULL for a plain surface.
 * data_len >= s->data_bytes. stats may be NULL. */
agx_status agx_fbc_decode(const struct agx_fbc_surf *s, const uint8_t *data, size_t data_len, const uint8_t *tags, size_t tag_len, uint8_t *out, size_t out_len,
                          struct agx_fbc_stats *stats);
/* One band of the decode: the 16-row tile row ty (rows 16*ty .. min(h, 16*ty+16)-1) into out as rows of w*bpp bytes (out_len >= w * rows * bpp). A plain surface is decoded the same way.
 * Record counts are ADDED to *stats (the caller zeroes it). The bands of ty = 0 .. (h+15)/16-1 together are exactly agx_fbc_decode's image. */
agx_status agx_fbc_decode_band(const struct agx_fbc_surf *s, const uint8_t *data, size_t data_len, const uint8_t *tags, size_t tag_len, uint32_t ty, uint8_t *out, size_t out_len,
                               struct agx_fbc_stats *stats);
/* Encoder: linear texels (w*h*bpp bytes) -> storage as a valid compressed surface. The tag plane is first filled with the raw tag of the format (the driver's pre-fill),
 * then every subtile gets a solid record when its 32 pixels are equal and solid_ok != 0, else a raw record. Pixels outside the image repeat the edge pixel. The data
 * plane is zeroed first. data_len >= s->data_bytes, tag_len >= s->tag_bytes. */
agx_status agx_fbc_encode(const struct agx_fbc_surf *s, const uint8_t *img, size_t img_len, int solid_ok, uint8_t *data, size_t data_len, uint8_t *tags, size_t tag_len);
/* every subtile solid, one pixel of bpp bytes (px) */
agx_status agx_fbc_fill_solid(const struct agx_fbc_surf *s, const uint8_t *px, uint8_t *data, size_t data_len, uint8_t *tags, size_t tag_len);
/* every subtile a raw record of one pixel colour (raw tags: the state replaceRegion / the driver's pre-fill leaves) */
agx_status agx_fbc_fill_raw(const struct agx_fbc_surf *s, const uint8_t *px, uint8_t *data, size_t data_len, uint8_t *tags, size_t tag_len);
/* plain surface from linear texels / one colour: every pixel at its Morton offset (the data plane is zeroed first) */
agx_status agx_fbc_encode_plain(const struct agx_fbc_surf *s, const uint8_t *img, size_t img_len, uint8_t *data, size_t data_len);
agx_status agx_fbc_fill_plain(const struct agx_fbc_surf *s, const uint8_t *px, uint8_t *data, size_t data_len);

/* linear texels of the format -> RGBA8 for viewing and comparing (floats clamped to 0..1 and rounded, one-channel formats as grey, bgra8 swapped to rgba);
 * rgba_len >= w*h*4. */
agx_status agx_fbc_to_rgba8(unsigned fmt, const uint8_t *img, size_t img_len, uint32_t w, uint32_t h, uint8_t *rgba, size_t rgba_len);

#endif
