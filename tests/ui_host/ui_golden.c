// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Golden harness: real views + model, fixtures from fixtures_gen.h, render a page into the fake FB. */
#include <stdint.h>
#include <string.h>

#include "ui.h"
#include "ui_assets.h"
#include "fixtures_gen.h"

extern u32 ui_host_ms;
u32 *uih_fb(void);
void uih_reset(void);

#define N(a) ((int)(sizeof(a) / sizeof((a)[0])))

static void push(const struct fx_log *l, int n)
{
    for (int i = 0; i < n; i++) {
        ui_host_ms = l[i].ms;
        ui_log((enum ui_level)l[i].level, l[i].src, l[i].msg);
    }
}

static void cpy(char *d, const char *s, int cap);

static void fixture_status(void)
{
    cpy(ui_st.build, "v2.0.0-54-g51b747dc   slidefix2   e02f2be1", sizeof(ui_st.build));
    ui_st.valid = (1u << UIS_FIELDS) - 1;
    ui_st.sptm_online = 1;
    ui_st.cpus_online = 18;
    ui_st.cpus_total = 18;
    ui_st.usb_state = 1;
    ui_st.input_mask = 1;
    ui_st.fb_w = 3456;
    ui_st.fb_h = 2234;
    for (int i = 0; i < N(fx_tiles); i++) {
        const char *s = fx_tiles[i].sub;
        int j = 0;
        for (; s[j] && j < 27; j++)
            ui_st.tile_sub[i][j] = s[j];
        ui_st.tile_sub[i][j] = 0;
    }
}

static void cpy(char *d, const char *s, int cap)
{
    int i = 0;
    for (; i < cap - 1 && s[i]; i++)
        d[i] = s[i];
    d[i] = 0;
}

extern bool ui_ok;

/* test_diag.py: the page is rendered with the diagnostics band set (ui_diag_set after the fixture, before the paint) */
int uih_diag_fixture;

u32 *uih_render(int page)
{
    ui_ok = true; /* the harness plays a booted UI: ui_tick must run */
    uih_reset();
    ui_host_ms = 0;
    ui_model_init();
    fixture_status();
    if (page == UIP_INIT) {
        for (int i = 0; i < N(fx_stages); i++) {
            cpy(ui_m.stages[i].name, fx_stages[i].name, 32);
            cpy(ui_m.stages[i].detail, fx_stages[i].detail, 40);
            cpy(ui_m.stages[i].dt, fx_stages[i].dt, 8);
            ui_m.stages[i].state = (u8)fx_stages[i].state;
        }
        push(fx_init_tail, N(fx_init_tail));
        ui_host_ms = 900;
        ui_m.page = UIP_INIT;
    } else if (page == UIP_BOOT) {
        push(fx_boot_events, N(fx_boot_events));
        ui_host_ms = 42700;
        ui_m.entries[UIB_WIN].enabled = 1; /* the mock shows the future state: Windows selected and ready */
        ui_m.sel = UIB_WIN;
        ui_m.autoboot_total = 10;
        ui_m.autoboot_left = 8;
        cpy(ui_m.note, "MacBook Pro 16\xe2\x80\xb3 \xc2\xb7 Mac17,8 \xc2\xb7 3 entries found on 2 volumes", 72);
        cpy(ui_m.entries[UIB_WIN].last, "Last boot: Windows 11 \xc2\xb7 yesterday 21:14 \xc2\xb7 OK", 48);
        ui_m.page = UIP_BOOT;
    }
    else if (page == UIP_LOGS) {
        push(fx_logs, N(fx_logs));
        ui_host_ms = 42700;
        ui_m.page = UIP_LOGS;
        ui_m.log_sel = 14;
    }
    else if (page == UIP_SYSTEM) {
        ui_host_ms = 42700;
        ui_m.page = UIP_SYSTEM;
        for (int c = 0; c < N(fx_sys); c++) {
            cpy(ui_sys.state[c], fx_sys[c].state, 16);
            ui_sys.state_col[c] = (u8)fx_sys[c].state_col;
            for (int r = 0; r < fx_sys[c].nrows; r++) {
                cpy(ui_sys.val[c][r], fx_sys[c].rows[r].val, 40);
                ui_sys.rowcol[c][r] = (u8)fx_sys[c].rows[r].col;
            }
        }
        for (int i = 0; i < 18; i++)
            ui_sys.cpu_state[i] = i < fx_sys_cpu_online;
        for (int i = 0; i < 4; i++)
            ui_sys.mem_frac[i] = (u8)fx_sys_mem[i];
    }
    else if (page == UIP_SETTINGS) {
        ui_host_ms = 42700;
        ui_m.page = UIP_SETTINGS;
        ui_m.default_idx = UIB_WIN;
        ui_m.set.timeout_idx = 2;
        ui_m.set.unsaved = 1;
        ui_m.set.focus = 1;
        ui_m.ptr_active = 1;
        ui_m.ptr_x = 3044;
        ui_m.ptr_y = 1256;
    }
    if (uih_diag_fixture) {
        ui_diag_set(0, "DEBUG CORE FAILED (dbg_prepare rc -1): cpu17 did not start (reset-vector probe 0x0: 0 = it never reached the vector)");
        ui_diag_set(1, "cpu17 PMGR status before the start 0x1 after the last try 0x1 now 0x1 | start #1 no start, retry no start | hold verdict debug");
        ui_diag_set(3, "MTP RTKit coprocessor (ASC, /arm-io/mtp) FAILED (7): driver: RTKit boot timed out | CTRL 0x10 STAT 0x4c hello=0");
    }
    ui_dirty_all();
    while (ui_flush(~0ULL))
        ;
    return uih_fb();
}
