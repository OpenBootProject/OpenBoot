/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The OpenBoot lockup (paw + wordmark; the paw alone as the fallback) as the first picture of the boot: the whole screen black, the logo centred, drawn from boot_args.video alone
 * (no heap, no ADT, no printf, no MMU calls) at the top of _start_c. early_logo_core.c is the pure half (host tested); early_logo.c
 * is the hardware half. */
#ifndef EARLY_LOGO_H
#define EARLY_LOGO_H

#include "types.h"
#include "xnuboot.h"

#define EARLY_LOGO_MAX_DIM 8192
#define EARLY_LOGO_RETINA  0x10000 /* boot_args.video.depth flag, same as FB_DEPTH_FLAG_RETINA */

enum early_logo_why {
    ELG_DRAWN = 0,
    ELG_NOT_RUN,
    ELG_MMU_ON,     /* SCTLR.M set: SPTM handoff or a mapped boot; the framebuffer address is not a physical one */
    ELG_BAD_GEOM,   /* video fields failed the sanity checks */
    ELG_NO_LOGO,    /* no logo variant fits the screen */
};

struct early_logo_res {
    u32 why;
    u32 w, h, depth, logo, lw, lh, x, y; /* logo = variant index, lw x lh its pixels */
    u64 ticks; /* counter ticks spent drawing */
};
extern struct early_logo_res early_logo_res;

/* pure half */
u32 early_logo_pack(u64 depth, u8 r, u8 g, u8 b);                     /* depth&0xff == 32: 8-8-8, else 30-bit */
bool early_logo_geom_ok(const struct boot_video *v, u64 phys_base, u64 mem_size);
/* Logo variants, widest first: lockup 640x212, lockup 320x106, paw mark 128x128 (RGBA, opaque black background). */
#define EARLY_LOGO_VARIANTS 3
#define EARLY_LOGO_NONE     EARLY_LOGO_VARIANTS
/* Pick the widest variant (starting at 640 with the retina flag, else at 320) that fits inside 3/4 of the screen in both axes;
 * EARLY_LOGO_NONE if none. Fills lw/lh (0 for none). */
u32 early_logo_pick(u64 sw, u64 sh, u64 depth, u32 *lw, u32 *lh);
bool early_logo_place(u64 w, u64 h, u32 lw, u32 lh, u32 *x, u32 *y);   /* centred, false if it does not fit */
/* Clear every visible pixel of every row to black (never past width, never past stride*height), then copy the logo (RGBA bytes, r g b a, lw x lh;
 * skipped if it would leave the visible area). */
void early_logo_render(void *fb, u64 stride, u64 w, u64 h, u64 depth, const u8 *logo, u32 lw, u32 lh, u32 x, u32 y);

/* hardware half */
void early_logo_draw(const struct boot_args *ba);
void early_logo_report(void); /* one console line, after uart_init */

#endif
