/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "types.h"
#include "stdbool.h"
#include "bootmac.h"
#include "bootmac_ui.h"
#include "ui.h"
#include "utils.h"
#include "wdt.h"

#define SRC "boot"

#define REBOOT_WAIT_MS 1000 /* the reset follows wdt_reboot() within tens of milliseconds */

/* After a failed NVRAM access or write: the line a later press logs instead of calling the NOR code again. Cleared
 * only by the reset of the SoC. */
static const char *nvram_latch;

static void say(enum ui_level lv, const char *fmt, const char *why)
{
    char msg[UI_LOG_MSG];

    snprintf(msg, sizeof msg, fmt, why);
    ui_log(lv, SRC, msg);
}

#ifdef DBG_HOST
void bootmac_ui_forget_latch(void) /* the host test stands for the reset of the SoC between its tests */
{
    nvram_latch = NULL;
}
#endif

/* debug_printf cuts a call at 511 bytes: the lines of altboot go out one by one, 400 bytes at most per call */
static void console_write(const char *s)
{
    while (*s) {
        size_t n = 0;

        while (s[n] && s[n] != '\n' && n < 400)
            n++;
        if (s[n] == '\n')
            n++;
        printf("%.*s", (int)n, s);
        s += n;
    }
}

int bootmac_ui_restart(void)
{
    static const char restart_first[] = "restart the machine before any other NVRAM action";
    static char out[1900]; /* the lines of `altboot`; the log gets the one line that says how it ended */
    struct bootmac_restart r;
    char msg[UI_LOG_MSG];
    int rc;

    if (nvram_latch) {
        say(UIL_ERROR, nvram_latch, restart_first);
        return 0;
    }
    ui_log(UIL_INFO, SRC, "Restart into macOS: NVRAM is being written, do not power off");
    ui_flush_all(); /* the line is painted before the blocking write starts */

    rc = bootmac_restart_macos(out, sizeof out, &r);
    console_write(out);
    if (rc == BOOTMAC_RM_WEDGED) {
        nvram_latch = "NVRAM controller state unknown after a failed access: %s";
        say(UIL_ERROR, "NVRAM access failed, controller state unknown: %s", restart_first);
    } else if (rc == BOOTMAC_RM_FAILED) {
        nvram_latch = "An NVRAM write failed earlier in this boot: %s";
        say(UIL_ERROR, "NVRAM write failed, not restarting into macOS: %s", r.why);
    } else if (rc) {
        say(UIL_ERROR, "Restart into macOS stopped, nothing written: %s", r.why);
    } else {
        if (r.bank < 0) {
            ui_log(UIL_INFO, SRC, "alt-boot-volume already set for macOS, nothing written, restarting");
        } else {
            snprintf(msg, sizeof msg, "alt-boot-volume written to NVRAM bank%d gen %u, restarting into macOS", r.bank,
                     r.gen);
            ui_log(UIL_INFO, SRC, msg);
        }
        ui_flush_all();
        wdt_reboot();
        mdelay(REBOOT_WAIT_MS); /* the reset ends the code here */
        ui_log(UIL_ERROR, SRC, "The reboot did not happen: alt-boot-volume is set, the next restart boots macOS once");
        ui_flush_all();
    }
    return 0;
}
