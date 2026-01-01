/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The failure report and its panel (design C, P0): a white-on-black text box in the middle of the framebuffer the display scans at that moment,
 * drawn with the console font into the surface uefi_fail_surface names. EL2 has no keyboard after the hand-over, so the panel is information and the
 * restart is unconditional. */

#include "boot_fail.h"
#include "cpu_regs.h"
#include "dbg/dbg_main.h"
#include "dbg_hold.h"
#include "fb.h"
#include "memory.h"
#include "ob_settings_write.h"
#include "uefi_launch.h"
#include "string.h"
#include "ui.h"
#include "utils.h"

#define PANEL_LINES_MAX 4

static void panel_text(const struct fail_surface *s, const u8 *glyphs, u32 gw, u32 gh, u32 x, u32 y, const char *t, u32 maxc)
{
    volatile u32 *px = (volatile u32 *)(uintptr_t)s->base;

    for (u32 i = 0; t[i] && i < maxc; i++) {
        u8 c = (u8)t[i];
        const u8 *g;

        if (c < 0x20 || c >= 0x7f)
            c = '?';
        g = glyphs + (u32)(c - 0x20) * gw * gh;
        for (u32 yy = 0; yy < gh; yy++)
            for (u32 xx = 0; xx < gw; xx++)
                px[(u64)(y + yy) * s->stride + x + i * gw + xx] = g[yy * gw + xx] >= 0x80 ? s->white : s->black;
    }
}

/* The box with its lines, centred; a surface or font that cannot hold it draws nothing. */
static void panel_draw(const char *const *lines, u32 n)
{
    struct fail_surface s;
    const u8 *glyphs;
    u32 gw, gh, chars = 0, maxc, bw, bh, bx, by, pitch, pad;
    volatile u32 *px;

    if (!uefi_fail_surface(&s) || !fb_font(&glyphs, &gw, &gh) || !s.base || s.width < 8 * gw || s.height < 4 * gh)
        return;
    for (u32 i = 0; i < n; i++)
        chars = strlen(lines[i]) > chars ? (u32)strlen(lines[i]) : chars;
    maxc = s.width / gw - 4;
    if (chars > maxc)
        chars = maxc;
    pad = gh;
    pitch = gh + gh / 2;
    bw = (chars + 4) * gw;
    bh = 2 * pad + (n - 1) * pitch + gh;
    if (bh > s.height)
        return;
    bx = (s.width - bw) / 2;
    by = (s.height - bh) / 2;
    px = (volatile u32 *)(uintptr_t)s.base;
    for (u32 y = 0; y < bh; y++)
        for (u32 x = 0; x < bw; x++)
            px[(u64)(by + y) * s.stride + bx + x] = (x < 2 || y < 2 || x >= bw - 2 || y >= bh - 2) ? s.white : s.black;
    for (u32 i = 0; i < n; i++)
        panel_text(&s, glyphs, gw, gh, bx + 2 * gw, by + pad + i * pitch, lines[i], chars);
    dc_civac_range((void *)(uintptr_t)(s.base + (u64)by * s.stride * 4), (size_t)bh * s.stride * 4);
    asm volatile("dsb sy" ::: "memory");
}

static void __attribute__((noreturn)) park(void)
{
    msr(DAIF, 0xf << 6);
    for (;;)
        sysop("wfe");
}

static u32 g_once;

/* ob-lastfail, through the settings writer (ui_settings_write -> ob_settings_commit: our GUID and ob- names only, and nothing at all unless the build is
 * the write gate's). `val` NULL deletes it. why gets the reason when it did not happen; true: written (or already so). */
static bool commit_lastfail(const char *val, char *why, u32 cap)
{
    static const u8 guid[16] = OB_NV_GUID;
    struct nvb_var v = {.guid = guid, .name = ob_var_name[OBV_LASTFAIL], .value = val};
    int rc;

    why[0] = 0;
    rc = ui_settings_write(&v, 1, why, cap);
    return rc == UIW_OK || rc == UIW_NOOP;
}

/* Windows asked for a reset or a shut down (psci_plat.c): a boot that was up for 60 s ends the failure count, one write on the way down. A refused or
 * failed write changes nothing else: the reset goes on, the next failure counts on top of the old one. */
void boot_fail_clear_lastfail(bool kernel_up_60s)
{
    char why[48];
    const struct ob_settings *s;

    if (!uefi_boot_uses_settings())
        return;
    s = ob_settings_now();
    if (!boot_fail_clear_on_reset(kernel_up_60s, s->fail_count))
        return;
    commit_lastfail(NULL, why, sizeof why); /* a refusal is on the console already (ui_settings_write); the reset goes on */
}

void boot_fail_report(u8 code, const char *text)
{
    bool settings = uefi_boot_uses_settings();
    u8 fails = settings ? ob_settings_now()->fail_count : 0;
    enum fail_next next = boot_fail_next(code, hold_verdict, uefi_firmware_entered(), fails);
    char l1[96], l2[40], l4[96], val[8], msg[96];
    const char *lines[PANEL_LINES_MAX] = {l1, l2, "Space at power-on: OpenBoot menu; power button: Apple startup options", l4};
    u32 nlines = 3;

    printf("boot: FAIL E%u %s\n", code, text);
    if (next == FAIL_MENU) {
        /* the menu is the display here: it repaints the screen, so the code and the reason go to its log */
        snprintf(msg, sizeof msg, "E%u %s", code, text);
        ui_log(UIL_ERROR, "boot", msg);
        return;
    }
    if (__atomic_exchange_n(&g_once, 1, __ATOMIC_ACQ_REL))
        park(); /* another core is already showing a failure */
    snprintf(l1, sizeof l1, "OpenBoot  E%u  %s", code, text);
    if (next == FAIL_STAY) {
        snprintf(l2, sizeof l2, "Stopped for the debugger");
        panel_draw(lines, nlines);
        park();
    }
    l4[0] = 0;
    if (settings && boot_fail_next_count(code, fails, val, sizeof val)) {
        char why[56];

        /* one write inside the panel time: the screen says so first, a power cut during it is the only risk of the write */
        nlines = 4;
        snprintf(l2, sizeof l2, "Restarting in %u s", FAIL_PANEL_MS / 1000);
        snprintf(l4, sizeof l4, "Saving, do not power off");
        panel_draw(lines, nlines);
        l4[0] = 0;
        if (!commit_lastfail(val, why, sizeof why))
            snprintf(l4, sizeof l4, "not saved: %s", why);
    }
    for (u32 left = FAIL_PANEL_MS / 1000; left; left--) {
        snprintf(l2, sizeof l2, "Restarting in %u s", left);
        panel_draw(lines, nlines);
        udelay(1000000);
    }
    flush_and_reboot();
}

void el2_shutdown_panel_park(void)
{
    const char *lines[1] = {"Windows has shut down. Hold the power button to power off."};

    dbg_main_set_guest_off(); /* `monitor ms` off=1: a launcher may reset the machine, the guest is not running any more */
    if (__atomic_exchange_n(&g_once, 1, __ATOMIC_ACQ_REL))
        park();
    printf("boot: Windows has shut down, parked (hold the power button)\n");
    panel_draw(lines, 1);
    park();
}
