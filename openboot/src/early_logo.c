// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "early_logo.h"
#include "arm_cpu_regs.h"
#include "utils.h"

extern u8 _binary_build_bootlogo_lockup_640_bin_start[];
extern u8 _binary_build_bootlogo_lockup_320_bin_start[];
extern u8 _binary_build_bootlogo_128_bin_start[];

struct early_logo_res early_logo_res; /* bss: zero = ELG_NOT_RUN until early_logo_draw runs */

void early_logo_draw(const struct boot_args *ba)
{
    struct early_logo_res *r = &early_logo_res;
    const struct boot_video *v = &ba->video;

    r->why = ELG_NOT_RUN;
    sysop("isb");
    u64 sctlr = in_el2() ? mrs(SCTLR_EL2) : mrs(SCTLR_EL1);
    if (sctlr & SCTLR_M) {
        r->why = ELG_MMU_ON;
        return;
    }
    if (!early_logo_geom_ok(v, ba->phys_base, ba->mem_size)) {
        r->why = ELG_BAD_GEOM;
        return;
    }
    r->w = (u32)v->width;
    r->h = (u32)v->height;
    r->depth = (u32)v->depth;
    r->logo = early_logo_pick(v->width, v->height, v->depth, &r->lw, &r->lh);
    const u8 *img = 0; /* ELG_NO_LOGO: still clear the screen, the logo is only skipped */
    if (r->logo == EARLY_LOGO_NONE || !early_logo_place(v->width, v->height, r->lw, r->lh, &r->x, &r->y))
        r->why = ELG_NO_LOGO;
    else
        img = r->logo == 0 ? _binary_build_bootlogo_lockup_640_bin_start :
              r->logo == 1 ? _binary_build_bootlogo_lockup_320_bin_start : _binary_build_bootlogo_128_bin_start;

    u64 t0 = get_ticks();
    early_logo_render((void *)v->base, v->stride, v->width, v->height, v->depth, img, r->lw, r->lh, r->x, r->y);
    sysop("dsb sy");
    r->ticks = get_ticks() - t0;
    if (r->why == ELG_NOT_RUN)
        r->why = ELG_DRAWN;
}

void early_logo_report(void)
{
    const struct early_logo_res *r = &early_logo_res;
    if (r->why == ELG_DRAWN || r->why == ELG_NO_LOGO)
        printf("early-logo: %ux%u depth %u logo %ux%u at %u,%u took %lu us%s\n", r->w, r->h, r->depth & 0xff, r->lw, r->lh, r->x, r->y,
               ticks_to_usecs(r->ticks), r->why == ELG_NO_LOGO ? " (no logo fits)" : "");
    else
        printf("early-logo: skipped (%s)\n", r->why == ELG_MMU_ON ? "mmu on" : r->why == ELG_BAD_GEOM ? "bad video geometry" : "not run");
}
