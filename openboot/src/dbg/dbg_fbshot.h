/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * fbshot: a small picture of the framebuffer for a host that is away from the machine. The encoder
 * point-samples the middle of every scale x scale block, converts the pixel to RGB565 and packs the
 * stream with a PackBits-style RLE. It knows nothing of memory: the source reads a row through a
 * callback, so the monitor can use guarded reads and the host tests a fake framebuffer.
 *
 * Format "rgb565-rle": the pixels are w*h RGB565 values (r in bits 15..11, g 10..5, b 4..0), row by
 * row, w = width / scale and h = height / scale rounded down. A control byte c leads each record:
 *   c < 0x80   literal: c + 1 pixels (1..128) follow, 2 bytes each, little endian
 *   c >= 0x80  run: one 2-byte pixel follows, repeated c - 0x80 + 2 times (2..129)
 * A run may span rows. The worst case (no two equal neighbours) is 2 bytes a pixel plus 1 byte per 128.
 */

#ifndef DBG_FBSHOT_H
#define DBG_FBSHOT_H

#include "types.h"

#define FBSHOT_SCALE_DEFAULT 6
#define FBSHOT_SCALE_MIN     2
#define FBSHOT_SCALE_MAX     16
#define FBSHOT_MAX_W         2048 /* output pixels per row: the row buffer sits on the stack */

enum { FBSHOT_OK, FBSHOT_ERR_READ = -1, FBSHOT_ERR_SIZE = -2, FBSHOT_ERR_GEOM = -3 };

struct fbshot_src {
    /* n raw 32-bit pixels of source row y into dst: x0, x0 + step, x0 + 2 * step ...; nonzero on a fault */
    int (*row)(void *ctx, u32 y, u32 x0, u32 step, u32 n, u32 *dst);
    void *ctx;
    u32 width, height;
    bool depth30; /* x2r10g10b10; otherwise x8r8g8b8 */
};

struct fbshot_out {
    u32 w, h, bytes; /* w and h are set whatever the result, bytes only on FBSHOT_OK */
};

/* FBSHOT_ERR_GEOM: scale outside 2..16, or the picture would be empty or wider than FBSHOT_MAX_W.
 * FBSHOT_ERR_SIZE: the encoding does not fit cap bytes. */
int fbshot_encode(const struct fbshot_src *s, u32 scale, u8 *out, u32 cap, struct fbshot_out *res);

#endif
