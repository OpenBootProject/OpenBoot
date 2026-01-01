/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Boot page: OS picker row, detail card, status rail, latest events. Device px (logical x 2). */
#include "ui_draw.h"

#define UI_STATIC static UI_BX

enum { TILE = 352, TGAP = 112, TILE_Y = 372 };

UI_BX int ui_boot_hit(int x, int y)
{
    const int cx = UI_W / 2, total = UI_ENTRIES * TILE + (UI_ENTRIES - 1) * TGAP, x0 = cx - total / 2;
    const int dx1 = cx + 1120, dy0 = 1072;
    if (x >= dx1 - 744 && x < dx1 - 56 && y >= dy0 + 56 && y < dy0 + 152)
        return 20;
    for (int i = 0; i < UI_ENTRIES; i++) {
        int tx = x0 + i * (TILE + TGAP);
        int ax = tx + TILE / 2 - x, ay = 908 - y;
        if (i == ui_m.sel && ax * ax + ay * ay <= 50 * 50)
            return 10 + i;
        if (x >= tx && x < tx + TILE && y >= TILE_Y && y < 850)
            return i;
    }
    return -1;
}

/* What the picker row last painted: selections that may still be on screen (bit per entry) and a signature of each
 * entry's tile column (enabled flag + name + subtitle). A selection change then repaints only the columns whose look
 * can differ plus the detail card, not the whole picker area. Both are conservative: they only ever grow between
 * calls, so a column that might show stale pixels is always included. */
static u8 g_sel_shown;
static u32 g_col_sig[UI_ENTRIES];

UI_STATIC u32 col_sig(const struct ui_entry *e)
{
    u32 h = e->enabled ? 0x9e3779b1u : 1u;
    for (int i = 0; i < 24 && e->name[i]; i++)
        h = (h ^ (u8)e->name[i]) * 16777619u;
    h = (h ^ 0xffu) * 16777619u;
    for (int i = 0; i < 40 && e->sub[i]; i++)
        h = (h ^ (u8)e->sub[i]) * 16777619u;
    for (int i = 0; i < 12 && e->badge[i]; i++) /* the "default" mark sits on the tile */
        h = (h ^ (u8)e->badge[i]) * 16777619u;
    return h;
}

UI_STATIC void dirty_column(int i)
{
    const int cx = UI_W / 2, total = UI_ENTRIES * TILE + (UI_ENTRIES - 1) * TGAP, tx = cx - total / 2 + i * (TILE + TGAP);
    /* glow 48 px around the tile, labels (TILE + 100 wide, centred) and the arrow circle below */
    ui_dirty(ui_r(tx - 60, TILE_Y - 56, tx + TILE + 60, 956));
}

UI_BX void ui_dirty_selection(void)
{
    u8 want = (u8)(g_sel_shown | (1u << ui_m.sel));
    for (int i = 0; i < UI_ENTRIES; i++)
        if (((want >> i) & 1) || col_sig(&ui_m.entries[i]) != g_col_sig[i])
            dirty_column(i);
    g_sel_shown = (u8)(1u << ui_m.sel);
    ui_dirty(ui_r(608, 1072, 2848, 1432)); /* detail card (its shadow does not depend on the entry) */
}

UI_BX void ui_dirty_log_tail(void)
{
    if (ui_m.page == UIP_BOOT)
        ui_dirty(ui_r(608, 1712, 2848, 1980));
    else if (ui_m.page == UIP_INIT)
        ui_dirty(ui_r(928, 1600, 2528, 1830));
}

UI_STATIC void glow(int x0, int y0, int x1, int y1, int r, u32 rgb)
{
    if (!ui_clip_hits(x0 - 48, y0 - 48, x1 + 48, y1 + 48))
        return;
    for (int i = 6; i >= 1; i--) {
        int e = i * 8;
        ui_d_rr(x0 - e, y0 - e, x1 + e, y1 + e, r + e, rgb, 8);
    }
}

UI_STATIC void volume_tile(int x, int y, int kind, bool sel, bool disabled)
{
    const int s = TILE, R = 80, cx = x + s / 2, cy = y + s / 2;
    if (!ui_clip_hits(x - 48, y - 48, x + s + 48, y + s + 66))
        return; /* glow (48) and shadow (44, shifted down 22) are the widest reach */
    /* the tile body is opaque: a tile of the screen lying wholly inside it (corner-free cross) needs no glow/shadow */
    if (!ui_clip_inside(x, y + R, x + s, y + s - R) && !ui_clip_inside(x + R, y, x + s - R, y + s)) {
        if (sel)
            glow(x, y, x + s, y + s, R, C_ACCENT);
        ui_shadow(ui_r(x, y, x + s, y + s), R, 44, 150);
    }
    ui_vgrad_rrect(ui_r(x, y, x + s, y + s), R, disabled ? C_TILE_OFF_TOP : C_TILE_TOP, disabled ? C_TILE_OFF_BOT : C_TILE_BOT);
    ui_d_ring(x, y, x + s, y + s, R, sel ? 6 : 2, sel ? C_ACCENT_HI : C_BORDER_HI, 255);
    ui_sheen(ui_r(x + 2, y + 2, x + s - 2, y + s - 2), R - 2, 34);
    u32 col = disabled ? C_DIM : C_FG;
    switch (kind) {
        case UIB_MAC: ui_d_icon(UII_PAW_84, cx - 84, cy - 92, col, 255); break;
        case UIB_WIN: ui_d_windows_logo(cx, cy, 156, disabled ? C_DIM : C_FG2); break;
        case UIB_USB: /* a stick: the plug on top of the body, two contacts in the plug */
            ui_d_rr(cx - 36, cy - 104, cx + 36, cy - 30, 10, disabled ? C_DIM : C_FG2, 255);
            ui_d_rr(cx - 62, cy - 40, cx + 62, cy + 96, 26, col, 255);
            ui_d_rr(cx - 22, cy - 88, cx - 10, cy - 60, 4, C_TILE_BOT, 255);
            ui_d_rr(cx + 10, cy - 88, cx + 22, cy - 60, 4, C_TILE_BOT, 255);
            break;
        case UIB_FW: ui_d_icon(UII_TERMINAL_80, cx - 80, cy - 80, disabled ? C_DIM : C_GREEN_HI, 255); break;
        default: ui_d_icon(UII_GEAR_84, cx - 84, cy - 84, C_FG2, 255); break;
    }
}

UI_STATIC void time_tenths(char *tm, u32 ms) { ui_d_time(tm, ms, 1); }

UI_BX void ui_paint_boot(void)
{
    const int cx = UI_W / 2;
    ui_d_text(cx, 220, UIF_DISP26_SB, C_FG, "Choose an operating system", ANCHOR_M, 0);
    ui_d_text(cx, 284, UIF_SANS14_M, C_MUTED, ui_m.note, ANCHOR_M, 1600);

    const int total = UI_ENTRIES * TILE + (UI_ENTRIES - 1) * TGAP, x0 = cx - total / 2;
    bool picker = ui_clip_hits(0, TILE_Y - 60, UI_W, 980); /* tiles, glow, labels, arrow */
    if (picker)
        g_sel_shown |= (u8)(1u << ui_m.sel);
    for (int i = 0; picker && i < UI_ENTRIES; i++) {
        const struct ui_entry *e = &ui_m.entries[i];
        g_col_sig[i] = col_sig(e);
        int x = x0 + i * (TILE + TGAP);
        bool sel = ui_m.sel == i;
        volume_tile(x, TILE_Y, i, sel, !e->enabled);
        if (e->badge[0] && ui_clip_hits(x, TILE_Y, x + TILE, TILE_Y + 100))
            ui_d_pill(x + 28, TILE_Y + 28, e->badge, UIF_SANS11_SB, C_GREEN_HI, C_TINT_GREEN, 36, 16, 0, C_GREEN);
        ui_d_text(x + TILE / 2, 780, UIF_SANS16_SB, sel ? C_FG : e->enabled ? C_FG2 : C_DIM, e->name, ANCHOR_M, TILE + 100);
        ui_d_text(x + TILE / 2, 824, UIF_SANS12_M, C_MUTED, e->sub, ANCHOR_M, TILE + 100);
        if (sel) {
            int ax = x + TILE / 2, ay = 908;
            ui_d_circle(ax, ay, 38, C_ACCENT, 255);
            ui_d_ring(ax - 38, ay - 38, ax + 38, ay + 38, 38, 2, C_ACCENT_HI, 255);
            ui_d_icon(UII_ARROW_R_20, ax - 20, ay - 20, C_ON_ACCENT, 255);
        }
    }

    if (ui_m.banner[0] && ui_clip_hits(0, 984, UI_W, 1056)) /* why the stored default starts nothing, under the row */
        ui_d_text(cx, 1030, UIF_SANS13_M, C_WARN, ui_m.banner, ANCHOR_M, 2200);

    /* detail card for the selected entry */
    const struct ui_entry *e = &ui_m.entries[ui_m.sel];
    const int dx0 = cx - 1120, dx1 = cx + 1120, dy0 = 1072, dy1 = 1432;
    if (ui_clip_hits(dx0 - 40, dy0 - 40, dx1 + 40, dy1 + 60)) { /* card + shadow (28 + 14 down) */
        ui_d_panel(dx0, dy0, dx1, dy1, 28, true);
        int tx = dx0 + 56;
        if (ui_m.sel == UIB_WIN) {
            ui_d_windows_logo(dx0 + 88, dy0 + 80, 52, C_FG2);
            tx = dx0 + 140;
        }
        int nw = ui_d_text_w(tx, dy0 + 80, UIF_DISP20_SB, C_FG, e->name, ANCHOR_L, 0);
        if (e->badge[0])
            ui_d_pill(tx + nw + 28, dy0 + 58, e->badge, UIF_SANS12_SB, C_GREEN_HI, C_TINT_GREEN, 44, 20, 0, C_GREEN);
        static const char keys[4][9] = {"Loader", "Handoff", "Cores", "Security"};
        for (int i = 0; i < 4; i++) {
            int yy = dy0 + 168 + i * 48;
            ui_d_text(dx0 + 56, yy, UIF_SANS13_M, C_MUTED, keys[i], ANCHOR_L, 0);
            ui_d_text(dx0 + 236, yy, UIF_MONO12_R, C_FG2, e->val[i], ANCHOR_L, 1100);
        }
        const int bx0 = dx1 - 744, bx1 = dx1 - 56;
        ui_d_rr(bx0, dy0 + 56, bx1, dy0 + 152, 24, C_ACCENT, 255);
        ui_d_ring(bx0, dy0 + 56, bx1, dy0 + 152, 24, 2, C_ACCENT_HI, 255);
        ui_d_text(bx0 + 48, dy0 + 105, UIF_SANS16_SB, C_ON_ACCENT, e->btn, ANCHOR_L, 520);
        ui_d_keycap(bx1 - 112, dy0 + 80, "\xe2\x8f\x8e", 48, C_ON_ACCENT);
        if (ui_m.autoboot_total) {
            char cd[64];
            char *o = ui_d_cat(cd, "Starting ");
            if (ui_m.default_idx >= 0)
                o = ui_d_cat(o, ui_m.entries[ui_m.default_idx].name);
            o = ui_d_cat(o, " in ");
            u32 v = ui_m.autoboot_left;
            if (v >= 10)
                *o++ = '0' + v / 10;
            *o++ = '0' + v % 10;
            *o++ = ' ';
            *o++ = 's';
            *o = 0;
            ui_d_text(bx0, dy0 + 212, UIF_SANS13_M, C_FG2, cd, ANCHOR_L, 0);
            ui_d_text(bx1, dy0 + 212, UIF_SANS12_M, C_MUTED, "Space: menu", ANCHOR_R, 0);
            ui_d_progress(bx0, dy0 + 240, bx1, 12, (bx1 - bx0) * (ui_m.autoboot_total - ui_m.autoboot_left) / ui_m.autoboot_total,
                          C_ACCENT);
        } else {
            ui_d_text(bx0, dy0 + 212, UIF_SANS13_M, C_FG2, ui_m.autoboot_set ? "Autoboot on" : "Autoboot off", ANCHOR_L, 0);
        }
        ui_d_text(bx0, dy0 + 340, UIF_SANS12_M, C_DIM, "D make default  \xc2\xb7  A autoboot on / off  \xc2\xb7  Space menu", ANCHOR_L, bx1 - bx0);
        if (e->last[0])
            ui_d_text(bx0, dy0 + 304, UIF_SANS12_M, C_DIM, e->last, ANCHOR_L, bx1 - bx0);
    }

    /* status rail */
    static const struct { char label[10]; u8 icon; } rail[UIS_FIELDS] = {
        {"SPTM", UII_SHIELD_16}, {"CPU", UII_CPU_16}, {"USB link", UII_USB_16}, {"Input", UII_KEYBOARD_16},
        {"Display", UII_MONITOR_16}};
    const int ry0 = 1480, rh = 192, gap = 28, rw = 2240, tile_w = (rw - 4 * gap) / UIS_FIELDS, rl = cx - rw / 2;
    if (ui_clip_hits(0, ry0 - 8, UI_W, ry0 + rh + 8)) {
        for (int i = 0; i < UIS_FIELDS; i++) {
            int tx0 = rl + i * (tile_w + gap);
            bool valid = (ui_st.valid >> i) & 1;
            u32 dot = !valid ? C_DIM : (i == UIS_INPUT && ui_st.input_mask <= 1) ? C_WARN : C_GREEN;
            char val[28];
            ui_d_panel(tx0, ry0, tx0 + tile_w, ry0 + rh, 24, false);
            ui_d_icon(rail[i].icon, tx0 + 32, ry0 + 30, C_MUTED, 255);
            ui_d_text(tx0 + 80, ry0 + 46, UIF_SANS12_M, C_MUTED,
                      i == UIS_SPTM && ui_st.el2 ? "EL2" : rail[i].label, ANCHOR_L, 0);
            ui_d_circle(tx0 + tile_w - 40, ry0 + 46, 8, dot, 255);
            ui_d_text(tx0 + 32, ry0 + 104, UIF_DISP20_SB, C_FG, ui_status_text(i, val, sizeof(val)), ANCHOR_L, tile_w - 48);
            ui_d_text(tx0 + 32, ry0 + 152, UIF_SANS12_M, C_MUTED, ui_st.tile_sub[i], ANCHOR_L, tile_w - 48);
        }
    }

    /* latest events (newest first) */
    const int ey0 = ry0 + rh + 40;
    if (!ui_clip_hits(0, ey0 - 8, UI_W, ey0 + 268 + 8))
        return;
    ui_d_panel(dx0, ey0, dx1, ey0 + 268, 24, false);
    ui_d_text(dx0 + 40, ey0 + 48, UIF_SANS13_SB, C_FG2, "Latest events", ANCHOR_L, 0);
    ui_d_text(2728, ey0 + 48, UIF_SANS12_M, C_MUTED, "Open Logs", ANCHOR_R, 0);
    ui_d_keycap(2748, ey0 + 24, "F2", 44, C_FG2);
    u32 shown = 0;
    for (u32 n = ui_m.log_count; n && shown < 3; n--) {
        const struct ui_log_rec *r = ui_log_get(n - 1);
        if (!(ui_m.level_mask & (1u << r->level)))
            continue;
        int yy = ey0 + 104 + (int)shown * 52;
        char tm[12];
        time_tenths(tm, r->t_ms);
        static const char lv[4][6] = {"DEBUG", "INFO", "WARN", "ERROR"};
        ui_d_text(dx0 + 40, yy, UIF_MONO12_R, C_DIM, tm, ANCHOR_L, 0);
        ui_d_text(dx0 + 180, yy, UIF_MONO12_M, r->level == UIL_WARN ? C_WARN : r->level == UIL_ERROR ? C_RED : C_INFO,
                  lv[r->level], ANCHOR_L, 0);
        ui_d_text(dx0 + 284, yy, UIF_MONO12_M, C_MUTED, r->src, ANCHOR_L, 0);
        ui_d_text(dx0 + 400, yy, UIF_MONO12_R, C_FG2, r->msg, ANCHOR_L, dx1 - dx0 - 440);
        shown++;
    }
}
