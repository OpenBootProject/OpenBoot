/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Init page: stage checklist + log tail. Device px. */
#include "ui_draw.h"

#define UI_STATIC static UI_BX

static const u8 stage_dt_pad = 0;

UI_BX void ui_dirty_stage(int id)
{
    if (ui_m.page != UIP_INIT)
        return;
    ui_dirty(ui_r(928, 624 + id * 100, 2528, 724 + id * 100)); /* the stage row */
    ui_dirty(ui_r(928, 1480, 2528, 1560));                     /* "N of 8 steps" + progress bar */
}

UI_BX void ui_paint_init(void)
{
    const int cx = UI_W / 2, x0 = cx - 800, x1 = cx + 800;
    ui_d_icon(UII_PAW_60, cx - 60, 224, C_FG, 255);
    ui_d_text(cx, 428, UIF_DISP34_SB, C_FG, "Starting OpenBoot", ANCHOR_M, 0);
    ui_d_text(cx, 500, UIF_SANS14_M, C_MUTED,
              ui_st.el2 ? "Preparing the hardware. This takes a few seconds."
                        : "Preparing the hardware under SPTM. This takes a few seconds.",
              ANCHOR_M, 0);

    const int y0 = 600, rows = UI_STAGES, rh = 100;
    ui_d_panel(x0, y0, x1, y0 + rows * rh + 48, 28, true);
    int done = 0;
    for (int i = 0; i < rows; i++) {
        const struct ui_stage *st = &ui_m.stages[i];
        int y = y0 + 24 + i * rh, cy = y + 50;
        if (i)
            ui_d_hline(x0 + 44, x1 - 44, y, C_BORDER);
        if (st->state == 2) {
            done++;
            ui_d_circle(x0 + 80, cy, 22, C_GREEN, 40);
            ui_d_icon(UII_CHECK_16, x0 + 64, cy - 16, C_GREEN_HI, 255);
        } else if (st->state == 1) {
            ui_d_ring(x0 + 58, cy - 22, x0 + 102, cy + 22, 22, 4, C_BORDER_HI, 255);
            ui_d_spinner(x0 + 80, cy, 20, 5, 0, C_ACCENT_HI);
        } else if (st->state == 3) {
            ui_d_circle(x0 + 80, cy, 22, C_RED, 60);
            ui_d_ring(x0 + 58, cy - 22, x0 + 102, cy + 22, 22, 3, C_RED, 255);
        } else {
            ui_d_ring(x0 + 58, cy - 22, x0 + 102, cy + 22, 22, 3, C_BORDER, 255);
        }
        bool wait = st->state == 0;
        ui_d_text(x0 + 136, cy - 1, UIF_SANS16_M, wait ? C_DIM : C_FG, st->name, ANCHOR_L, 760);
        ui_d_text(x1 - 240, cy, UIF_MONO12_R, wait ? C_DIM : C_MUTED, st->detail, ANCHOR_R, 520);
        ui_d_text(x1 - 48, cy, UIF_MONO12_R, C_DIM, st->dt, ANCHOR_R, 0);
    }
    (void)stage_dt_pad;

    const int py = y0 + rows * rh + 104;
    char buf[32];
    {
        char *o = buf;
        *o++ = '0' + done;
        o = ui_d_cat(o, " of 8 steps");
        *o = 0;
    }
    ui_d_text(x0, py, UIF_SANS13_M, C_MUTED, buf, ANCHOR_L, 0);
    ui_d_text(x1, py, UIF_SANS13_M, C_MUTED, "Press Tab for the full log", ANCHOR_R, 0);
    ui_d_progress(x0, py + 32, x1, 12, (x1 - x0) * done / UI_STAGES + 24, C_ACCENT);

    const int ty = py + 100;
    ui_d_panel(x0, ty, x1, ty + 224, 28, false);
    u32 shown = 0;
    for (u32 n = ui_m.log_count; n && shown < 3; n--) {
        const struct ui_log_rec *r = ui_log_get(n - 1);
        if (!(ui_m.level_mask & (1u << r->level)))
            continue;
        int yy = ty + 48 + (2 - (int)shown) * 56;
        char tm[12];
        ui_d_time(tm, r->t_ms, 3);
        static const char lv[4][6] = {"DEBUG", "INFO", "WARN", "ERROR"};
        ui_d_text(x0 + 40, yy, UIF_MONO12_R, C_DIM, tm, ANCHOR_L, 0);
        ui_d_text(x0 + 200, yy, UIF_MONO12_M, r->level == UIL_WARN ? C_WARN : r->level == UIL_ERROR ? C_RED : C_INFO,
                  lv[r->level], ANCHOR_L, 0);
        ui_d_text(x0 + 300, yy, UIF_MONO12_M, C_MUTED, r->src, ANCHOR_L, 0);
        ui_d_text(x0 + 420, yy, UIF_MONO12_R, C_FG2, r->msg, ANCHOR_L, x1 - x0 - 460);
        shown++;
    }
}
