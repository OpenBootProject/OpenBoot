// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Image-level verdict and log dumps on top of agx_fbc (pure code, no hardware): the expected-image file of a replay set (<name>.rgba), the pixel comparison, the
 * colour classes of the ASCII-art dump and the hex lines. The log formats are read back by openboot-windows-drivers/tools/agxcap/agxfb.py `fromlog` (console.log -> PNG).
 *
 * Expected-image file "AGXRGB01" (little endian), written by openboot-windows-drivers/tools/agxcap/gen_rgba.py from the capture's CPU-read reference of the render target:
 *   0x00 "AGXRGB01"  0x08 u32 version = 1  0x0c u32 w  0x10 u32 h  0x14 u32 format = 0 (RGBA8, rows of w*4 bytes)  0x18 u32 data_off = 0x20  0x1c u32 crc32 (zlib) of the pixels
 *   0x20 w*h*4 bytes.  File length = 0x20 + w*h*4.
 *
 * Log lines (the monitor prefixes each with "agxfw fbc "):
 *   planes <w> <h> <fmt name> <compressed 0|1> <data bytes> <tag bytes>
 *   legend <char> <RRGGBBAA hex> <pixel count>        one per colour class of the dumped image, most frequent first; '#' = every colour beyond the class table
 *   row <yy> <chars>                                  one character per pixel of row yy (the decoded image, cropped to the dump window at x0 y0)
 *   tags <offset hex> <hex bytes>   /   data <offset hex> <hex bytes>     the raw planes, 32 bytes per line */
#ifndef AGX_FBC_VIEW_H
#define AGX_FBC_VIEW_H

#include <stddef.h>
#include <stdint.h>
#include "agx.h"

#define AGX_RGBA_HDR 0x20u
#define AGX_FBV_MAXCLS 63u /* '.', a-z, A-Z, 0-9 (the most frequent colour is '.') */

struct agx_rgba {
    uint32_t w, h;
    const uint8_t *px; /* w*h*4 bytes inside the file image */
};
/* validate magic, version, format, sizes (w, h in 1..16384, length exact) and the crc; AGX_EINVAL on any mismatch, *r untouched */
agx_status agx_rgba_open(struct agx_rgba *r, const void *buf, size_t len);
/* write a file image (host tests, tools): AGX_EINVAL when out is too small; returns the length through *n */
agx_status agx_rgba_make(uint32_t w, uint32_t h, const uint8_t *px, uint8_t *out, size_t out_len, size_t *n);
uint32_t agx_fbv_crc32(uint32_t crc, const void *p, size_t n);

struct agx_fbv_res {
    uint32_t w, h;
    uint32_t equal, differ;          /* pixels equal to / different from the expectation (of w*h) */
    uint32_t first_x, first_y;       /* first differing pixel in raster order (valid when differ != 0) */
    uint32_t first_got, first_exp;   /* its RGBA8 words (R | G << 8 | B << 16 | A << 24) */
    uint32_t minx, miny, maxx, maxy; /* bounding box of the differing pixels */
    uint32_t size_mismatch;          /* 1: the got image and the expectation differ in size (nothing compared) */
};
/* compare two RGBA8 images; got_w x got_h against the expectation. A size mismatch is reported in res and counts every pixel of the expectation as different. */
void agx_fbv_compare(const uint8_t *got, uint32_t got_w, uint32_t got_h, const struct agx_rgba *exp, struct agx_fbv_res *res);

/* Confidence mask file "AGXMSK01" (openboot-windows-drivers/tools/agxgen refrast, Image.to_mask_file): 0x00 magic, 0x08 u32 w, 0x0c u32 h, 0x10 u32 0, 0x14 w*h bytes, one per pixel: 0 exact (must
 * equal), 1 edge (within one pixel of a triangle edge: counted, never required), 2 approx (every byte within AGX_FBV_APPROX codes: required), 3 undefined (skipped). */
#define AGX_MSK_HDR 0x14u
#define AGX_FBV_APPROX 2
agx_status agx_msk_open(const void *buf, size_t len, uint32_t w, uint32_t h); /* AGX_OK, or AGX_EINVAL (magic, size, w x h differ from the image) */
struct agx_fbv_mres {
    uint32_t n[4], bad[4];           /* pixels of class 0..3 / of them different from the expectation (for class 2: beyond AGX_FBV_APPROX codes in some byte) */
    uint32_t first_x, first_y;       /* first required pixel (class 0 or 2) that fails, raster order */
    uint32_t first_got, first_exp;
    uint32_t pass;                   /* 1: no class 0 / 2 pixel fails (and the sizes agree) */
    uint32_t size_mismatch;
};
/* mask == NULL: every pixel is class 0 (compare() semantics). The mask is trusted to be agx_msk_open-valid for the same w x h. */
void agx_fbv_compare_mask(const uint8_t *got, uint32_t got_w, uint32_t got_h, const struct agx_rgba *exp, const uint8_t *mask, struct agx_fbv_mres *res);

/* The same classes over a plane of little-endian 32-bit words (a depth32float plane, <name>.depth.bin vs the decoded target; a parallel work stream-fixes). Exact: word equal; approx:
 * within AGX_FBV_DEPTH_ULPS float32 steps (1e-5 at depth 1.0; no float arithmetic: EL2 has none); edge / undefined as above. pass / bad / first_* as agx_fbv_mres (first_got /
 * first_exp are the 32-bit words). No real depth mask has an approx pixel today (agxgen m4 / m4b / m5c: classes 0 and 1 only). */
#define AGX_FBV_DEPTH_ULPS 84u
void agx_fbv_compare_mask_w32(const uint8_t *got, const uint8_t *exp, uint32_t w, uint32_t h, const uint8_t *mask, struct agx_fbv_mres *res);

/* Colour classes of a window x0,y0,cw,ch of an RGBA8 image: up to AGX_FBV_MAXCLS distinct colours, most frequent first (ties: first seen first). Returns the number of
 * classes; pixels of any further colour count into the class '#' (count in *other). */
struct agx_fbv_cls {
    uint32_t rgba, count;
    char ch;
};
unsigned agx_fbv_classes(const uint8_t *img, uint32_t w, uint32_t h, uint32_t x0, uint32_t y0, uint32_t cw, uint32_t ch, struct agx_fbv_cls *cls, uint32_t *other);
/* characters of row y (cw of them, no terminator) of the window */
void agx_fbv_row(const uint8_t *img, uint32_t w, uint32_t y, uint32_t x0, uint32_t cw, const struct agx_fbv_cls *cls, unsigned ncls, char *out);
/* lowercase hex of n bytes, 2n characters, no terminator */
void agx_fbv_hex(const uint8_t *p, size_t n, char *out);
uint32_t agx_fbv_px(const uint8_t *img, uint32_t w, uint32_t x, uint32_t y);

#endif
