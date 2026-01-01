/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "ui_draw.h"

#define UI_STATIC static UI_BX

#define INT_MIN_X (-0x40000000)
#define INT_MAX_X 0x40000000

/* Width of a text run (anchor/max_w applied), without drawing. */
UI_STATIC inline int text_w(int font, const char *s, int max_w)
{
    int w = ui_text_width(font, s);
    return max_w && w > max_w ? max_w : w;
}

/* A tile repaints the whole page: reject text that cannot touch the current tile before decoding/blitting. The
 * vertical test needs no width, so most calls leave without measuring the string. */
UI_BX int ui_d_text_w(int x, int ymid, int font, u32 rgb, const char *s, int anchor, int max_w)
{
    const struct ui_font *f = &ui_fonts[font];
    int w = text_w(font, s, max_w);
    int x0 = anchor == ANCHOR_M ? x - w / 2 : anchor == ANCHOR_R ? x - w : x;
    if (!ui_clip_hits(x0 - 4, ymid - f->height, x0 + w + 4, ymid + f->height))
        return w;
    int baseline = ymid + (2 * f->ascent - f->height) / 2;
    return ui_text(x0, baseline, font, rgb, s, (u16)max_w);
}

UI_BX void ui_d_text(int x, int ymid, int font, u32 rgb, const char *s, int anchor, int max_w)
{
    const struct ui_font *f = &ui_fonts[font];
    if (!ui_clip_hits(INT_MIN_X, ymid - f->height, INT_MAX_X, ymid + f->height))
        return;
    if (anchor == ANCHOR_L && !ui_clip_hits(x - 4, ymid - f->height, INT_MAX_X, ymid + f->height))
        return; /* starts right of the tile */
    ui_d_text_w(x, ymid, font, rgb, s, anchor, max_w);
}

UI_BX void ui_d_rr(int x0, int y0, int x1, int y1, int r, u32 fill, int alpha)
{
    ui_rrect(ui_r(x0, y0, x1, y1), (u8)r, fill, (u8)alpha);
}

UI_BX void ui_d_ring(int x0, int y0, int x1, int y1, int r, int w, u32 rgb, int alpha)
{
    ui_rrect_ring(ui_r(x0, y0, x1, y1), (u8)r, (u8)w, rgb, (u8)alpha);
}

UI_BX void ui_d_circle(int cx, int cy, int r, u32 rgb, int alpha)
{
    ui_rrect(ui_r(cx - r, cy - r, cx + r, cy + r), (u8)r, rgb, (u8)alpha);
}

UI_BX void ui_d_hline(int x0, int x1, int y, u32 rgb)
{
    ui_fill(ui_r(x0, y - 1, x1, y + 1), rgb);
}

UI_BX void ui_d_panel(int x0, int y0, int x1, int y1, int r, bool shadow)
{
    /* the shadow only shows outside the panel: a tile fully inside it (beyond the corners) needs no shadow pass */
    if (shadow && !ui_clip_inside(x0 + r, y0 + r, x1 - r, y1 - r))
        ui_shadow(ui_r(x0, y0, x1, y1), (u8)r, 28, 90);
    ui_d_rr(x0, y0, x1, y1, r, C_SURF, 255);
    ui_d_ring(x0, y0, x1, y1, r, 2, C_BORDER, 255);
}

UI_BX int ui_d_pill(int x, int y, const char *label, int font, u32 fg, u32 bg, int h, int padx, u32 outline, u32 dot)
{
    int w = ui_text_width(font, label) + 2 * padx + (dot ? 28 : 0);
    ui_d_rr(x, y, x + w, y + h, h / 2, bg, 255);
    if (outline)
        ui_d_ring(x, y, x + w, y + h, h / 2, 2, outline, 255);
    int tx = x + padx;
    if (dot) {
        ui_d_circle(x + padx + 7, y + h / 2, 7, dot, 255);
        tx += 28;
    }
    ui_d_text(tx, y + h / 2 + 1, font, fg, label, ANCHOR_L, 0);
    return x + w;
}

UI_BX int ui_d_keycap(int x, int y, const char *label, int h, u32 fg)
{
    int w = ui_text_width(UIF_SANS12_SB, label) + 28;
    if (w < h)
        w = h;
    ui_d_rr(x, y, x + w, y + h, 12, C_SURF3, 255);
    ui_d_ring(x, y, x + w, y + h, 12, 2, C_BORDER_HI, 255);
    ui_d_text(x + w / 2, y + h / 2 + 1, UIF_SANS12_SB, fg, label, ANCHOR_M, 0);
    return x + w;
}

UI_BX void ui_d_icon(int icon, int x, int y, u32 rgb, int alpha)
{
    const struct ui_icon *ic = &ui_icons[icon];
    ui_blit_a8(x, y, ui_a8 + ic->off, ic->w, ic->h, rgb, (u8)alpha);
}

UI_BX void ui_d_progress(int x0, int y, int x1, int h, int fill_w, u32 fill)
{
    ui_d_rr(x0, y, x1, y + h, h / 2, C_SURF3, 255);
    if (fill_w > x1 - x0)
        fill_w = x1 - x0;
    if (fill_w > 0)
        ui_d_rr(x0, y, x0 + fill_w, y + h, h / 2, fill, 255);
}

/* 16 start directions, 22.5 degrees apart from "up", (cos, sin) * 1024, y down. */
static const s16 spin_dir[16][2] = {
    {0, -1024}, {392, -946}, {724, -724}, {946, -392}, {1024, 0}, {946, 392}, {724, 724}, {392, 946},
    {0, 1024}, {-392, 946}, {-724, 724}, {-946, 392}, {-1024, 0}, {-946, -392}, {-724, -724}, {-392, -946},
};

/* Arc of ~130 degrees clockwise from the start direction `phase` (0..15), ring of radius r, width w. */
UI_BX void ui_d_spinner(int cx, int cy, int r, int w, int phase, u32 rgb)
{
    /* end direction = start rotated by +130 degrees (cos130, sin130) in 1/1024 */
    const int c = -658, s = 784;
    int ux = spin_dir[phase & 15][0], uy = spin_dir[phase & 15][1];
    int ex = (ux * c - uy * s) >> 10, ey = (ux * s + uy * c) >> 10;
    int ro = r * 16 + w * 8, ri = r * 16 - w * 8; /* 1/16 px, edge AA +-8 */
    for (int y = cy - r - w; y <= cy + r + w; y++) {
        for (int x = cx - r - w; x <= cx + r + w; x++) {
            int dx = x * 16 + 8 - cx * 16, dy = y * 16 + 8 - cy * 16;
            s64 cr0 = (s64)ux * dy - (s64)uy * dx;  /* >= 0: v is clockwise of start (y down) */
            s64 cr1 = (s64)dx * ey - (s64)dy * ex;  /* >= 0: v is counter-clockwise of end */
            if (cr0 < 0 || cr1 < 0)
                continue;
            u64 d2 = (u64)((s64)dx * dx + (s64)dy * dy);
            u32 d = 0;
            for (u32 b = 1u << 15; b; b >>= 1)
                if ((u64)(d + b) * (d + b) <= d2)
                    d += b;
            int cov_o = (ro - (int)d + 8), cov_i = ((int)d - ri + 8);
            int a = cov_o < cov_i ? cov_o : cov_i;
            if (a <= 0)
                continue;
            if (a > 16)
                a = 16;
            ui_fill_a(ui_r(x, y, x + 1, y + 1), rgb, (u8)(a * 255 / 16));
        }
    }
}

UI_BX void ui_d_windows_logo(int cx, int cy, int size, u32 rgb)
{
    int g = size * 45 / 1000, h = size / 2 - g;
    for (int dx = 0; dx < 2; dx++)
        for (int dy = 0; dy < 2; dy++) {
            int x0 = cx - size / 2 + dx * (h + 2 * g), y0 = cy - size / 2 + dy * (h + 2 * g);
            ui_d_rr(x0, y0, x0 + h, y0 + h, size * 30 / 1000, rgb, 255);
        }
}

UI_BX void ui_d_time(char *out, u32 ms, int decimals)
{
    u32 s = ms / 1000, m = (s / 60) % 100;
    s %= 60;
    out[0] = '0' + m / 10;
    out[1] = '0' + m % 10;
    out[2] = ':';
    out[3] = '0' + s / 10;
    out[4] = '0' + s % 10;
    out[5] = '.';
    if (decimals == 3) {
        out[6] = '0' + (ms / 100) % 10;
        out[7] = '0' + (ms / 10) % 10;
        out[8] = '0' + ms % 10;
        out[9] = 0;
    } else {
        out[6] = '0' + (ms / 100) % 10;
        out[7] = 0;
    }
}

UI_BX char *ui_d_cat(char *o, const char *s)
{
    while (*s)
        *o++ = *s++;
    return o;
}

UI_BX char *ui_d_u32(char *o, u32 v)
{
    char t[10];
    int n = 0;
    do {
        t[n++] = '0' + v % 10;
        v /= 10;
    } while (v);
    while (n)
        *o++ = t[--n];
    return o;
}
