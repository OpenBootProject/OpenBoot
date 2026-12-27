/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Top bar, tab strip, bottom hint bar, page dispatch. Coordinates in device px (logical x 2). */
#include "ui_draw.h"

#define UI_STATIC static UI_BX

struct hint { char a[8], b[8], label[20]; };
struct hint_set { u8 n; struct hint h[6]; };

/* indexed by enum ui_page; no pointers */
static const struct hint_set hints[5] = {
    [UIP_INIT] = {1, {{"Esc", "", "Skip animation"}}},
    [UIP_BOOT] = {5, {{"\xe2\x86\x90", "\xe2\x86\x92", "Select"}, {"\xe2\x8f\x8e", "", "Boot"},
                      {"Space", "", "Cancel auto-boot"}, {"Tab", "", "Next page"}, {"O", "", "Options"}}},
    [UIP_LOGS] = {6, {{"\xe2\x86\x91", "\xe2\x86\x93", "Scroll"}, {"PgUp", "PgDn", "Page"}, {"End", "", "Follow"},
                      {"/", "", "Search"}, {"L", "", "Level filter"}, {"Esc", "", "Back"}}},
    [UIP_SYSTEM] = {2, {{"R", "", "Refresh"}, {"Esc", "", "Back"}}},
    [UIP_SETTINGS] = {6, {{"\xe2\x86\x91", "\xe2\x86\x93", "Move"}, {"\xe2\x86\x90", "\xe2\x86\x92", "Change"},
                          {"\xe2\x8f\x8e", "", "Edit"}, {"Tab", "", "Category"}, {"S", "", "Save"},
                          {"Esc", "", "Back"}}},
};

struct tab { char name[10]; char fk[3]; u8 icon; };
static const struct tab tabs[4] = {
    {"Boot", "F1", UII_POWER_16}, {"Logs", "F2", UII_LIST_16}, {"System", "F3", UII_CPU_16},
    {"Settings", "F4", UII_SLIDERS_16},
};

/* The camera housing ("notch") hides the top centre of the screen: the tab strip is two pills (Boot, Logs | System, Settings)
 * with a 560 px gap between them. */
enum { TAB_W = 268, TAB_H = 72, TAB_PILL = TAB_W * 2 + 16, TAB_GAP = 560 };

UI_STATIC int tab_x(int i)
{
    return i < 2 ? UI_W / 2 - TAB_GAP / 2 - TAB_PILL + 8 + i * TAB_W : UI_W / 2 + TAB_GAP / 2 + 8 + (i - 2) * TAB_W;
}

UI_BX int ui_chrome_tab_hit(int x, int y)
{
    if (y < 32 || y >= 32 + TAB_H)
        return -1;
    for (int i = 0; i < 4; i++) {
        int bx = tab_x(i);
        if (x >= bx && x < bx + TAB_W)
            return i;
    }
    return -1;
}

UI_BX void ui_paint_chrome(void)
{
    if (!ui_clip_hits(0, 0, UI_W, 124) && !ui_clip_hits(0, UI_H - 108, UI_W, UI_H))
        return; /* neither bar touches this tile */
    const int page = ui_m.page;
    const int active = page >= UIP_BOOT ? page - UIP_BOOT : -1;
    /* the tab order is Boot, Logs, System, Settings = pages 1..4 */

    ui_d_hline(0, UI_W, 120, C_BORDER);
    ui_d_icon(UII_PAW_22, 56, 38, C_FG, 255);
    { /* the wordmark of the logo: "Open" silver, "Boot" amber */
        const int wx = 124, wy = 38; /* both halves share one box: same origin */
        ui_d_icon(UII_WORDMARK_OPEN_22, wx, wy, C_FG2, 255);
        ui_d_icon(UII_WORDMARK_BOOT_22, wx, wy, C_BRAND, 255);
    }
    ui_d_pill(380, 38, ui_board_max ? "M5 Max \xc2\xb7 T6050" : "M5 Pro \xc2\xb7 T6050", UIF_SANS12_M, C_MUTED, C_SURF, 44, 20, C_BORDER, 0);

    const int tw = TAB_W, th = TAB_H;
    for (int g = 0; g < 2; g++) {
        int x0 = g ? UI_W / 2 + TAB_GAP / 2 : UI_W / 2 - TAB_GAP / 2 - TAB_PILL;
        ui_d_rr(x0, 24, x0 + TAB_PILL, 24 + th + 16, (th + 16) / 2, C_SURF, 255);
        ui_d_ring(x0, 24, x0 + TAB_PILL, 24 + th + 16, (th + 16) / 2, 2, C_BORDER, 255);
    }
    for (int i = 0; i < 4; i++) {
        int bx = tab_x(i);
        bool on = active == i;
        if (on) {
            ui_d_rr(bx, 32, bx + tw, 32 + th, th / 2, C_SURF3, 255);
            ui_d_ring(bx, 32, bx + tw, 32 + th, th / 2, 2, C_BORDER_HI, 255);
        }
        u32 col = on ? C_FG : (active >= 0 ? C_MUTED : C_DIM);
        ui_d_icon(tabs[i].icon, bx + 32, 32 + th / 2 - 16, col, 255);
        ui_d_text(bx + 80, 32 + th / 2 + 1, on ? UIF_SANS14_SB : UIF_SANS14_M, col, tabs[i].name, ANCHOR_L, 0);
        ui_d_text(bx + tw - 24, 32 + th / 2 + 1, UIF_MONO10_R, C_DIM, tabs[i].fk, ANCHOR_R, 0);
    }

    char up[16];
    up[0] = 'T';
    up[1] = '+';
    ui_d_time(up + 2, ui_clock_ms(), 1);
    if (ui_st.el2) {
        up[9] = ' ';
        up[10] = "0123456789abcdef"[(ui_heartbeat() >> 4) & 0xf];
        up[11] = 0;
    }
    int x = UI_W - 56;
    ui_d_text(x, 61, UIF_MONO12_R, C_MUTED, up, ANCHOR_R, 0);
    x -= ui_text_width(UIF_MONO12_R, up) + 44;
    u32 in_col = ((ui_st.valid >> UIS_INPUT) & 1) && ui_st.input_mask > 1 ? C_GREEN : C_WARN;
    u32 usb_col = ((ui_st.valid >> UIS_USB) & 1) && ui_st.usb_state ? C_GREEN : C_DIM;
    u32 sp_col = ((ui_st.valid >> UIS_SPTM) & 1) && (ui_st.sptm_online || ui_st.el2) ? C_GREEN : C_DIM;
    const char *lab[3] = {"Input", "USB", ui_st.el2 ? "EL2" : "SPTM"};
    u32 cols[3] = {in_col, usb_col, sp_col};
    for (int i = 0; i < 3; i++) {
        ui_d_text(x, 61, UIF_SANS12_M, C_MUTED, lab[i], ANCHOR_R, 0);
        x -= ui_text_width(UIF_SANS12_M, lab[i]) + 24;
        ui_d_circle(x, 61, 7, cols[i], 255);
        x -= 36;
    }
    if (ui_st.exc_count) { /* the global exception handler caught something: red, left of the other dots */
        ui_d_text(x, 61, UIF_SANS12_SB, C_RED, "Fault", ANCHOR_R, 0);
        x -= ui_text_width(UIF_SANS12_SB, "Fault") + 24;
        ui_d_circle(x, 61, 7, C_RED, 255);
    }

    const int by = UI_H - 104;
    ui_d_hline(0, UI_W, by, C_BORDER);
    const struct hint_set *hs = &hints[page];
    x = 56;
    for (int i = 0; i < hs->n; i++) {
        x = ui_d_keycap(x, by + 30, hs->h[i].a, 44, C_FG2);
        if (hs->h[i].b[0]) {
            x += 8;
            x = ui_d_keycap(x, by + 30, hs->h[i].b, 44, C_FG2);
        }
        ui_d_text(x + 16, by + 53, UIF_SANS13_M, C_MUTED, hs->h[i].label, ANCHOR_L, 0);
        x += 16 + ui_text_width(UIF_SANS13_M, hs->h[i].label) + 44;
    }
    ui_d_text(UI_W - 56, by + 53, UIF_MONO12_R, C_DIM, ui_st.build, ANCHOR_R, 0);
}

/* The diagnostics band over the bottom of the page (ui.h): a dark red panel above the key hints, one line per set slot, in a mono font that fits ~190 characters. */
UI_BX void ui_paint_diag(void)
{
    const int y0 = 1900, y1 = UI_H - 112, x0 = 48, x1 = UI_W - 48;
    int n = 0, yy = y0 + 56;

    if (!ui_clip_hits(0, y0 - 8, UI_W, y1 + 8))
        return;
    for (u32 i = 0; i < UI_DIAG_LINES; i++)
        n += ui_diag_line(i)[0] != 0;
    if (!n)
        return;
    ui_d_rr(x0, y0, x1, y1, 20, C_TINT_RED, 255);
    ui_d_ring(x0, y0, x1, y1, 20, 3, C_RED, 255);
    for (u32 i = 0; i < UI_DIAG_LINES; i++) {
        if (!ui_diag_line(i)[0])
            continue;
        ui_d_text(x0 + 32, yy, UIF_MONO12_M, C_FG, ui_diag_line(i), ANCHOR_L, x1 - x0 - 64);
        yy += 48;
    }
}

UI_BX void ui_paint_current(void)
{
    ui_paint_chrome();
    switch (ui_m.page) {
        case UIP_INIT: ui_paint_init(); break;
        case UIP_BOOT: ui_paint_boot(); break;
        case UIP_LOGS: ui_paint_logs(); break;
        case UIP_SYSTEM: ui_paint_system(); break;
        case UIP_SETTINGS: ui_paint_settings(); break;
        default: break;
    }
    ui_paint_diag();
    ui_paint_cursor();
}

