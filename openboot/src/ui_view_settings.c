/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Settings page + pointer cursor. One control table feeds both painting and hit-testing. Device px. */
#include "ui_draw.h"

#define UI_STATIC static UI_BX

enum { CTL_MAX = 160 };
enum { X0 = 624, Y0 = 280, X1 = 3400, Y1 = 2080, DX1 = 3344, SEG_H = 60 };

static const s16 row_y[UI_SET_ROWS] = UI_SET_ROW_Y;

struct row_def { char label[36]; char desc[64]; };
static const struct row_def rows[UI_SET_ROWS] = {
    {"Default operating system", "Shown here, chosen with D on the Boot page"},
    {"Auto-boot timeout", "Extra wait before an autoboot"},
    {"Remember last choice", "Preselect what you booted last time"},
    {"Hold-key override  (retired)", "Space opens the menu; D and A on the Boot page set the default"},
    {"USB mode on next boot", "Debug = M1 lldb \xc2\xb7 Host = installer media \xc2\xb7 OS = hand over"},
    {"Log level", "Applies immediately"},
    {"Show timestamps in Logs", "Relative to boot"},
    {"Windows boot options", "Passed to the loader as a command line"},
};
static const bool row_live[UI_SET_ROWS] = {0, 0, 0, 0, 0, 1, 1, 0};
static const char seg_timeout[4][6] = {"Off", "5 s", "10 s", "30 s"};
static const char seg_usb[3][8] = {"Debug", "Host", "OS"};
static const char seg_log[4][8] = {"Error", "Warn", "Info", "Debug"};
static const char seg_kbl[4][6] = {"Off", "30%", "60%", "100%"};
static const struct { char n[14]; u8 icon; } cats[6] = {{"General", UII_INFO_18}, {"Boot", UII_POWER_18},
    {"Display", UII_MONITOR_18}, {"Input", UII_KEYBOARD_18}, {"USB & debug", UII_USB_18}, {"Advanced", UII_SLIDERS_18}};

/* ---- geometry ---------------------------------------------------------------------------- */

struct ctl { s16 x0, y0, x1, y1; s16 id; };
static struct ctl g_ctl[CTL_MAX];
static int g_nctl;

UI_STATIC void add(int id, int x0, int y0, int x1, int y1)
{
    if (g_nctl < CTL_MAX) {
        g_ctl[g_nctl].x0 = (s16)x0;
        g_ctl[g_nctl].y0 = (s16)y0;
        g_ctl[g_nctl].x1 = (s16)x1;
        g_ctl[g_nctl].y1 = (s16)y1;
        g_ctl[g_nctl].id = (s16)id;
        g_nctl++;
    }
}

/* segmented control geometry: returns the left edge; fills 'xs' with n+1 boundaries */
UI_STATIC int seg_geom(int right, const char *items, int stride, int n, int minw, int *xs)
{
    int total = 4;
    int w[4];
    for (int i = 0; i < n; i++) {
        w[i] = ui_text_width(UIF_SANS13_M, items + i * stride) + 64;
        if (w[i] < minw)
            w[i] = minw;
        total += w[i];
    }
    int x = right - total + 2;
    xs[0] = x;
    for (int i = 0; i < n; i++) {
        x += w[i];
        xs[i + 1] = x;
    }
    return right - total;
}

UI_STATIC void build_layout(void)
{
    g_nctl = 0;
    for (int i = 0; i < 6; i++)
        add(UICTL_CAT0 + i, 76, 312 + i * 96, 556, 392 + i * 96);
    for (int r = 0; r < UI_SET_ROWS; r++)
        add(UICTL_ROW0 + r, X0 + 12, row_y[r] + 8, X1 - 12, row_y[r] + UI_SET_ROW_H - 8);
    int xs[5];
    const int sy = SEG_H;
    seg_geom(DX1, &seg_timeout[0][0], 6, 4, 104, xs);
    for (int i = 0; i < 4; i++)
        add(UICTL_TIMEOUT0 + i, xs[i], row_y[1] + 34, xs[i + 1], row_y[1] + 34 + sy);
    seg_geom(DX1, &seg_usb[0][0], 8, 3, 140, xs);
    for (int i = 0; i < 3; i++)
        add(UICTL_USB0 + i, xs[i], row_y[4] + 34, xs[i + 1], row_y[4] + 34 + sy);
    seg_geom(DX1, &seg_log[0][0], 8, 4, 120, xs);
    for (int i = 0; i < 4; i++)
        add(UICTL_LOG0 + i, xs[i], row_y[5] + 34, xs[i + 1], row_y[5] + 34 + sy);
    add(UICTL_REMEMBER, DX1 - 80, row_y[2] + 44, DX1, row_y[2] + 92);
    add(UICTL_HOLD, DX1 - 80, row_y[3] + 44, DX1, row_y[3] + 92);
    add(UICTL_TS, DX1 - 80, row_y[6] + 44, DX1, row_y[6] + 92);
    if (ui_m.set.cat == 3) { /* Input category: keyboard backlight */
        seg_geom(DX1, &seg_kbl[0][0], 6, 4, 104, xs);
        for (int i = 0; i < 4; i++)
            add(UICTL_KBL0 + i, xs[i], row_y[0] + 34, xs[i + 1], row_y[0] + 34 + sy);
    }
    add(UICTL_DROPDOWN, DX1 - 600, row_y[0] + 32, DX1, row_y[0] + 104);
    add(UICTL_TEXT, DX1 - 840, row_y[7] + 32, DX1, row_y[7] + 104);
    add(UICTL_SAVE, X1 - 56 - 380, Y1 - 124, X1 - 56, Y1 - 40);
    add(UICTL_RESET, X1 - 56 - 380 - 24 - 260, Y1 - 124, X1 - 56 - 380 - 24, Y1 - 40);
    if (ui_m.set.cat != 1) { /* the Boot category's controls are not on screen in the other categories: they must not catch clicks */
        int n = 0;
        for (int i = 0; i < g_nctl; i++) {
            int id = g_ctl[i].id;
            bool boot_only = id >= UICTL_ROW0 || (id >= UICTL_TIMEOUT0 && id <= UICTL_TEXT);
            if (!boot_only) { /* field-wise: a struct copy would make clang call memcpy */
                g_ctl[n].x0 = g_ctl[i].x0;
                g_ctl[n].y0 = g_ctl[i].y0;
                g_ctl[n].x1 = g_ctl[i].x1;
                g_ctl[n].y1 = g_ctl[i].y1;
                g_ctl[n].id = g_ctl[i].id;
                n++;
            }
        }
        g_nctl = n;
    }
}

UI_BX int ui_settings_ctl_rect(int ctl, s16 *r)
{
    build_layout();
    for (int i = 0; i < g_nctl; i++)
        if (g_ctl[i].id == ctl) {
            r[0] = g_ctl[i].x0;
            r[1] = g_ctl[i].y0;
            r[2] = g_ctl[i].x1;
            r[3] = g_ctl[i].y1;
            return 0;
        }
    return -1;
}

UI_BX int ui_settings_hit(int x, int y)
{
    build_layout();
    /* specific controls first (they overlap the row backgrounds, which are listed before them) */
    int best = -1;
    /* pass 0: exact boxes of real controls; pass 1: the same with a margin (a finger lands imprecisely); pass 2: row backgrounds */
    for (int pass = 0; pass < 3 && best < 0; pass++) {
        for (int i = 0; i < g_nctl; i++) {
            int id = g_ctl[i].id;
            bool is_row = id >= UICTL_ROW0;
            if (is_row != (pass == 2))
                continue;
            int m = (pass == 1 && id != UICTL_SAVE && id != UICTL_RESET) ? 28 : 0;
            if (x >= g_ctl[i].x0 - m && x < g_ctl[i].x1 + m && y >= g_ctl[i].y0 - m && y < g_ctl[i].y1 + m)
                best = i;
        }
    }
    return best < 0 ? -1 : g_ctl[best].id;
}

/* ---- painting ---------------------------------------------------------------------------- */

UI_STATIC void toggle(int ctl, bool on)
{
    s16 r[4];
    ui_settings_ctl_rect(ctl, r);
    ui_d_rr(r[0], r[1], r[2], r[3], 24, on ? C_GREEN : C_SURF3, 255);
    if (!on)
        ui_d_ring(r[0], r[1], r[2], r[3], 24, 2, C_BORDER_HI, 255);
    ui_d_circle(on ? r[2] - 30 : r[0] + 30, (r[1] + r[3]) / 2, 18, C_WHITE, 255);
}

UI_STATIC void segmented(int ctl0, const char *items, int stride, int n, int sel, int minw)
{
    s16 first[4], last[4];
    ui_settings_ctl_rect(ctl0, first);
    ui_settings_ctl_rect(ctl0 + n - 1, last);
    ui_d_rr(first[0] - 2, first[1], last[2] + 2, first[3], SEG_H / 2 - 2, C_SURF, 255);
    ui_d_ring(first[0] - 2, first[1], last[2] + 2, first[3], SEG_H / 2 - 2, 2, C_BORDER, 255);
    for (int i = 0; i < n; i++) {
        s16 r[4];
        ui_settings_ctl_rect(ctl0 + i, r);
        if (i == sel) {
            ui_d_rr(r[0], r[1] + 4, r[2], r[3] - 4, SEG_H / 2 - 6, C_SURF3, 255);
            ui_d_ring(r[0], r[1] + 4, r[2], r[3] - 4, SEG_H / 2 - 6, 2, C_BORDER_HI, 255);
        }
        ui_d_text((r[0] + r[2]) / 2, (r[1] + r[3]) / 2 + 1, UIF_SANS13_M, i == sel ? C_FG : C_MUTED, items + i * stride,
                  ANCHOR_M, 0);
    }
    (void)minw;
}

UI_STATIC void paint_row(int r)
{
    const int y = row_y[r], h = UI_SET_ROW_H;
    bool disabled = false;
    if (ui_m.set.focus == r) {
        ui_d_rr(X0 + 12, y + 8, X1 - 12, y + h - 8, 24, C_ACCENT, 11);
        ui_d_ring(X0 + 12, y + 8, X1 - 12, y + h - 8, 24, 3, C_ACCENT_HI, 255);
    }
    int lw = ui_d_text_w(X0 + 56, y + 50, UIF_SANS14_M, disabled ? C_DIM : C_FG, rows[r].label, ANCHOR_L, 0);
    ui_d_text(X0 + 56, y + 94, UIF_SANS12_M, disabled ? C_DIM : C_MUTED, rows[r].desc, ANCHOR_L, 1200);
    if (row_live[r])
        ui_d_pill(X0 + 56 + lw + 24, y + 28, "live", UIF_SANS11_SB, C_GREEN_HI, C_TINT_GREEN, 36, 16, 0, C_GREEN);
}

UI_BX void ui_paint_settings(void)
{
    ui_d_text(56, 200, UIF_DISP26_SB, C_FG, "Settings", ANCHOR_L, 0);
    ui_d_panel(56, 280, 576, 2080, 28, true);
    for (int i = 0; i < 6; i++) {
        int y = 312 + i * 96;
        bool on = ui_m.set.cat == i;
        if (on) {
            ui_d_rr(76, y, 556, y + 80, 20, C_SURF3, 255);
            ui_d_ring(76, y, 556, y + 80, 20, 2, C_BORDER_HI, 255);
            ui_d_rr(76, y + 18, 82, y + 62, 3, C_ACCENT_HI, 255);
        }
        ui_d_icon(cats[i].icon, 112, y + 22, on ? C_FG : C_MUTED, 255);
        ui_d_text(172, y + 41, on ? UIF_SANS14_SB : UIF_SANS14_M, on ? C_FG : C_FG2, cats[i].n, ANCHOR_L, 0);
    }
    ui_d_text(100, 1940, UIF_SANS12_M, C_DIM, "Save writes the timeout to NVRAM", ANCHOR_L, 0);
    ui_d_text(100, 1984, UIF_SANS12_M, C_DIM, "the other rows are not stored yet", ANCHOR_L, 0);

    ui_d_panel(X0, Y0, X1, Y1, 28, true);
    ui_d_text(X0 + 56, Y0 + 76, UIF_DISP20_SB, C_FG, cats[ui_m.set.cat].n, ANCHOR_L, 0);
    ui_d_text(X0 + 56, Y0 + 128, UIF_SANS13_M, C_MUTED,
              ui_m.set.cat == 1 ? "What OpenBoot starts and how" : ui_m.set.cat == 3 ? "Keyboard and pointer" : "Nothing to configure here yet", ANCHOR_L, 0);
    ui_d_hline(X0 + 2, X1 - 2, Y0 + 176, C_BORDER);
    if (ui_m.set.cat == 1) {
        ui_d_text(X0 + 56, 508, UIF_SANS11_SB, C_DIM, "STARTUP", ANCHOR_L, 0);
        ui_d_text(X0 + 56, 1148, UIF_SANS11_SB, C_DIM, "DEBUG & CONNECTIVITY", ANCHOR_L, 0);
        for (int r = 0; r < UI_SET_ROWS; r++)
            paint_row(r);
        /* default OS dropdown */
        s16 d[4];
        ui_settings_ctl_rect(UICTL_DROPDOWN, d);
        ui_d_rr(d[0], d[1], d[2], d[3], 20, C_SURF2, 255);
        ui_d_ring(d[0], d[1], d[2], d[3], 20, 2, C_BORDER_HI, 255);
        /* the stored default, shown here and chosen on the Boot page */
        ui_d_text(d[0] + 32, (d[1] + d[3]) / 2 + 1, UIF_SANS14_M, ui_m.default_idx >= 0 ? C_FG : C_DIM,
                  ui_m.default_idx >= 0 ? ui_m.entries[ui_m.default_idx].name : "none (D on the Boot page)", ANCHOR_L, 520);
        segmented(UICTL_TIMEOUT0, &seg_timeout[0][0], 6, 4, ui_m.set.timeout_idx, 104);
        toggle(UICTL_REMEMBER, ui_m.set.remember);
        toggle(UICTL_HOLD, ui_m.set.holdkey);
        segmented(UICTL_USB0, &seg_usb[0][0], 8, 3, ui_m.set.usb_mode, 140);
        segmented(UICTL_LOG0, &seg_log[0][0], 8, 4, 3 - ui_m.set.log_level, 120);
        toggle(UICTL_TS, ui_m.set.timestamps);
        s16 t[4];
        ui_settings_ctl_rect(UICTL_TEXT, t);
        ui_d_rr(t[0], t[1], t[2], t[3], 20, C_SURF2, 255);
        ui_d_ring(t[0], t[1], t[2], t[3], 20, 2, C_BORDER, 255);
        ui_d_text(t[0] + 32, (t[1] + t[3]) / 2 + 1, UIF_MONO12_R, C_FG2, ui_m.set.win_opts, ANCHOR_L, 740);
        ui_d_keycap(DX1 - 100, row_y[7] + 44, "\xe2\x8f\x8e", 48, C_FG2);
    } else if (ui_m.set.cat == 3) {
        const int y = row_y[0], h = UI_SET_ROW_H;
        ui_d_text(X0 + 56, y + 50, UIF_SANS14_M, C_FG, "Keyboard backlight", ANCHOR_L, 0);
        ui_d_text(X0 + 56, y + 94, UIF_SANS12_M, C_MUTED, "Brightness while OpenBoot runs; applied the moment you change it", ANCHOR_L, 1200);
        ui_d_pill(X0 + 56 + 312, y + 28, "live", UIF_SANS11_SB, C_GREEN_HI, C_TINT_GREEN, 36, 16, 0, C_GREEN);
        segmented(UICTL_KBL0, &seg_kbl[0][0], 6, 4, ui_m.set.kbl_idx, 104);
        (void)h;
    } else {
        ui_d_text(X0 + 56, 560, UIF_SANS14_M, C_MUTED, "Only the Boot and Input categories have settings in this build.", ANCHOR_L, 0);
    }
    /* footer */
    s16 sv[4], rs[4];
    ui_settings_ctl_rect(UICTL_SAVE, sv);
    ui_settings_ctl_rect(UICTL_RESET, rs);
    ui_d_rr(rs[0], rs[1], rs[2], rs[3], 22, C_SURF3, 255);
    ui_d_ring(rs[0], rs[1], rs[2], rs[3], 22, 2, C_BORDER_HI, 255);
    ui_d_text((rs[0] + rs[2]) / 2, (rs[1] + rs[3]) / 2 + 1, UIF_SANS14_M, C_FG2, "Reset", ANCHOR_M, 0);
    ui_d_rr(sv[0], sv[1], sv[2], sv[3], 22, C_ACCENT, 255);
    ui_d_ring(sv[0], sv[1], sv[2], sv[3], 22, 2, C_ACCENT_HI, 255);
    ui_d_text((sv[0] + sv[2]) / 2, (sv[1] + sv[3]) / 2 + 1, UIF_SANS14_SB, C_ON_ACCENT, "Save", ANCHOR_M, 0);
    if (ui_m.set.unsaved) {
        char buf[40];
        char *o = ui_d_cat(buf, "\xe2\x97\x8f unsaved changes: ");
        o = ui_d_u32(o, ui_m.set.unsaved);
        *o = 0;
        ui_d_text(X0 + 56, Y1 - 82, UIF_SANS13_M, C_WARN, buf, ANCHOR_L, 800);
    }
}

/* ---- pointer cursor ---------------------------------------------------------------------- */

/* Arrow polygon in device px; masks are rasterised once (4x4 supersampling) and then blitted per tile. */
enum { CUR_W = 40, CUR_H = 56, CUR_OX = 6, CUR_OY = 6 };
static const s8 arrow[7][2] = {{0, 0}, {0, 34}, {8, 26}, {14, 39}, {19, 37}, {14, 24}, {25, 24}};
static u8 g_cur_white[CUR_W * CUR_H], g_cur_black[CUR_W * CUR_H];
static bool g_cur_ready;

UI_STATIC bool inside(int sxq, int syq) /* sample in quarter px relative to the arrow origin */
{
    bool in = false;
    for (int i = 0, j = 6; i < 7; j = i++) {
        int xi = arrow[i][0] * 4, yi = arrow[i][1] * 4, xj = arrow[j][0] * 4, yj = arrow[j][1] * 4;
        if ((yi > syq) != (yj > syq)) {
            int dy = yj - yi, lhs = (sxq - xi) * dy, rhs = (xj - xi) * (syq - yi);
            if (dy > 0 ? lhs < rhs : lhs > rhs)
                in = !in;
        }
    }
    return in;
}

UI_STATIC void build_cursor(void)
{
    for (int y = 0; y < CUR_H; y++)
        for (int x = 0; x < CUR_W; x++) {
            int hit = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++)
                    hit += inside((x - CUR_OX) * 4 + sx, (y - CUR_OY) * 4 + sy);
            g_cur_white[y * CUR_W + x] = (u8)(hit * 255 / 16);
        }
    for (int y = 0; y < CUR_H; y++)
        for (int x = 0; x < CUR_W; x++) {
            int m = 0;
            for (int dy = -2; dy <= 2; dy += 2)
                for (int dx = -2; dx <= 2; dx += 2) {
                    int xx = x - dx, yy = y - dy;
                    if (xx >= 0 && xx < CUR_W && yy >= 0 && yy < CUR_H && g_cur_white[yy * CUR_W + xx] > m)
                        m = g_cur_white[yy * CUR_W + xx];
                }
            g_cur_black[y * CUR_W + x] = (u8)m;
        }
    g_cur_ready = true;
}

UI_BX void ui_paint_cursor(void)
{
    if (!ui_m.ptr_active)
        return;
    if (!g_cur_ready)
        build_cursor();
    int x = ui_m.ptr_x - CUR_OX, y = ui_m.ptr_y - CUR_OY;
    ui_blit_a8(x, y, g_cur_black, CUR_W, CUR_H, 0x000000, 255);
    ui_blit_a8(x, y, g_cur_white, CUR_W, CUR_H, 0xffffff, 255);
}
