/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* System page: 3x3 grid of state cards. Device px (logical x 2). */
#include "ui_draw.h"

#define UI_STATIC static UI_BX

enum { GX0 = 56, GY0 = 280, CW = 1090, CHH = 584, GAP = 36 };

static const struct { char title[24]; u8 icon; } card_meta[UI_SYS_CARDS] = {
    {"Machine", UII_INFO_18}, {"CPU", UII_CPU_18}, {"Secure monitor", UII_SHIELD_18}, {"Memory map", UII_MEMORY_18},
    {"Display", UII_MONITOR_18}, {"USB debug link", UII_USB_18}, {"Input devices", UII_KEYBOARD_18},
    {"Storage & boot media", UII_DISK_18}, {"Build", UII_LOCK_18},
};

/* row labels per card (kv cards); mono value rows are marked in mono_mask */
static const char kv_keys[UI_SYS_CARDS][UI_SYS_ROWS][20] = {
    [SYSC_MACHINE] = {"Model", "Board", "SoC", "Boot volume", "Security policy", "iBoot"},
    [SYSC_SECURE] = {"SPTM", "TXM", "Lockdown", "Last exception", "Panics this boot", "KC VA slide"},
    [SYSC_DISPLAY] = {"Mode", "Stride", "Pages mapped", "Memory type", "Full-fill time", "UI render budget"},
    [SYSC_USB] = {"Controller", "Role", "Port", "Throughput", "Sessions", "Host"},
    [SYSC_STORAGE] = {"NVMe (ANS)", "Internal SSD", "Windows ESP", "Installer media", "Boot entries"},
    [SYSC_BUILD] = {"Version", "Image", "MD5", "Descriptor", "Flavor", "Uptime"},
};
static const u8 mono_mask[UI_SYS_CARDS] = {[SYSC_SECURE] = 1u << 5, [SYSC_BUILD] = (1u << 1) | (1u << 2)};
static const char input_keys[5][32] = {"Debug host (keys, pointer)", "Built-in keyboard (MTP)", "Trackpad (MTP firmware)",
                                       "USB keyboard / mouse (xHCI)", "Hold-key override D / W / O"};
static const char mem_keys[5][24] = {"SPTM/TXM carveout", "Boot kernel collection", "Framebuffer", "DMA / USB buffers", "Free"};

UI_STATIC int card_x(int i) { return GX0 + (i % 3) * (CW + GAP); }
UI_STATIC int card_y(int i) { return GY0 + (i / 3) * (CHH + GAP); }

UI_BX void ui_dirty_sys_card(int c)
{
    if (c >= 0 && c < UI_SYS_CARDS)
        ui_dirty(ui_r(card_x(c), card_y(c), card_x(c) + CW + 8, card_y(c) + CHH + 8));
}

UI_BX void ui_dirty_sys_row(int c, int r)
{
    int yy = card_y(c) + 132 + 16 + r * 68;
    ui_dirty(ui_r(card_x(c) + CW - 44 - 520, yy - 26, card_x(c) + CW - 30, yy + 26));
}

UI_STATIC u32 val_col(int c)
{
    return c == SC_GREEN ? C_GREEN_HI : c == SC_AMBER ? C_WARN : c == SC_MUTED ? C_MUTED : c == SC_DIM ? C_DIM : C_FG2;
}
UI_STATIC u32 dot_col(int c) { return c == SC_GREEN ? C_GREEN : c == SC_AMBER ? C_WARN : C_DIM; }

UI_BX void ui_paint_system(void)
{
    int w = ui_d_text_w(56, 200, UIF_DISP26_SB, C_FG, "System", ANCHOR_L, 0);
    ui_d_text(56 + w + 32, 204, UIF_SANS13_M, C_MUTED,
              "Live hardware and firmware state \xc2\xb7 refreshed every 1 s", ANCHOR_L, 0);
    for (int c = 0; c < UI_SYS_CARDS; c++) {
        const int x0 = card_x(c), y0 = card_y(c), x1 = x0 + CW, y1 = y0 + CHH;
        ui_d_panel(x0, y0, x1, y1, 28, true);
        ui_d_icon(card_meta[c].icon, x0 + 40, y0 + 36, C_MUTED, 255);
        ui_d_text(x0 + 92, y0 + 54, UIF_SANS14_SB, C_FG, card_meta[c].title, ANCHOR_L, 0);
        const char *st = ui_sys.state[c];
        if (st[0]) {
            u32 pc = ui_sys.state_col[c] == SP_GREEN ? C_GREEN : ui_sys.state_col[c] == SP_AMBER ? C_WARN : C_DIM;
            int pw = ui_text_width(UIF_SANS12_SB, st) + 56;
            ui_d_rr(x1 - 40 - pw, y0 + 30, x1 - 40, y0 + 78, 24, pc, 34);
            ui_d_circle(x1 - 40 - pw + 24, y0 + 54, 6, pc, 255);
            ui_d_text(x1 - 40 - pw + 42, y0 + 55, UIF_SANS12_SB, pc, st, ANCHOR_L, 0);
        }
        ui_d_hline(x0 + 2, x1 - 2, y0 + 100, C_BORDER);
        const int by = y0 + 132, x = x0 + 44, xr = x1 - 44, w2 = xr - x;
        switch (c) {
            case SYSC_CPU:
                for (int cl = 0; cl < 3; cl++) {
                    int yy = by + 24 + cl * 124;
                    char lab[10];
                    char *o = ui_d_cat(lab, "Cluster ");
                    *o++ = '0' + cl;
                    *o = 0;
                    ui_d_text(x, yy, UIF_SANS12_M, C_MUTED, lab, ANCHOR_L, 0);
                    for (int k = 0; k < 6; k++) {
                        int id = cl * 6 + k, bx = x + k * (w2 / 6), cw = w2 / 6 - 16;
                        bool on = ui_sys.cpu_state[id];
                        u32 fill = !on ? C_DIM : id == 0 ? C_ACCENT : C_GREEN;
                        ui_d_rr(bx, by + 52 + cl * 124, bx + cw, by + 116 + cl * 124, 16, fill, 48);
                        ui_d_ring(bx, by + 52 + cl * 124, bx + cw, by + 116 + cl * 124, 16, 2, fill, 255);
                        char nm[6];
                        char *n = nm;
                        if (id == 0)
                            n = ui_d_cat(n, "CPU0");
                        else
                            n = ui_d_u32(n, id);
                        *n = 0;
                        ui_d_text(bx + cw / 2, by + 85 + cl * 124, UIF_MONO12_M, !on ? C_DIM : id == 0 ? C_ACCENT_HI : C_GREEN_HI,
                                  nm, ANCHOR_M, 0);
                    }
                }
                ui_d_text(x, by + 404, UIF_SANS12_M, C_MUTED, "Secondary cores started via SPTM REGISTER_CPU + PMGR",
                          ANCHOR_L, w2);
                break;
            case SYSC_MEMORY: {
                static const u32 mcol[5] = {C_INFO, C_ACCENT, C_GREEN_HI, C_WARN, C_SURF3};
                ui_d_rr(x, by + 16, xr, by + 68, 14, C_SURF3, 255);
                int bx = x;
                for (int i = 0; i < 4; i++) {
                    if (ui_sys.mem_frac[i] == 0xff)
                        continue;
                    int ww = w2 * ui_sys.mem_frac[i] / 100;
                    if (ww < 8)
                        ww = 8;
                    ui_d_rr(bx, by + 16, bx + ww, by + 68, 6, mcol[i], 255);
                    bx += ww + 4;
                }
                for (int i = 0; i < 5; i++) {
                    int yy = by + 124 + i * 56;
                    ui_d_circle(x + 12, yy, 9, mcol[i], 255);
                    ui_d_text(x + 40, yy, UIF_SANS13_M, C_FG2, mem_keys[i], ANCHOR_L, 0);
                    ui_d_text(xr, yy, UIF_MONO12_R, C_MUTED, ui_sys.val[c][i], ANCHOR_R, 0);
                }
                break;
            }
            case SYSC_INPUT:
                for (int i = 0; i < 5; i++) {
                    int yy = by + 16 + i * 76;
                    u8 rc = ui_sys.rowcol[c][i];
                    ui_d_circle(x + 10, yy, 8, dot_col(rc), 255);
                    ui_d_text(x + 40, yy, UIF_SANS13_M, C_FG2, input_keys[i], ANCHOR_L, 0);
                    ui_d_text(xr, yy, UIF_SANS13_M, rc == SC_DIM ? C_MUTED : dot_col(rc), ui_sys.val[c][i], ANCHOR_R, 0);
                }
                break;
            default:
                for (int i = 0; i < UI_SYS_ROWS && kv_keys[c][i][0]; i++) {
                    int yy = by + 16 + i * 68;
                    ui_d_text(x, yy, UIF_SANS13_M, C_MUTED, kv_keys[c][i], ANCHOR_L, 0);
                    ui_d_text(xr, yy, (mono_mask[c] >> i) & 1 ? UIF_MONO12_R : UIF_SANS13_M, val_col(ui_sys.rowcol[c][i]),
                              ui_sys.val[c][i], ANCHOR_R, w2 - 260);
                }
                break;
        }
    }
}
