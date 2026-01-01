/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "dbg/dbg_fbconv.h"
#include "dbg/dbg_hw.h"

static u32 widen(u32 p, u32 shift)
{
    u32 c8 = p >> shift & 0xff;

    return c8 << 2 | c8 >> 6;
}

u32 fbconv_px(u32 x8r8g8b8)
{
    return widen(x8r8g8b8, 16) << 20 | widen(x8r8g8b8, 8) << 10 | widen(x8r8g8b8, 0);
}

void fbconv_row(volatile u32 *dst, const volatile u32 *src, u32 n)
{
    for (u32 i = 0; i < n; i++)
        dst[i] = fbconv_px(src[i]);
}

void fbconv_start(struct fbconv *c, u64 src, u64 src_stride, u64 dst, u64 dst_stride, u32 width, u32 height)
{
    *c = (struct fbconv){.src = src,
                         .dst = dst,
                         .src_stride = src_stride,
                         .dst_stride = dst_stride,
                         .width = width,
                         .height = height};
}

bool fbconv_step(struct fbconv *c, u64 now, u32 max_rows, u64 period_ticks, u64 *frame_ticks)
{
    u32 n;

    if (!c->busy) {
        if (now < c->next_t)
            return false;
        c->busy = true;
        c->frame_t0 = now;
    }
    n = c->height - c->row;
    if (n > max_rows)
        n = max_rows;
    dbg_dc_civac((const void *)(uintptr_t)(c->src + c->row * c->src_stride), n * c->src_stride);
    for (u32 i = 0; i < n; i++, c->row++)
        fbconv_row((volatile u32 *)(uintptr_t)(c->dst + c->row * c->dst_stride),
                   (const volatile u32 *)(uintptr_t)(c->src + c->row * c->src_stride), c->width);
    if (c->row < c->height)
        return false;
    c->busy = false;
    c->row = 0;
    c->next_t = c->frame_t0 + period_ticks;
    *frame_ticks = now - c->frame_t0;
    return true;
}
