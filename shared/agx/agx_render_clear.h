// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Built clear pass (gate 10, render-recipe-report.md 2026-11-20): the user-side objects of a macOS RGBA8 colour clear (load Clear, store Store,
 * 1 sample, compressed target) written from formulas of (width, height, clear colour) instead of copied from a capture.
 *
 * What macOS does for such a clear (capture round 2, r2_clrsz_* / r2_clrfmt_*): the VDM control stream of the TA runs two driver kernels
 * (two 0x4000002e program commands + 0x69c40000 launches of ceil(W/32)*ceil(H/32) and twice that many groups): the first writes the tag
 * plane (one byte 0x03 per 128 storage bytes), the second the 32-byte solid-colour header of every 1 KiB block of the storage. The 3D job
 * has no background program and end-of-tile programs that load zero descriptors. Nothing else of the 64x64 target is written.
 *
 * The builder works IN PLACE on a writable copy of a replay container (openboot-windows-drivers/tools/agxcap/gen_replay.py, AGXRPL01) of such a clear: the container
 * supplies the layout (one segment per pass allocation with its GPU VA, the relocation sites for a rebase) and the two device-level blobs
 * the programs need, the USC shader heap (driver kernels and end-of-tile shader) and the driver constant table. Every other byte (user block,
 * VDM stream, state records, descriptor pool, attachment descriptors, the six ESL programs, scissor entry) is zeroed and rewritten here.
 * The result replays through agx_rnd_replay like a captured container. Pure code, no hardware. */
#ifndef AGX_RENDER_CLEAR_H
#define AGX_RENDER_CLEAR_H

#include <stddef.h>
#include <stdint.h>
#include "agx_render.h"

struct agx_clr_params {
    uint32_t w, h;    /* target size in pixels, 16..16384 */
    uint32_t rgba8;   /* clear colour, packed R | G << 8 | B << 16 | A << 24 (r2 scenes: 0x44332211) */
    uint32_t passid;  /* user block +0x810 (a per-pass id; every scene has another value) */
    uint32_t flag247; /* user block byte +0x247: 1 in every scene up to 100x100 (16 tiles of 32x32), 0 from 255x255 (64 tiles); 2 = that rule */
    uint32_t eot;     /* 1 = end-of-tile programs named in the user block (+0x398 / +0x3a8 / +0x710 / +0x720) as macOS, 0 = left 0 */
    uint64_t bg_shader; /* shader VA of the two (unreferenced) tile background programs: the pipeline heap + 0x140 of the capture; 0 = keep the template */
    uint32_t rt_off;  /* offset of the storage inside the render-target segment (0; 0x5000 in r2_clrsz_31x31) */
    uint32_t uncomp;  /* 1 = the attachment descriptors in the uncompressed form (texture word 1 bit 29, word 2 bit 63 and the tag plane word clear; knob FBC_UNCOMP bit 0, fb-compress-report.md section 6) */
    uint32_t stream;  /* VDM stream: 0 = as macOS, 1 = the 8 state pairs + terminator (no launches), 2 = terminator only (a bisect for a TA that never starts) */
};

/* Where the device blobs keep what the programs load (offsets from the blob's own VA, read from the source container's programs). */
struct agx_clr_blob {
    uint64_t heap, drv;              /* VAs of the USC heap and the driver table segment */
    uint32_t k1, k2, eot;            /* heap offsets: tag-plane kernel, storage kernel, end-of-tile shader */
    uint32_t t1, t2, tbg;            /* driver table offsets loaded by kernel 1, kernel 2 and the background programs */
    uint32_t teot;                   /* driver table offset loaded by the end-of-tile programs (0x360 in r2, 0x420 in r_clear) */
    uint32_t j1, j2;                 /* heap offsets of the jumps that close the two launch programs (0xcb00 / 0xd400 in r2) */
};

struct agx_clr_info {
    uint64_t rt, tag, d0;            /* storage, tag plane and descriptor-pool VAs as written */
    uint32_t tiles32, bw, bh;        /* launch size and 16x16 block counts */
    uint32_t tag_bytes;              /* tag bytes the clear writes (pixels / 32 of the padded size) */
};

/* Derived sizes (exported for the tests): pad(x) = 32 for x <= 32, else x rounded up to 64 */
uint32_t agx_clr_pad(uint32_t x);
/* IEEE-754 single of k / 255 for k = 0..255, integer arithmetic, round to nearest even (Metal's unorm8 -> float) */
uint32_t agx_clr_unorm8_f32(uint32_t k);

/* Read the blob offsets out of the source container's own programs (before agx_clr_build zeroes them). AGX_EINVAL if the container is not
 * a fast-clear pass (no D2 / D3 roles, or the programs do not decode). */
agx_status agx_clr_blob_get(const uint8_t *img, size_t len, struct agx_clr_blob *b);
/* Rewrite the pass objects of the container in place (see above). AGX_EINVAL on a container without the roles, sizes out of range, or a
 * target that does not fit the render-target segment. */
agx_status agx_clr_build(uint8_t *img, size_t len, const struct agx_clr_params *p, const struct agx_clr_blob *b, struct agx_clr_info *info);

#endif
