/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/* Boot integration: self-test, plain-rect fallback stage cells, per-loop tick.
 * The fallback never uses the atlas, views or tile compositor, so it still works if those are broken. */

#include "ui_theme.h"
#include "cpuperf_boot.h"
#include "dbg/dbg_config.h" /* SMC_PROBE_UI comes from build/dbg_cfg.h */
#include "dbg/dbg_main.h"
#include "dbg/dbg_mbox.h"
#include "el2_diag.h"
#include "openboot_usb_manager.h"
#include "ui.h"
#include "xnuboot.h"
#include "ui_assets.h"

#define UI_STATIC static UI_BX

u32 ui_budget_us = 4000;
u32 ui_enable = 1;
bool ui_ok;
bool ui_board_max;
bool ui_fallback_active;
static u32 g_clock_slot;
static u32 g_heartbeat;
static bool g_in_loop; /* set by the first ui_tick: from then on every flush is budgeted */

UI_BX u32 ui_heartbeat(void) { return g_heartbeat; }

#ifdef UI_HOST
UI_STATIC u64 freq(void) { return 1000000; }
#else
UI_STATIC u64 freq(void)
{
    u64 f;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f;
}
#endif

UI_BX int ui_selftest_crc(const u8 *data, u32 len, u32 expect)
{
    u32 crc = 0xFFFFFFFFu;
    for (u32 i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    return ~crc == expect ? 0 : -1;
}

UI_BX int ui_selftest(void)
{
    if (ui_selftest_crc(ui_a8, ui_assets_len, ui_assets_crc))
        return -1;
    return ui_gfx_selftest();
}

/* 8 cells, one per Init stage: wait / run / ok / fail. Thin edge marker normally, big once fallback is active. */
UI_BX void ui_fallback_stage(int id, int state)
{
    static const u32 col[4] = {C_BORDER, C_ACCENT, C_GREEN, C_RED};
    if (id < 0 || id >= UI_STAGES || state < 0 || state > 3)
        return;
    int x = 96 + id * 48;
    if (ui_fallback_active)
        ui_gfx_raw_fill((struct ui_rect){(s16)x, 1400, (s16)(x + 40), 1440}, col[state]);
    else
        ui_gfx_raw_fill((struct ui_rect){(s16)x, 2218, (s16)(x + 32), 2226}, col[state]);
}

UI_STATIC void fallback_show_all(void)
{
    ui_fallback_active = true;
    for (int i = 0; i < UI_STAGES; i++)
        ui_fallback_stage(i, ui_m.stages[i].state);
}

UI_BX void ui_boot_start_raw(volatile u32 *fb, u32 w, u32 h, u32 stride_px, u32 depth)
{
    ui_gfx_init(fb, w, h, stride_px, depth);
    ui_model_init();
    ui_st.fb_bpp = (depth & 0xff) == 32 ? 32 : 30;
    ui_st.fb_w = w;
    ui_st.fb_h = h;
    ui_ok = ui_selftest() == 0;
    ui_fallback_active = false;
    g_clock_slot = 0;
    g_heartbeat = 0;
    if (!ui_ok) {
        fallback_show_all();
        return;
    }
    ui_log(UIL_INFO, "ui", "renderer ready");
    ui_dirty_all();
    ui_flush(~0ULL); /* the first paint covers the whole screen, once */
}

UI_BX void ui_checkpoint(int old_id)
{
    ui_stage_from_checkpoint(old_id);
    if (ui_ok && ui_enable)
        ui_flush(g_in_loop ? (u64)ui_budget_us * freq() / 1000000 : ~0ULL);
}

/* Called for every valid host request, whatever its type. The model ignores repeats. */
UI_BX void ui_host_contact(void)
{
    if (ui_ok)
        ui_stage_from_checkpoint(57);
}

UI_BX void ui_flush_all(void)
{
    if (ui_ok && ui_enable)
        ui_flush(~0ULL);
}


UI_BX u64 ui_bench(int kind)
{
    if (!ui_ok)
        return 0;
    u64 t0 = ui_ticks();
    if (kind == 0)
        ui_dirty_all();
    else if (kind == 1)
        ui_dirty((struct ui_rect){100, 100, 356, 132});
    else
        ui_dirty_selection();
    ui_flush(~0ULL);
    u64 d = (ui_ticks() - t0) * 1000000 / freq();
    return d ? d : 1;
}

UI_BX void ui_tick(void)
{
    if (!ui_enable || !ui_ok)
        return;
    g_in_loop = true;
    g_heartbeat++;
    u32 now = ui_clock_ms();
    ui_step();
    ui_exc_poll();
    ui_logs_tick(now);
    ui_diag_tick(now);
    ui_countdown_tick(now);
    if (now / 100 != g_clock_slot || !(g_heartbeat & 0xf)) {
        g_clock_slot = now / 100;
        el2_diag_mark(EL2_DIAG_HEARTBEAT, g_heartbeat, now);
        ui_dirty((struct ui_rect){3220, 36, 3412, 86}); /* uptime + raw EL2 heartbeat */
    }
    ui_status_refresh();
    if (!sptm_boot)
        openboot_usb_tick(now);
    ui_flush((u64)ui_budget_us * freq() / 1000000);
#ifndef UI_NO_MTP_TICK
    ui_mtp_tick(now);
#endif
#ifdef SMC_PROBE_UI
    cpuperf_probe_ui_tick(now); /* thermal probe image: one SMC session adoption and key walk, then a repeat walk (cpuperf_boot.h) */
#if defined(CPUPERF_GUARD) && (!defined(CPUPERF_PSC_WRITE) || defined(CPUPERF_RAISE))
    {
        /* `monitor cpuperf` reads the status page through the mailbox, as after a launch (uefi_launch.c); the dry-run host of the probe tick filled it */
        static bool published;
        u64 page = published ? 0 : cpuperf_status_addr();
        volatile struct dbg_mbox *mb = page ? dbg_main_mbox() : NULL;

        if (mb) {
            __atomic_thread_fence(__ATOMIC_RELEASE);
            mb->cpuperf_status = page;
            published = true;
        }
    }
#endif
#endif
}
