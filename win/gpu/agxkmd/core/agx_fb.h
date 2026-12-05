// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Pure framebuffer part of step 0 (design 6.6, plan T11): the POST-mode check, rectangle blit and move on a 32 bpp surface, and the address
 * rule that keeps this driver away from the display hardware. Nothing here maps memory, touches a register or talks to firmware; the
 * caller owns the pointers. This header is the only file under win/gpu/agxkmd that may spell the two display bases (check_no_dcp.sh). */
#ifndef AGX_FB_H
#define AGX_FB_H

#include "agx.h"

#define AGX_FB_POST_WIDTH  3456u  /* RW 6.1 F1-F4; observed BasicDisplay w 3456 h 2234 pitch 13824 fmt 0x16 (G-1 4.1) [PROVEN] */
#define AGX_FB_POST_HEIGHT 2234u  /* RW 6.1 F1-F4, G-1 4.1 [PROVEN] */
#define AGX_FB_POST_PITCH  13824u /* RW 6.1 F1-F4, G-1 4.1 [PROVEN] */
#define AGX_FB_FMT_A8R8G8B8 21u   /* D3DDDIFMT_A8R8G8B8 */
#define AGX_FB_FMT_X8R8G8B8 22u   /* D3DDDIFMT_X8R8G8B8 (0x16) */
#define AGX_FB_DISP0_BASE 0x488000000ull /* RW F5 [PROVEN] */
#define AGX_FB_DISP0_LEN  0x4000000ull /* RW F5 [PROVEN] */
#define AGX_FB_DCP_BASE   0x48ae00000ull /* RW F5 [PROVEN] */
#define AGX_FB_DCP_LEN    0x88000ull /* RW F5 [PROVEN] */

struct agx_fb_mode {
    uint32_t width, height, pitch, fmt;
    uint64_t pa;
};

struct agx_fb_rect {
    int32_t left, top, right, bottom; /* right and bottom are exclusive (RECT semantics) */
};

/* Exactly the POST geometry, fmt 21 or 22, pa != 0 and 4 KiB aligned. NULL -> false. */
_Bool agx_fb_mode_ok(const struct agx_fb_mode *m);

/* [pa, pa+len) is non-empty, does not wrap, lies inside the POST surface [post.pa, post.pa + pitch*height) and overlaps neither the disp0
 * nor the DCP range. A post mode that fails agx_fb_mode_ok allows nothing. */
_Bool agx_fb_pa_allowed(const struct agx_fb_mode *post, uint64_t pa, uint64_t len);

/* 32 bpp rectangle copy, same coordinates in src and dst, surface w x h. Every rect is checked before the first byte is written: a rect
 * outside [0,w)x[0,h) or empty gives AGX_EINVAL and dst is untouched. A pitch below w*4 is AGX_EINVAL too. n == 0 is AGX_OK. */
agx_status agx_fb_blit(uint8_t *dst, uint32_t dst_pitch, const uint8_t *src, uint32_t src_pitch, uint32_t w, uint32_t h,
                       const struct agx_fb_rect *rects, unsigned n);

/* ---- 083 (DISPLAY.md 10.20): the fast copy ----
 * One row of bytes, dst never read (write-combined flip buffers): NEON 64-byte groups on ARM64, memcpy elsewhere. agx_fb_blit copies every row through it. */
void agx_fb_row_copy(uint8_t *dst, const uint8_t *src, size_t n);
/* every rect inside [0,w)x[0,h) and non-empty (n == 0: true) */
_Bool agx_fb_rects_ok(const struct agx_fb_rect *rects, unsigned n, uint32_t w, uint32_t h);
/* agx_fb_blit restricted to the rows [y0, y1): the same checks of every rect first (AGX_EINVAL, nothing written), then only those rows. Bands that cover [0, h) between them
 * copy exactly what agx_fb_blit copies, so several threads may each take one band of one blit. */
agx_status agx_fb_blit_band(uint8_t *dst, uint32_t dst_pitch, const uint8_t *src, uint32_t src_pitch, uint32_t w, uint32_t h,
                            const struct agx_fb_rect *rects, unsigned n, int32_t y0, int32_t y1);
/* bytes of n rects at 32 bpp (overlaps counted twice) */
uint64_t agx_fb_rects_bytes(const struct agx_fb_rect *rects, unsigned n);
/* Split the rows of the rects' bounding box into at most parts bands of about equal bytes: edges[0..ret] (edges[0] = the top, edges[ret] = the bottom). 0 = nothing to copy. */
unsigned agx_fb_bands(const struct agx_fb_rect *rects, unsigned n, unsigned parts, int32_t *edges);
/* a blit the caller may spread over threads (083, the KMD's copy helpers); blit NULL or the struct NULL = agx_fb_blit */
struct agx_fb_blitter {
    agx_status (*blit)(void *ctx, uint8_t *dst, uint32_t dst_pitch, const uint8_t *src, uint32_t src_pitch, uint32_t w, uint32_t h, const struct agx_fb_rect *rects, unsigned n);
    void *ctx;
};
agx_status agx_fb_blit_with(const struct agx_fb_blitter *bl, uint8_t *dst, uint32_t dst_pitch, const uint8_t *src, uint32_t src_pitch, uint32_t w, uint32_t h,
                            const struct agx_fb_rect *rects, unsigned n);
/* In-surface moves (DXGK_MOVE_RECT): rect i is copied to dst[i] from the point src_xy[i] = {x, y}, in order, each with memmove semantics
 * (overlap safe). Source and destination must lie inside the surface; all are checked first, nothing is written on AGX_EINVAL. */
agx_status agx_fb_move(uint8_t *fb, uint32_t pitch, uint32_t w, uint32_t h, const struct agx_fb_rect *dst, const int32_t (*src_xy)[2],
                       unsigned n);

/* Every pixel of the w x h surface set to `pixel` (0 is black for both formats). */
void agx_fb_fill(uint8_t *fb, uint32_t pitch, uint32_t w, uint32_t h, uint32_t pixel);

#endif
