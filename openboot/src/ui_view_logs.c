/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Logs page: list (paged in follow mode), level/source counters, search box. Device px (logical x 2). */
#include "ui_draw.h"

#define UI_STATIC static UI_BX

static u16 g_vis[UI_LOG_CAP];

UI_STATIC void checkbox(int x, int y, bool on, u32 col)
{
    if (on) {
        ui_d_rr(x, y, x + 36, y + 36, 10, col, 255);
        ui_d_icon(UII_CHECK_13, x + 5, y + 5, col == C_ACCENT || col == C_WARN ? C_ON_ACCENT : C_WHITE, 255);
    } else {
        ui_d_rr(x, y, x + 36, y + 36, 10, C_SURF, 255);
        ui_d_ring(x, y, x + 36, y + 36, 10, 2, C_BORDER_HI, 255);
    }
}

UI_STATIC void toggle(int x, int y, bool on)
{
    const int w = 80, h = 48;
    ui_d_rr(x, y, x + w, y + h, h / 2, on ? C_GREEN : C_SURF3, 255);
    if (!on)
        ui_d_ring(x, y, x + w, y + h, h / 2, 2, C_BORDER_HI, 255);
    ui_d_circle(on ? x + w - h / 2 - 6 : x + h / 2 + 6, y + h / 2, h / 2 - 6, C_WHITE, 255);
}

UI_STATIC u32 level_col(u8 lv)
{
    return lv == UIL_ERROR ? C_RED : lv == UIL_WARN ? C_WARN : lv == UIL_DEBUG ? C_DIM : C_INFO;
}

UI_BX int ui_logs_search_hit(int x, int y) { return x >= 2200 && x < 2736 && y >= 160 && y < 236; }

UI_BX int ui_logs_hit(int x, int y)
{
    const int sx0 = 2768, sx1 = 3400;
    if (x >= 1950 && x < 2200 && y >= 140 && y < 256)
        return 1;
    if (x >= sx0 + 44 && x < sx1 - 44) {
        for (int i = 0; i < 4; i++)
            if (y >= 404 + i * 68 - 34 && y < 404 + i * 68 + 34) /* rows are 68 px apart: contiguous, no dead gaps */
                return 10 + i;
        for (int i = 0; i < 10; i++)
            if (y >= 836 + i * 62 - 30 && y < 836 + i * 62 + 30)
                return 20 + i;
        if (y >= 1740 && y < 1808)
            return 40;
        if (y >= 1832 && y < 1900)
            return 41;
    }
    if (x >= 56 && x < 2700 && y >= 366 && y < 2052) {
        int row = (y - 366) * 10 / 432;
        if (row >= 0 && row < UI_LOG_ROWS)
            return 100 + row;
    }
    return -1;
}

UI_BX void ui_paint_logs(void)
{
    static const char lvname[4][6] = {"DEBUG", "INFO", "WARN", "ERROR"};
    const bool hit_head = ui_clip_hits(0, 130, UI_W, 260);
    const bool hit_list = ui_clip_hits(UI_LIST_X0 - 32, UI_LIST_Y0 - 32, UI_LIST_X1 + 40, UI_LIST_Y1 + 70);
    const bool hit_side = ui_clip_hits(2736, UI_LIST_Y0 - 32, 3440, UI_LIST_Y1 + 70);
    if (!hit_head && !hit_list && !hit_side)
        return;
    u32 vc = ui_log_visible(g_vis, UI_LOG_CAP);

    /* header */
    int w = ui_d_text_w(56, 200, UIF_DISP26_SB, C_FG, "Logs", ANCHOR_L, 0);
    if (hit_head) {
    char sub[64];
    char *o = ui_d_u32(sub, ui_m.log_count);
    o = ui_d_cat(o, " lines \xc2\xb7 ring buffer 64 KiB \xc2\xb7 ");
    o = ui_d_u32(o, ui_m.log_dropped);
    o = ui_d_cat(o, " dropped");
    *o = 0;
    ui_d_text(56 + w + 32, 204, UIF_SANS13_M, C_MUTED, sub, ANCHOR_L, 0);
    ui_d_rr(2200, 160, 2736, 236, 20, C_SURF, 255);
    ui_d_ring(2200, 160, 2736, 236, 20, 2, ui_m.search_active ? C_ACCENT_HI : C_BORDER, 255);
    ui_d_icon(UII_SEARCH_17, 2228, 180, C_MUTED, 255);
    if (ui_m.search[0])
        ui_d_text(2280, 199, UIF_SANS14_M, C_FG, ui_m.search, ANCHOR_L, 360);
    else
        ui_d_text(2280, 199, UIF_SANS14_M, C_DIM, "Filter text\xe2\x80\xa6", ANCHOR_L, 0);
    ui_d_keycap(2676, 180, "/", 40, C_FG2);
    ui_d_text(2180, 199, UIF_SANS13_M, C_FG2, "Follow", ANCHOR_R, 0);
    toggle(2004, 174, ui_m.log_follow);
    }

    /* list panel */
    if (hit_list) {
    const int px0 = 56, px1 = 2736, py0 = 280, py1 = 2080;
    ui_d_panel(px0, py0, px1, py1, 28, true);
    static const struct { char t[8]; int x; } heads[4] = {{"TIME", 100}, {"LEVEL", 312}, {"SOURCE", 484}, {"MESSAGE", 664}};
    for (int i = 0; i < 4; i++)
        ui_d_text(heads[i].x, 324, UIF_SANS11_SB, C_DIM, heads[i].t, ANCHOR_L, 0);
    ui_d_hline(px0 + 2, px1 - 2, 364, C_BORDER);
    for (int row = 0; row < UI_LOG_ROWS; row++) {
        s32 k = ui_m.log_top + row;
        if (k >= (s32)vc)
            break;
        int yy = 388 + row * 432 / 10;
        if (!ui_clip_hits(0, yy - 24, UI_W, yy + 24))
            continue; /* a tile is 32 px high: skip the ~37 rows that cannot touch it */
        const struct ui_log_rec *r = ui_log_get(g_vis[k]);
        if (r->level >= UIL_WARN)
            ui_d_rr(72, yy - 20, 2680, yy + 20, 10, level_col(r->level), 20);
        if (k == ui_m.log_sel) {
            ui_d_rr(72, yy - 20, 2680, yy + 20, 10, C_ACCENT, 17);
            ui_d_rr(72, yy - 18, 78, yy + 18, 3, C_ACCENT_HI, 255);
        }
        char tm[12];
        ui_d_time(tm, r->t_ms, 3);
        if (ui_m.set.timestamps)
            ui_d_text(100, yy, UIF_MONO12_R, C_DIM, tm, ANCHOR_L, 0);
        ui_d_text(312, yy, UIF_MONO12_B, level_col(r->level), lvname[r->level], ANCHOR_L, 0);
        ui_d_text(484, yy, UIF_MONO12_M, C_MUTED, r->src, ANCHOR_L, 160);
        ui_d_text(664, yy, UIF_MONO12_R, r->level == UIL_DEBUG ? C_DIM : C_FG2, r->msg, ANCHOR_L, 1950);
    }
    /* scrollbar with warning/error marks */
    const int sx = 2700, st = 388, sb = 2052, sh = sb - st;
    ui_d_rr(sx, st, sx + 12, sb, 6, C_SURF2, 255);
    u32 span = vc > UI_LOG_ROWS ? vc : UI_LOG_ROWS;
    if (vc > UI_LOG_ROWS) { /* a thumb exists only when the list does not fit */
        int th = sh * UI_LOG_ROWS / (int)span, ty = st + sh * ui_m.log_top / (int)span;
        if (ty + th > sb)
            ty = sb - th; /* the last page starts mid-list: keep the thumb inside the track */
        ui_d_rr(sx, ty, sx + 12, ty + th, 6, C_BORDER_HI, 255);
    }
    for (u32 k = 0; k < vc; k++) {
        const struct ui_log_rec *r = ui_log_get(g_vis[k]);
        if (r->level >= UIL_WARN)
            ui_d_rr(sx - 6, st + sh * (int)k / (int)span, sx + 18, st + sh * (int)k / (int)span + 4, 2,
                    level_col(r->level), 255);
    }

    }

    /* sidebar: levels, sources, mirror */
    if (!hit_side)
        return;
    const int sx0 = 2768, sx1 = 3400;
    ui_d_panel(sx0, UI_LIST_Y0, sx1, UI_LIST_Y1, 28, true);
    ui_d_text(sx0 + 44, 332, UIF_SANS13_SB, C_FG, "Levels", ANCHOR_L, 0);
    static const struct { char n[8]; u8 lv; } lv[4] = {{"Error", UIL_ERROR}, {"Warning", UIL_WARN},
                                                       {"Info", UIL_INFO}, {"Debug", UIL_DEBUG}};
    for (int i = 0; i < 4; i++) {
        int yy = 404 + i * 68;
        bool on = (ui_m.level_mask >> lv[i].lv) & 1;
        char cnt[12];
        char *c = ui_d_u32(cnt, ui_log_level_count(lv[i].lv));
        *c = 0;
        checkbox(sx0 + 44, yy - 18, on, on ? level_col(lv[i].lv) : C_ACCENT);
        ui_d_circle(sx0 + 116, yy, 8, level_col(lv[i].lv), 255);
        ui_d_text(sx0 + 144, yy, UIF_SANS14_M, on ? C_FG2 : C_MUTED, lv[i].n, ANCHOR_L, 0);
        ui_d_text(sx1 - 44, yy, UIF_MONO12_R, C_MUTED, cnt, ANCHOR_R, 0);
    }
    ui_d_hline(sx0 + 2, sx1 - 2, 708, C_BORDER);
    ui_d_text(sx0 + 44, 764, UIF_SANS13_SB, C_FG, "Sources", ANCHOR_L, 0);
    char names[10][8];
    u32 counts[10];
    int ns = ui_log_sources(names, counts, 10);
    for (int i = 0; i < ns; i++) {
        int yy = 836 + i * 62;
        char cnt[12];
        char *c = ui_d_u32(cnt, counts[i]);
        *c = 0;
        bool shown = !ui_src_hidden(names[i]);
        checkbox(sx0 + 44, yy - 18, shown, C_ACCENT);
        ui_d_text(sx0 + 116, yy, UIF_MONO12_M, shown ? C_FG2 : C_MUTED, names[i], ANCHOR_L, 0);
        ui_d_text(sx1 - 44, yy, UIF_MONO12_R, C_MUTED, cnt, ANCHOR_R, 0);
    }
    ui_d_hline(sx0 + 2, sx1 - 2, 1492, C_BORDER);
    ui_d_text(sx0 + 44, 1548, UIF_SANS13_SB, C_FG, "Mirror to host", ANCHOR_L, 0);
    bool host = (ui_st.valid >> UIS_INPUT) & 1;
    ui_d_circle(sx0 + 56, 1624, 9, host ? C_GREEN : C_DIM, 255);
    ui_d_text(sx0 + 84, 1624, UIF_SANS13_M, C_FG2, host ? "M1 debugger attached" : "No host attached", ANCHOR_L, 0);
    ui_d_text(sx0 + 44, 1676, UIF_SANS12_M, C_MUTED, "Streaming new lines as they arrive", ANCHOR_L, 0);
    static const char btn[3][24] = {"Clear buffer", "Pause (freeze view)", "Resume (live)"};
    for (int i = 0; i < 2; i++) {
        int by = 1740 + i * 92;
        ui_d_rr(sx0 + 44, by, sx1 - 44, by + 68, 18, C_SURF3, 255);
        ui_d_ring(sx0 + 44, by, sx1 - 44, by + 68, 18, 2, C_BORDER_HI, 255);
        ui_d_text((sx0 + sx1) / 2, by + 35, UIF_SANS13_M, C_FG2, btn[i == 1 && ui_m.paused ? 2 : i], ANCHOR_M, 0);
    }
}
