// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "early_logo.h"

u32 early_logo_pack(u64 depth, u8 r, u8 g, u8 b)
{
    if ((depth & 0xff) == 32)
        return (u32)b | ((u32)g << 8) | ((u32)r << 16);
    return ((u32)b << 2) | ((u32)g << 12) | ((u32)r << 22);
}

bool early_logo_geom_ok(const struct boot_video *v, u64 phys_base, u64 mem_size)
{
    if (!v->base || (v->base & 0xfff))
        return false;
    if (v->width < 1 || v->width > EARLY_LOGO_MAX_DIM || v->height < 1 || v->height > EARLY_LOGO_MAX_DIM)
        return false;
    if ((v->stride & 7) || v->stride < v->width * 4 || v->stride > (u64)EARLY_LOGO_MAX_DIM * 4 * 2)
        return false;
    u64 sz = v->stride * v->height;
    /* iBoot places the framebuffer above the top of normal RAM (HW 2026-12-03: 0xbd15f4000 past phys_base, mem_size ends below it), so mem_size is no bound:
     * the bound is a sane 256 GiB window from the DRAM base. */
    (void)mem_size;
    if (v->base < phys_base || v->base - phys_base >= (1ull << 38) || sz > (1ull << 30))
        return false;
    u64 d = v->depth & 0xff;
    return d == 32 || d == 30;
}

static const u32 variant_w[EARLY_LOGO_VARIANTS] = {640, 320, 128};
static const u32 variant_h[EARLY_LOGO_VARIANTS] = {212, 106, 128};

u32 early_logo_pick(u64 sw, u64 sh, u64 depth, u32 *lw, u32 *lh)
{
    for (u32 i = (depth & EARLY_LOGO_RETINA) ? 0 : 1; i < EARLY_LOGO_VARIANTS; i++) {
        if ((u64)variant_w[i] * 4 <= sw * 3 && (u64)variant_h[i] * 4 <= sh * 3) {
            *lw = variant_w[i];
            *lh = variant_h[i];
            return i;
        }
    }
    *lw = *lh = 0;
    return EARLY_LOGO_NONE;
}

bool early_logo_place(u64 w, u64 h, u32 lw, u32 lh, u32 *x, u32 *y)
{
    if (lw > w || lh > h)
        return false;
    *x = (u32)((w - lw) / 2);
    *y = (u32)((h - lh) / 2);
    return true;
}

void early_logo_render(void *fb, u64 stride, u64 w, u64 h, u64 depth, const u8 *logo, u32 lw, u32 lh, u32 x, u32 y)
{
    for (u64 r = 0; r < h; r++) {
        volatile u32 *row = (volatile u32 *)((u8 *)fb + r * stride);
        u64 c = 0;
        if (!(((uintptr_t)row) & 7)) {
            for (; c + 2 <= w; c += 2)
                *(volatile u64 *)(row + c) = 0;
        }
        for (; c < w; c++)
            row[c] = 0;
    }
    if (!logo || (u64)x + lw > w || (u64)y + lh > h)
        return;
    for (u32 j = 0; j < lh; j++) {
        volatile u32 *row = (volatile u32 *)((u8 *)fb + (u64)(y + j) * stride) + x;
        for (u32 i = 0; i < lw; i++) {
            const u8 *p = logo + ((u64)j * lw + i) * 4;
            row[i] = early_logo_pack(depth, p[0], p[1], p[2]);
        }
    }
}
