/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* `agxfw render 16..18` family (AGX_FBC=1; actions 12..15 belong to the triangle branch: verdict / unmap / hex of a buffer / poke, so the action field is ctl & 0xff here, was 4 bits.
 * The sub-command is action - 16, knob ids stay ctl >> 8: `render 16` = verdict, `render 17` = load, `render 18` = pre-fill; fbdec branch had 14 / 0x1e / 0x2e): the image-level verdict of a replayed render target (decoder: shared/agx/agx_fbc.h) and the uncompressed-target helpers
 * (agx_fbc_rt.h). Pure parts live in the core; this file is the monitor glue (stick read of <name>.rgba, knobs, log lines).
 *
 *   render 17 <id>      load the expected image /agxreplay/<name>.rgba (AGXRGB01, agx_fbc_view.h) of container / set <id> into the EL2 pool; 0 drops it.
 *                       Ids 1..5 are the agx_rplfile.h containers (name = container name); 6..8 are the triangle sets tri_t0, tri_2tri, tri_2pso (names of their .exp files).
 *   render 16 <flags>   (sub 0) after a replay stage C: decode the replayed render target and judge it as an IMAGE against the loaded expectation.
 *                       flags: bit 0 verdict line ("of W x H pixels: N equal, M differ, first differing pixel (x,y) got/expected"), bit 1 ASCII-art rows of the decoded image
 *                       (one character per pixel by colour class, legend first), bit 2 the tag plane as hex lines, bit 3 the data plane as hex lines (16 KiB for 64x64: 512 lines),
 *                       bit 4 decode as plain Morton (uncompressed target) instead of compressed, bit 5 do both interpretations; bits 8..15 / 16..23 = window origin x / y in
 *                       units of 8 pixels (the ASCII window is at most 64x64), bits 24..31 = format + 1 (0 = rgba8; see enum agx_fbc_fmt). flags 0 = 1. Without bit 4 / 5 the
 *                       interpretation follows the FBC_UNCOMP knob (bit 0 set = plain).
 *   render 18 <arg>     pre-fill the staged render target in a valid state: bits 0..2 mode (1 all solid, 2 all raw, 3 plain Morton, 4 back to the sentinel pre-fill), bit 3 = the
 *                       colour is arg >> 32 (RGBA8, R lowest byte), else the CLR_RGBA knob. RGBA8 targets, RT_W x RT_H from the knobs.
 * Log lines read by openboot-windows-drivers/tools/agxcap/agxfb.py `fromlog` are documented in agx_fbc_view.h. */
#ifndef AGX_FBC_CMD_H
#define AGX_FBC_CMD_H

#include <stdint.h>

struct agx_fwboot;

struct agx_fbc_state {
    void *buf;           /* pool memory: expected-image file, decoded texels, RGBA8 view (AGX_FBC_POOL bytes), taken on first use */
    uint32_t exp_len;    /* bytes of the loaded .rgba file, 0 = none */
    const char *name;    /* its set name */
};

/* the pixel verdict of a pixels-only set for `render 12` (agx_rplfile.h AGX_EXP2_H_PIXELS): the reference belongs to the colour target (the depth plane for a set without
 * one), rt[i] = target i in the staged replay or NULL. 1 = PASS, 0 = FAIL, -1 = REFUSED (no target the references can belong to: the byte verdict stands). Logs one
 * "agxfw render tri: <name> pixels WxH: target N <name> fmt F: ..." line (the harness parser reads it) or one "pixels: REFUSED" line. */
struct agx_exp2;
int agx_fbc_pixel_verdict_set(struct agx_fwboot *s, const char *name, const struct agx_exp2 *x, const uint8_t *const *rt);

/* sub: 0 verdict / dumps, 1 load the expected image, 2 pre-fill (action - 16 of `agxfw render`) */
int agx_fwboot_fbc(struct agx_fwboot *s, unsigned sub, uint64_t arg);

#endif
