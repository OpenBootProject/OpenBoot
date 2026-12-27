/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Device-only entry: validate the boot_args framebuffer, then start the UI. */

#include "ui.h"
#include "xnuboot.h"

#define UI_STATIC static UI_BX

UI_STATIC void copy(char *dst, const char *src, int cap)
{
    int i = 0;
    for (; i < cap - 1 && src[i]; i++)
        dst[i] = src[i];
    for (; i < cap; i++)
        dst[i] = 0;
}

UI_BX void ui_boot_start(struct boot_args *ba, u64 fb_va)
{
    u64 w = ba->video.width, h = ba->video.height, stride = ba->video.stride;
    if (w < UI_W || h < UI_H || (stride & 3) || stride < w * 4)
        return; /* a panel the fixed layout does not fit, or a stride it cannot use: leave the screen to the fallback/legacy path */
    /* The layout is UI_W x UI_H. A larger panel (K116c: 3472x2266) shows it centred; the border keeps what iBoot left there. */
    fb_va += (h - UI_H) / 2 * stride + (w - UI_W) / 2 * 4;
    ui_boot_start_raw((volatile u32 *)fb_va, UI_W, UI_H, (u32)(stride / 4), (u32)ba->video.depth);
}

UI_BX void ui_el2_smp_update(u32 cpus_online, u32 cpus_total)
{
    if (!ui_ok)
        return;
    ui_st.cpus_online = cpus_online > 255 ? 255 : cpus_online;
    ui_st.cpus_total = cpus_total > 255 ? 255 : cpus_total;
    ui_stage(4, cpus_total ? 2 : 3); /* the others stay parked until an OS starts them (PSCI), as in m1n1 */
    copy(ui_st.tile_sub[UIS_CPUS], "EL2 + MMU online", sizeof(ui_st.tile_sub[UIS_CPUS]));
    ui_status_force_refresh();
    ui_dirty_all();
}

/* char rows, not pointers: device UI data takes no absolute relocations (tests/ui_host/test_assets.py) */
static const char dbg_status[UI_DBG_INLINE + 1][24] = {
    [UI_DBG_OFF] = "debug mode off",
    [UI_DBG_STARTING] = "starting",
    [UI_DBG_STARTED] = "debug core up",
    [UI_DBG_FAILED] = "debug core failed",
    [UI_DBG_INLINE] = "inline (no lifeline)",
};

UI_BX void ui_debug_ready(const char *build, u32 cpus_online, u32 cpus_total, enum ui_dbg_state st)
{
    if (!ui_ok)
        return;

    static const char *const details[UI_STAGES] = {
        "native OpenBoot entry", "Normal-NC framebuffer", "identity map + EL2 vectors",
        "PMGR ready", "EL2 + MMU, parked", "KIS debug channel",
        "local MTP driver starts in loop", "Debug + registered loaders",
    };
    for (int i = 0; i < UI_STAGES; i++) {
        ui_stage_detail(i, details[i]);
        ui_stage(i, 2);
    }
    if (!cpus_total) /* parked secondaries are the normal state: only a missing CPU list is an error */
        ui_stage(4, 3);
    if (st == UI_DBG_FAILED) {
        ui_stage_detail(5, "debug core failed");
        ui_stage(5, 3);
    }

    ui_st.valid |= (1u << UIS_SPTM) | (1u << UIS_CPUS) | (1u << UIS_USB) |
                   (1u << UIS_INPUT) | (1u << UIS_DISPLAY);
    ui_st.sptm_online = 0;
    ui_st.el2 = 1;
    ui_st.cpus_online = cpus_online > 255 ? 255 : cpus_online;
    ui_st.cpus_total = cpus_total > 255 ? 255 : cpus_total;
    ui_st.usb_state = 0;
    ui_st.input_mask = 0;
    copy(ui_st.build, build, sizeof(ui_st.build));
    copy(ui_st.tile_sub[UIS_SPTM], "native boot", sizeof(ui_st.tile_sub[UIS_SPTM]));
    copy(ui_st.tile_sub[UIS_CPUS], "EL2 + MMU parked", sizeof(ui_st.tile_sub[UIS_CPUS]));
    copy(ui_st.tile_sub[UIS_USB], dbg_status[st], sizeof(ui_st.tile_sub[UIS_USB]));
    copy(ui_st.tile_sub[UIS_INPUT], "host + local MTP", sizeof(ui_st.tile_sub[UIS_INPUT]));
    copy(ui_st.tile_sub[UIS_DISPLAY], "iBoot framebuffer", sizeof(ui_st.tile_sub[UIS_DISPLAY]));
    copy(ui_m.entries[UIB_WIN].val[2], "EL2 cores reported above", 40);
    copy(ui_m.entries[UIB_USB].val[2], "EL2 cores reported above", 40);
    copy(ui_m.entries[UIB_FW].val[2], "EL2 cores reported above", 40);

    ui_boot_ready();
    ui_status_force_refresh();
    ui_dirty_all();
    ui_flush_all();
}
