/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * fbconv: the picture Windows draws, converted into the one the panel scans out. Windows' BasicDisplay
 * writes an x8r8g8b8 shadow; the scanout is x2r10g10b10 (30 bpp, fixed by iBoot). Each channel widens
 * as c10 = c8 << 2 | c8 >> 6, so 0x00 stays 0 and 0xff becomes 0x3ff; bits 31:30 are 0. The converter
 * is pure: it works on addresses and a caller-supplied clock, one slice of rows a call, so the debug
 * core can run it from its poll loop without holding the link up.
 */

#ifndef DBG_FBCONV_H
#define DBG_FBCONV_H

#include "types.h"

/* Paced so the converter leaves the debug core's poll loop, which also serves the USB link, room for it: with 16 rows
 * a call and a frame every 33 ms (the converter busy about 19 ms of every 33) the link was lost in 3 of 3 boots; with 4
 * rows and 100 ms (about 25 ms of every 100) it stayed up for 2001 s in one boot. Why the load kills it is UNRESOLVED. */
#define FBCONV_SLICE_ROWS 4   /* rows per call: 4 rows = 55 KB read and 55 KB written at stride 13824 */
#define FBCONV_PERIOD_MS  100 /* a new frame starts at most every 100 ms (10 Hz) */

/* The shadow (x8r8g8b8, src_stride bytes a row) into the scanout (x2r10g10b10, dst_stride). Addresses are
 * the debug core's identity mappings: the shadow is WB DRAM, the scanout the Normal-NC framebuffer. */
struct fbconv {
    u64 src, dst, src_stride, dst_stride;
    u32 width, height;
    u32 row;      /* next row of the frame in progress */
    bool busy;    /* a frame is in progress */
    u64 frame_t0; /* ticks when the frame in progress started */
    u64 next_t;   /* ticks when the next frame may start */
};

u32 fbconv_px(u32 x8r8g8b8);
/* n pixels of one row. Plain loads and stores: both surfaces are memory and a guarded access per pixel
 * is too slow. */
void fbconv_row(volatile u32 *dst, const volatile u32 *src, u32 n);
/* Sets the geometry and no frame in progress; the first fbconv_step starts one. */
void fbconv_start(struct fbconv *c, u64 src, u64 src_stride, u64 dst, u64 dst_stride, u32 width, u32 height);
/* At most max_rows rows of the frame in progress, starting a new frame when none is in progress and
 * now >= next_t. Before reading, it clean+invalidates the source rows it is about to read. True when this
 * call finished a frame: *frame_ticks = now - frame_t0, and next_t = frame_t0 + period_ticks. */
bool fbconv_step(struct fbconv *c, u64 now, u32 max_rows, u64 period_ticks, u64 *frame_ticks);

#endif
