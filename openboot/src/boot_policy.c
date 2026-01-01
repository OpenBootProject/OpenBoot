/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "boot_policy.h"
#include "string.h"
#include "uefi_launch.h"
#include <OpenBootLoaderPath.h>

static bool cmd_target(const char *v, u32 *t)
{
    if (!v)
        return false;
    if (!strcmp(v, "auto"))
        *t = OPENBOOT_BOOT_TARGET_AUTO;
    else if (!strcmp(v, "internal"))
        *t = OPENBOOT_BOOT_TARGET_INTERNAL;
    else if (!strcmp(v, "removable"))
        *t = OPENBOOT_BOOT_TARGET_REMOVABLE;
    else if (!strcmp(v, "menu"))
        *t = OPENBOOT_BOOT_TARGET_MENU;
    else
        return false;
    return true;
}

bool boot_policy_names_target(const struct boot_in *in)
{
    u32 t;

    return in->chosen || (in->resume & OB_RESUME_TARGET_REMOVABLE) || cmd_target(in->cmd_target, &t);
}

static void menu(struct boot_out *out, u8 why)
{
    out->action = BOOT_MENU;
    out->why = why;
}

void boot_policy(const struct boot_in *in, struct boot_out *out)
{
    bool resumed = in->hold == HOLD_HELD;
    const struct ob_settings *set = in->use_settings ? in->set : NULL;

    memset(out, 0, sizeof(*out));
    out->action = BOOT_MENU;
    out->target = OPENBOOT_BOOT_TARGET_AUTO;
    if (in->debug_hold) { /* a debug host is attached: it starts the boot itself over the monitor (uefi launch, or `boot auto` for this policy) */
        menu(out, BOOT_WHY_DEBUG);
        return;
    }
    if (in->resume & OB_RESUME_TARGET_REMOVABLE)
        out->target = OPENBOOT_BOOT_TARGET_REMOVABLE;
    else
        cmd_target(in->cmd_target, &out->target);
    if (!in->fd_ok) {
        out->code = BOOT_CODE_NO_FD;
        return;
    }
    if ((in->resume & (OB_RESUME_MENU | OB_RESUME_NO_AUTOBOOT)) || in->key_menu || (in->cmd_boot && !strcmp(in->cmd_boot, "menu"))) {
        menu(out, BOOT_WHY_KEY);
        return;
    }
    if (resumed) {
        out->action = BOOT_AUTOBOOT;
        return;
    }
    if (!set) {
        menu(out, BOOT_WHY_DEV);
        return;
    }
    if (in->fails >= BOOT_FAILS_TO_MENU)
        menu(out, BOOT_WHY_FAILS);
    else if (!set->autoboot)
        menu(out, BOOT_WHY_AUTOBOOT_OFF);
    else if (!set->has_default)
        menu(out, BOOT_WHY_NO_DEFAULT);
    else if (!in->default_found)
        menu(out, BOOT_WHY_DEFAULT_MISSING);
    else if (in->default_kind == OBE_MACOS && !in->macos_write_ok)
        menu(out, BOOT_WHY_MACOS_NO_WRITE); /* an unattended bank erase in an image whose settings writes are compiled out */
    else {
        out->action = BOOT_AUTOBOOT;
        out->entry = in->default_kind;
        out->target = in->default_kind == OBE_USB ? OPENBOOT_BOOT_TARGET_REMOVABLE : OPENBOOT_BOOT_TARGET_INTERNAL;
        if (in->default_kind == OBE_MACOS)
            out->target = OPENBOOT_BOOT_TARGET_AUTO; /* not a firmware start: the macOS entry's one-shot */
        else
            memcpy(out->esp, set->default_esp, 16);
    }
}

void boot_layout_esp(u32 target, const u8 chosen[16], const u8 window[16], bool has_window, u8 esp[16])
{
    bool zero = true;

    for (int i = 0; i < 16; i++)
        zero = zero && !chosen[i];
    if (!zero)
        memcpy(esp, chosen, 16);
    else if (has_window && target != OPENBOOT_BOOT_TARGET_REMOVABLE)
        memcpy(esp, window, 16);
    else
        memset(esp, 0, 16);
}

u32 boot_launch_at_ms(bool kbd_ready, u32 kbd_ready_ms, u8 timeout_s)
{
    u32 at = UEFI_AUTOLAUNCH_DELAY_MS;

    if (kbd_ready && kbd_ready_ms + MENU_KEY_MIN_MS > at)
        at = kbd_ready_ms + MENU_KEY_MIN_MS;
    if ((u32)timeout_s * 1000u > at)
        at = (u32)timeout_s * 1000u;
    return at;
}

static u32 put(char *out, u32 cap, u32 n, const char *s)
{
    for (; *s && n + 1 < cap; s++)
        out[n++] = *s;
    out[n] = 0;
    return n;
}

u32 boot_why_text(u8 why, u8 fail_code, u8 fails, char *out, u32 cap)
{
    char count[3] = {fails >= 10 ? (char)('0' + fails / 10) : (char)('0' + fails), fails >= 10 ? (char)('0' + fails % 10) : 0, 0};
    char code[3] = {'E', (char)('0' + fail_code % 10), 0};
    u32 n = 0;

    if (!cap)
        return 0;
    out[0] = 0;
    switch (why) {
        case BOOT_WHY_KEY:
            return put(out, cap, 0, "Space: menu, autoboot skipped");
        case BOOT_WHY_DEBUG:
            return put(out, cap, 0, "debug host attached: autoboot off (monitor: boot auto)");
        case BOOT_WHY_MACOS_NO_WRITE:
            return put(out, cap, 0, "macOS default needs a build with settings writes");
        case BOOT_WHY_FAILS:
            n = put(out, cap, n, "failed to start ");
            n = put(out, cap, n, count);
            n = put(out, cap, n, " times in a row, last ");
            return put(out, cap, n, code);
        default: /* an autoboot that is off is a configured state; a missing default is named by ob_menu_banner */
            return 0;
    }
}

bool boot_layout_target(const struct boot_in *in, bool set, u32 set_target, bool has_window, u32 *target, bool *downgraded)
{
    struct boot_out out;

    *downgraded = false;
    if (!boot_policy_names_target(in))
        return false;
    boot_policy(in, &out);
    if (set)
        out.target = set_target;
    if (out.target == OPENBOOT_BOOT_TARGET_INTERNAL && !has_window) {
        out.target = OPENBOOT_BOOT_TARGET_AUTO;
        *downgraded = true;
    }
    *target = out.target;
    return true;
}

u32 boot_secureboot_cmd(const char *value)
{
    if (!value)
        return SB_CMD_NONE;
    if (!strcmp(value, "1") || !strcmp(value, "on"))
        return SB_CMD_ON;
    if (!strcmp(value, "0") || !strcmp(value, "off"))
        return SB_CMD_OFF;
    return SB_CMD_BAD;
}

bool boot_secureboot_wanted(u32 cmd, bool monitor_on, bool default_on, bool has_record, u32 target)
{
    if (cmd == SB_CMD_ON || monitor_on)
        return true;
    if (cmd == SB_CMD_OFF)
        return false;
    /* target=auto (a monitor launch, an internal target downgraded without the window) leaves the choice to the firmware, which ends on the
     * internal Windows: the default covers it. Removable (the installer stick) and the menu stay off; no record (nothing named a target) stays off. */
    return default_on && has_record && (target == OPENBOOT_BOOT_TARGET_INTERNAL || target == OPENBOOT_BOOT_TARGET_AUTO);
}

void boot_layout_loader(const struct ob_settings *set, u32 target, const u8 esp[16], u8 out[96])
{
    memset(out, 0, 96);
    if (!set || !set->has_default || set->default_macos || !set->default_loader_len || target == OPENBOOT_BOOT_TARGET_MENU ||
        memcmp(set->default_esp, esp, 16) || set->default_loader_len > sizeof set->default_loader)
        return;
    memcpy(out, set->default_loader, set->default_loader_len);
}

enum boot_start boot_start(const struct boot_start_ops *ops, bool need_window, int *rc, const char **reason)
{
    *rc = ops->prepare(ops->ctx);
    if (*rc < 0)
        return BOOT_START_PREPARE_FAILED;
    /* the verdict is the one of a prepare that ran: the window is prepared here, before it is tested, not by the launch that follows */
    if (need_window) {
        ops->window_prepare(ops->ctx);
        if (!ops->window_ok(ops->ctx, reason))
            return BOOT_START_WINDOW_REFUSED;
    }
    ops->launch(ops->ctx, *rc);
    return BOOT_START_RETURNED;
}

void boot_window_once(bool *done, void (*prepare)(void *ctx), void *ctx)
{
    if (*done)
        return;
    *done = true;
    prepare(ctx);
}

bool boot_win_ranges_ok(const struct boot_win_ranges *taken, const struct boot_win_ranges *now)
{
    return !taken || (taken->ram_base == now->ram_base && taken->ram_size == now->ram_size && taken->media_base == now->media_base &&
                      taken->media_size == now->media_size);
}

int boot_win_ranges_verdict(const struct boot_win_ranges *taken, const struct boot_win_ranges *now,
                            void (*say)(void *ctx, const struct boot_win_ranges *taken, const struct boot_win_ranges *now), void *ctx)
{
    if (boot_win_ranges_ok(taken, now))
        return 0;
    say(ctx, taken, now);
    return -EL2_OVERLAP;
}

static bool word_is(const char *w, u32 n, const char *s)
{
    return strlen(s) == n && !memcmp(w, s, n);
}

const char *boot_launch_parse(const char *text, struct boot_launch_policy *p)
{
    bool have_target = false, have_esp = false, have_loader = false, have_dbg = false;

    memset(p, 0, sizeof(*p));
    while (*text) {
        const char *w = text, *eq;
        u32 n = 0, klen = 0;

        while (*text == ' ')
            text++;
        if (!*text)
            break;
        w = text;
        while (w[n] && w[n] != ' ')
            n++;
        text = w + n;
        for (eq = w; eq < w + n && *eq != '='; eq++)
            ;
        if (eq == w + n)
            return "boot policy: a word without '=' (target=, esp=, loader=)";
        klen = (u32)(eq - w);
        eq++;
        n -= klen + 1;
        if (word_is(w, klen, "target")) {
            if (have_target)
                return "boot policy: target= twice";
            have_target = true;
            if (word_is(eq, n, "auto"))
                p->target = OPENBOOT_BOOT_TARGET_AUTO;
            else if (word_is(eq, n, "internal"))
                p->target = OPENBOOT_BOOT_TARGET_INTERNAL;
            else if (word_is(eq, n, "removable"))
                p->target = OPENBOOT_BOOT_TARGET_REMOVABLE;
            else
                return "boot policy: target= takes auto, internal or removable";
        } else if (word_is(w, klen, "esp")) {
            if (have_esp)
                return "boot policy: esp= twice";
            have_esp = true;
            if (!ob_guid_from_text(eq, n, p->esp))
                return "boot policy: esp= takes a GUID (XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX)";
            p->has_esp = true;
        } else if (word_is(w, klen, "loader")) {
            if (have_loader)
                return "boot policy: loader= twice";
            have_loader = true;
            if (n >= sizeof p->loader || !OpenBootLoaderPathValid((const unsigned char *)eq, n))
                return "boot policy: loader= takes a path like \\EFI\\BOOT\\BOOTAA64.EFI (backslashes, no spaces, ends in .efi)";
            memcpy(p->loader, eq, n);
        } else if (word_is(w, klen, "dbgcore")) {
            if (have_dbg)
                return "boot policy: dbgcore= twice";
            have_dbg = true;
            if (!word_is(eq, n, "give"))
                return "boot policy: dbgcore= takes give";
            p->dbg_give = true;
        } else {
            return "boot policy: unknown word (target=, esp=, loader=)";
        }
    }
    if (!have_target && !have_dbg)
        return "boot policy: esp= and loader= need target=";
    if (!have_target && (have_esp || have_loader))
        return "boot policy: esp= and loader= need target=";
    if (have_loader && !p->has_esp)
        return "boot policy: loader= needs esp=";
    p->has_target = have_target;
    return NULL;
}
