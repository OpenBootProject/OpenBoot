/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Shared widget helpers for the views. All coordinates are DEVICE PIXELS (logical points x 2). */
#ifndef OPENBOOT_UI_DRAW_H
#define OPENBOOT_UI_DRAW_H

#include "ui.h"
#include "ui_assets.h"

#pragma GCC visibility push(hidden)

/* palette: ui_theme.h */
#include "ui_theme.h"

#define ANCHOR_L 0
#define ANCHOR_M 1
#define ANCHOR_R 2

static inline struct ui_rect ui_r(int x0, int y0, int x1, int y1)
{
    struct ui_rect r = {(s16)x0, (s16)y0, (s16)x1, (s16)y1};
    return r;
}

/* text with a vertical-middle anchor (PIL "lm/mm/rm"): baseline = ymid + (2*ascent - height) / 2 */
void ui_d_text(int x, int ymid, int font, u32 rgb, const char *s, int anchor, int max_w);
int ui_d_text_w(int x, int ymid, int font, u32 rgb, const char *s, int anchor, int max_w);  /* also returns the drawn width, always measured */
void ui_d_rr(int x0, int y0, int x1, int y1, int r, u32 fill, int alpha);
void ui_d_ring(int x0, int y0, int x1, int y1, int r, int w, u32 rgb, int alpha);
void ui_d_circle(int cx, int cy, int r, u32 rgb, int alpha);
void ui_d_hline(int x0, int x1, int y, u32 rgb);
void ui_d_panel(int x0, int y0, int x1, int y1, int r, bool shadow);
int ui_d_pill(int x, int y, const char *label, int font, u32 fg, u32 bg, int h, int padx, u32 outline, u32 dot);
int ui_d_keycap(int x, int y, const char *label, int h, u32 fg);
void ui_d_icon(int icon, int x, int y, u32 rgb, int alpha);
void ui_d_progress(int x0, int y, int x1, int h, int fill_w, u32 fill);
void ui_d_spinner(int cx, int cy, int r, int w, int phase, u32 rgb);
char *ui_d_cat(char *o, const char *s);  /* append s, return the end (no NUL written) */
void ui_d_windows_logo(int cx, int cy, int size, u32 rgb);

#pragma GCC visibility pop
#endif
