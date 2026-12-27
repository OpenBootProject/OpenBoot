/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Portions derived from m1n1, MIT, see openboot/LICENSE.MIT */

#include "early_logo.h"
#include "../build/build_cfg.h"
#include "../build/build_tag.h"

#include "../config.h"

#include "adt.h"
#include "aic.h"
#include "cpufreq.h"
#include "dbg/dbg_config.h"
#include "dbg/dbg_main.h"
#include "dbg/dbg_mode.h"
#include "dbg/dbg_prepare.h"
#include "pmu_errcount.h"
#include "boot_crumbs.h"
#include "dbg_hold.h"
#include "hold_ondemand.h"
#include "native_kis.h"
#include "fd_embed.h"
#include "display.h"
#include "el1_probe.h"
#include "el2_diag.h"
#include "exception.h"
#include "fb.h"
#include "firmware.h"
#include "gxf.h"
#include "heapblock.h"
#include "lifeline.h"
#include "mcc.h"
#include "memory.h"
#include "nvme.h"
#include "openboot_usb_manager.h"
#include "payload.h"
#include "pcie.h"
#include "pmgr.h"
#include "psci_plat.h"
#include "sep.h"
#include "obslot_boot_hw.h"
#include "sideload_main.h"
#include "smp.h"
#include "string.h"
#include "tps6598x.h"
#include "uefi_launch.h"
#include "uart.h"
#include "ui.h"
#include "el2_obhid.h"
#define T5A_FN static inline
#include "../../win/input/obhid/core/obhid_touch5a.h" /* OBHID_CLAIM_F_TOUCH_5A */
#include "usb.h"
#include "utils.h"
#include "wdt.h"
#include "xnuboot.h"

struct vector_args next_stage;

const char version_tag[] = "##openboot_ver##" BUILD_TAG;
const char *const openboot_version = version_tag + 16;

u32 board_id = ~0, chip_id = ~0;

void get_device_info(void)
{
    const char *model = (const char *)adt_getprop(adt, 0, "model", NULL);
    const char *target = (const char *)adt_getprop(adt, 0, "target-type", NULL);

    printf("Device info:\n");

    if (model)
        printf("  Model: %s\n", model);

    if (target)
        printf("  Target: %s\n", target);

    is_mac = !!strstr(model, "Mac");

    int chosen = adt_path_offset(adt, "/chosen");
    if (chosen > 0) {
        if (ADT_GETPROP(adt, chosen, "board-id", &board_id) < 0)
            printf("Failed to find board-id\n");
        if (ADT_GETPROP(adt, chosen, "chip-id", &chip_id) < 0)
            printf("Failed to find chip-id\n");

        printf("  Board-ID: 0x%x\n", board_id);
        printf("  Chip-ID: 0x%x\n", chip_id);
    } else {
        printf("No chosen node!\n");
    }

    printf("\n");
}

static bool raw_ui_active;
static enum ui_dbg_state dbg_ui_state = UI_DBG_OFF;

void run_actions(__maybe_unused u64 lp_sip0)
{
    printf("Checking for payloads...\n");

    if (payload_run() == 0) {
        printf("Valid payload found\n");
        return;
    }
    if (!raw_ui_active)
        fb_set_active(true);

    printf("No valid payload found\n");

#ifndef BRINGUP
    usb_init();
#endif

    if (raw_ui_active) {
        ui_debug_ready(openboot_version, smp_online_count(), smp_cpu_count(), dbg_ui_state);
        if (dbg_ui_state == UI_DBG_FAILED) /* a red band over the bottom of every page: the reason, cpu17's status, the handover record */
            dbg_prepare_show_failure(-1);
    }
    if (!sptm_boot)
        openboot_usb_start();

    dbg_main_loop();
}

void openboot_main(void)
{
    u64 lp_sip0 = 0;

    /* Very first thing: adopt the persistent log carveout and surface any
     * log left behind by a hung previous boot (hang -> VDM reset -> this). */
    lifeline_log_boot(); /* the previous boot's tail first: the init clears the ring it is read from */
    nvme_build_banner();

    el2_diag_init();
    el2_diag_mark(EL2_DIAG_MAIN, 0, 0);
    printf("\n\nopenboot %s\n", openboot_version);
    printf("Copyright The Asahi Linux Contributors\n");
    printf("Licensed under the GNU General Public License v2 or later\n\n");

    printf("Running in EL%lu\n\n", mrs(CurrentEL) >> 2);
    early_logo_report(); /* drawn in _start_c; reported here because a sideloaded boot has no console before main */

    sideload_inherit_init(); /* a sideloaded image: what the previous one left running or stopped, and how this boot handles it */
    obslot_boot_hw_init();   /* the install slot of this boot (measured, or the parent's), before anything asks for a window */

    firmware_init();

    heapblock_init();

#ifndef BRINGUP
    int node = adt_path_offset(adt, "/chosen/asmb");
    if (node >= 0) {
        ADT_GETPROP(adt, node, "lp-sip0", &lp_sip0);
        printf("Boot policy: sip0 = %ld\n", lp_sip0);
    }

    if (sptm_boot)
        printf("SPTM boot (path C): running as the kernel under SPTM\n");

    el1_probe_capture_entry();
    if (supports_gxf() && !sptm_boot)
        gxf_init();
    mcc_init();
    mmu_init();
    el2_diag_mark(EL2_DIAG_MMU, 0, 0);
    aic_init();
    dbg_mode_select();
    smp_init();
    psci_plat_init();
#endif
    wdt_disable();
#if defined(OB_WDT_ARM) && OB_WDT_ARM
    wdt_report_arm_request();
#endif
#ifndef BRINGUP
    pmgr_init();
    boot_crumbs_print(); /* why this boot happened, as far as iBoot says (read only): before anything that could add to it */
    /* The hold module: before the debug core, the display and any NVMe command (design B2). A host present (DEBUG) is held below: the debug core and
     * its KIS channel start as usual, the main loop runs with autoboot off (boot_policy.c debug_hold) and the host drives the boot over the monitor. */
    hold_verdict = dbg_hold_detect();
    /* A chainload from the detector's proxy (P_VECTOR) has set the next stage: nothing else runs before the jump. */
    if (next_stage.entry)
        goto next_stage_ready;
#ifndef DBG_CORE_KEEP
    /* The debug core is held only for a boot a host listens to (verdict DEBUG/HELD); a DARK boot hands cpu17 to the guest. smp_start_secondaries has not run
     * yet, so the core is still in its reset state and starts with the others. DBG_CORE=keep compiles the call out: the reservation stays in every boot. */
    if (!dbg_core_wanted(hold_verdict, false))
        smp_release_dbg();
#endif
    /* A host present: the one DRAM block its TADFU pushes may write (and `sideload` reads), taken from the heap before the debug core starts. */
    sideload_window_init();
    int dbg_rc = dbg_prepare();
    hold_ondemand_init(dbg_rc); /* a dark boot: the watch for a debugusb that comes after the verdict (hold_ondemand.h) */
    if (!dbg_rc && sideload_native_inherited())
        native_kis_post(NEV_INHERITED); /* the previous image served this port native: the debug core publishes this image's own window */
    if (hold_verdict == HOLD_DEBUG) {
        printf("hold: verdict=debug (%s): %s, autoboot off\n", sideload_hold_inherited() ? "inherited" : "host present", dbg_rc ? "KIS FAILED" : "KIS up");
        printf("%s\n", dbg_hold_summary()); /* again, now that the debug core is up: a host that attaches later reads it from the console replay or `log` as well as from `info` */
    }
    /* The debug core writes the sideload window, so it proves the block writable first: the window is what it can write, or another block (sideload_window_verify) */
    if (hold_verdict == HOLD_DEBUG && !dbg_rc)
        sideload_window_verify();
    if (dbg_mode == DBG_MODE_ON)
#ifdef DBG_INLINE
        dbg_ui_state = dbg_rc ? UI_DBG_FAILED : UI_DBG_INLINE;
#else
        dbg_ui_state = dbg_rc == DBG_PREPARE_DARK ? UI_DBG_OFF : dbg_rc ? UI_DBG_FAILED : UI_DBG_STARTED;
#endif
    /* No debug core means nobody re-disarms the SoC watchdog (dbg_core.c wdt_check): look once. */
    if (dbg_rc == DBG_PREPARE_DARK)
        wdt_recheck();
    /* After the hold block and dbg_prepare (the mailbox is usable): the firmware FD inside the boot object goes to its address (design
     * A2), unless the command line says ob.fd=staged. A chainload from the detector's proxy never gets here. */
    fd_embed_stage(0);
#ifdef USE_FB
    display_init();
    // Kick DCP to sleep, so dodgy monitors which cause reconnect cycles don't cause us to lose the
    // framebuffer.
    display_shutdown(DCP_SLEEP_IF_EXTERNAL);
    // On idevice we need to always clear, because otherwise it looks scuffed on white devices
    fb_init(!is_mac);
    dbg_republish_fb();
    fb_display_logo();
#ifdef FB_SILENT_MODE
    fb_set_active(!cur_boot_args.video.display);
#else
    fb_set_active(true);
#endif
#endif

    cpufreq_fixup();
    sep_init();

    if (!sptm_boot) {
#ifdef USE_FB
        el2_diag_mark(EL2_DIAG_UI_BEGIN, 0, 0);
        fb_set_active(false);
        ui_board_max = adt_is_compatible(adt, 0, "K116cAP");
        if (ui_board_max) { /* its trackpad firmware has its own touch format; every other board keeps the old path untouched */
            ui_mtp_set_touch_5a();
            el2_obhid_set_board_flags(OBHID_CLAIM_F_TOUCH_5A);
        }
        ui_boot_start(&cur_boot_args, cur_boot_args.video.base);
        raw_ui_active = ui_ok;
        if (raw_ui_active)
            dbg_hold_show();
        el2_diag_mark(EL2_DIAG_UI_DONE, raw_ui_active, 0);
        if (!raw_ui_active)
            fb_set_active(true);
#endif
    }
#endif

    pmu_errcount_prepare(); /* the PMU and its SPMI bus, chosen now; the counter is reset only at a stable point (pmu_errcount.h) */
    printf("Initialization complete.\n");

    run_actions(lp_sip0);

next_stage_ready:
    if (!next_stage.entry) {
        panic("Nothing to do!\n");
    }

    printf("Preparing to run next stage at %p...\n", next_stage.entry);

    sideload_stage(SL_ST_NEXT); /* announced only inside a `sideload image` handover; the fault panel names the step */
    nvme_shutdown();
    exception_shutdown();
#ifndef BRINGUP
    sideload_stage(SL_ST_DISPLAY);
    display_shutdown(DCP_SLEEP_IF_EXTERNAL);
#ifdef USE_FB
    sideload_stage(SL_ST_FB);
    fb_shutdown(next_stage.restore_logo);
#endif
    sideload_stage(SL_ST_MMU);
    mmu_shutdown();
#endif

    printf("Vectoring to next stage...\n");
    sideload_stage(SL_ST_JUMP);

    el2_diag_mark(EL2_DIAG_NEXT_VECTOR, 0, 0);
    next_stage.entry(next_stage.args[0], next_stage.args[1], next_stage.args[2], next_stage.args[3],
                     next_stage.args[4]);

    panic("Next stage returned!\n");
}
