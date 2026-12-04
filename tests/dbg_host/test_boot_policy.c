// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* boot_policy.h: menu or auto-boot, and the target (design A4, A6). */
#include "dbg_test.h"
#include "boot_policy.h"
#include "boot_fail.h"
#include "uefi_launch.h"
#include <string.h>

/* B(.fd_ok = 0) overrides the default on purpose */
#pragma clang diagnostic ignored "-Winitializer-overrides"

#define B(...) &(struct boot_in){.fd_ok = true, __VA_ARGS__}

static struct boot_out o;

static void run(const struct boot_in *in) { boot_policy(in, &o); }

/* S(...): settings with autoboot 1 and the default E (the window's ESP); B(...): fd_ok, use_settings, default_found, no key */
static const u8 E[16] = {0x02, 0xeb, 0x4d, 0x18, 0x9c, 0x55, 0xf4, 0x4f, 0x94, 0x51, 0xdc, 0x8e, 0x64, 0x5c, 0xad, 0x76};
static const u8 USB[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
static const struct ob_settings absent;
#define S(...) &(struct ob_settings){.store = OBST_OK, .autoboot = 1, .has_default = 1, .default_esp = {0x02, 0xeb, 0x4d, 0x18, 0x9c, 0x55, 0xf4, 0x4f, 0x94, 0x51, 0xdc, 0x8e, 0x64, 0x5c, 0xad, 0x76}, __VA_ARGS__}
#undef B
#define B(...) &(struct boot_in){.fd_ok = true, .use_settings = true, .default_found = true, __VA_ARGS__}

TEST(settings_autoboot_default_internal) {
    run(B(.set = S()));
    CHECK_EQ(o.action, BOOT_AUTOBOOT);
    CHECK_EQ(o.target, OPENBOOT_BOOT_TARGET_INTERNAL);
    CHECK_EQ(o.entry, OBE_WIN_ESP);
    CHECK_MEM(o.esp, E, 16);
    CHECK_EQ(o.code, 0);
}

/* The KIS hold: a host present (HOLD_DEBUG, debug_hold) stops the stored autoboot; `boot auto` clears debug_hold and the very same inputs autoboot. */
TEST(debug_hold_stops_a_settings_autoboot) {
    run(B(.set = S(), .hold = HOLD_DEBUG, .debug_hold = true));
    CHECK_EQ(o.action, BOOT_MENU);
    CHECK_EQ(o.why, BOOT_WHY_DEBUG);
    CHECK_EQ(o.code, 0);
}

TEST(debug_hold_beats_a_token_a_bad_fd_and_a_resume_flag) {
    run(B(.set = S(), .hold = HOLD_DEBUG, .debug_hold = true, .cmd_target = "removable", .resume = OB_RESUME_TARGET_REMOVABLE));
    CHECK_EQ(o.action, BOOT_MENU);
    CHECK_EQ(o.why, BOOT_WHY_DEBUG);
    run(B(.set = S(), .hold = HOLD_DEBUG, .debug_hold = true, .fd_ok = 0)); /* no E6 report for a sideloading host: it brings its own FD */
    CHECK_EQ(o.action, BOOT_MENU);
    CHECK_EQ(o.why, BOOT_WHY_DEBUG);
    CHECK_EQ(o.code, 0);
}

TEST(boot_auto_releases_the_hold_to_the_settings_policy) {
    run(B(.set = S(), .hold = HOLD_DEBUG, .debug_hold = false)); /* uefi_boot_auto: debug_hold false, the verdict is still DEBUG */
    CHECK_EQ(o.action, BOOT_AUTOBOOT);
    CHECK_EQ(o.target, OPENBOOT_BOOT_TARGET_INTERNAL);
    CHECK_MEM(o.esp, E, 16);
    run(B(.set = S(.autoboot = 0), .hold = HOLD_DEBUG, .debug_hold = false)); /* and the settings still say no */
    CHECK_EQ(o.action, BOOT_MENU);
    CHECK_EQ(o.why, BOOT_WHY_AUTOBOOT_OFF);
}

TEST(no_host_autoboots_as_before) {
    run(B(.set = S(), .hold = HOLD_DARK, .debug_hold = false));
    CHECK_EQ(o.action, BOOT_AUTOBOOT);
    CHECK_EQ(o.target, OPENBOOT_BOOT_TARGET_INTERNAL);
}

TEST(debug_hold_has_a_banner_text) {
    char t[96];

    CHECK(boot_why_text(BOOT_WHY_DEBUG, 0, 0, t, sizeof t));
    CHECK_STR(t, "debug host attached: autoboot off (monitor: boot auto)");
}

TEST(absent_settings_is_menu) {
    run(B(.set = &absent));
    CHECK_EQ(o.action, BOOT_MENU);
    CHECK_EQ(o.why, BOOT_WHY_AUTOBOOT_OFF);
}

TEST(autoboot_without_default) {
    run(B(.set = S(.has_default = 0)));
    CHECK_EQ(o.action, BOOT_MENU);
    CHECK_EQ(o.why, BOOT_WHY_NO_DEFAULT);
}

TEST(default_missing_never_removable) {
    run(B(.set = S(), .default_found = 0));
    CHECK_EQ(o.action, BOOT_MENU);
    CHECK_EQ(o.why, BOOT_WHY_DEFAULT_MISSING);
    CHECK(o.target != OPENBOOT_BOOT_TARGET_REMOVABLE);
}

/* owner override 2026-11-11: any OS found can be the default; the record names that entry */
TEST(default_removable_esp_boots_removable_by_its_guid) {
    run(B(.set = S(.default_esp = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16}), .default_kind = OBE_USB));
    CHECK_EQ(o.action, BOOT_AUTOBOOT);
    CHECK_EQ(o.target, OPENBOOT_BOOT_TARGET_REMOVABLE);
    CHECK_EQ(o.entry, OBE_USB);
    CHECK_MEM(o.esp, USB, 16);
}

TEST(default_removable_absent_is_menu_never_the_internal_disk) {
    run(B(.set = S(.default_esp = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16}), .default_found = 0));
    CHECK_EQ(o.action, BOOT_MENU);
    CHECK_EQ(o.why, BOOT_WHY_DEFAULT_MISSING);
    CHECK(o.target != OPENBOOT_BOOT_TARGET_INTERNAL && o.target != OPENBOOT_BOOT_TARGET_REMOVABLE);
}

TEST(default_macos_autoboots_the_macos_entry) {
    run(B(.set = S(.default_macos = 1, .default_esp = {0}), .default_kind = OBE_MACOS, .macos_write_ok = 1));
    CHECK_EQ(o.action, BOOT_AUTOBOOT);
    CHECK_EQ(o.entry, OBE_MACOS);
}

TEST(default_internal_autoboots_the_internal_windows) {
    run(B(.set = S(.default_internal = 1, .default_esp = {0}), .default_kind = OBE_WIN_ESP, .macos_write_ok = 0));
    CHECK_EQ(o.action, BOOT_AUTOBOOT);
    CHECK_EQ(o.entry, OBE_WIN_ESP);
    CHECK_EQ(o.target, OPENBOOT_BOOT_TARGET_INTERNAL);
}

/* I3: the macOS default is an unattended bank write (the count and alt-boot-volume): an image with settings writes compiled out goes to the menu */
TEST(default_macos_in_a_no_write_image_is_menu) {
    run(B(.set = S(.default_macos = 1, .default_esp = {0}), .default_kind = OBE_MACOS, .macos_write_ok = 0));
    CHECK_EQ(o.action, BOOT_MENU);
    CHECK_EQ(o.why, BOOT_WHY_MACOS_NO_WRITE);
    /* the Windows default does not write anything and is unaffected by the gate */
    run(B(.set = S(), .macos_write_ok = 0));
    CHECK_EQ(o.action, BOOT_AUTOBOOT);
}

/* R3: OpenBoot cannot observe whether macOS came up, so it does not count macOS starts: a macOS default with autoboot boots macOS on every power-on, with
 * no limit. The way out is Space at power-on (the menu); nothing in the settings changes between the starts. */
TEST(macos_default_boots_every_power_on_with_no_limit) {
    char v[8];

    for (int power_on = 0; power_on < 100; power_on++) {
        run(B(.set = S(.default_macos = 1, .default_esp = {0}), .default_kind = OBE_MACOS, .macos_write_ok = 1));
        CHECK_EQ(o.action, BOOT_AUTOBOOT);
        CHECK_EQ(o.entry, OBE_MACOS);
    }
    CHECK(!boot_fail_next_count(7, 0, v, sizeof v)); /* no failure code counts a macOS start (code 7 is retired) */
    run(B(.set = S(.default_macos = 1, .default_esp = {0}), .default_kind = OBE_MACOS, .macos_write_ok = 1, .key_menu = 1));
    CHECK_EQ(o.action, BOOT_MENU);
    CHECK_EQ(o.why, BOOT_WHY_KEY);
}

TEST(macos_menu_reason_for_a_build_without_settings_writes) {
    char t[96];

    CHECK(boot_why_text(BOOT_WHY_MACOS_NO_WRITE, 0, 0, t, sizeof t));
    CHECK_STR(t, "macOS default needs a build with settings writes");
}

TEST(key_beats_settings) {
    run(B(.set = S(), .key_menu = 1));
    CHECK_EQ(o.action, BOOT_MENU);
    CHECK_EQ(o.why, BOOT_WHY_KEY);
}

TEST(fails_three_menu) {
    run(B(.set = S(), .fails = 3));
    CHECK_EQ(o.action, BOOT_MENU);
    CHECK_EQ(o.why, BOOT_WHY_FAILS);
    run(B(.set = S(), .fails = 2));
    CHECK_EQ(o.action, BOOT_AUTOBOOT);
}

TEST(token_overrides_settings) {
    run(B(.use_settings = 0, .set = NULL, .cmd_target = "removable", .hold = HOLD_HELD));
    CHECK_EQ(o.action, BOOT_AUTOBOOT);
    CHECK_EQ(o.target, OPENBOOT_BOOT_TARGET_REMOVABLE);
}

TEST(dev_image_ignores_settings) {
    run(B(.use_settings = 0, .set = NULL, .hold = HOLD_DEBUG));
    CHECK_EQ(o.action, BOOT_MENU);
    CHECK_EQ(o.why, BOOT_WHY_DEV);
    CHECK_EQ(o.target, OPENBOOT_BOOT_TARGET_AUTO);
}

TEST(resumed_hold_autoboots) {
    run(B(.use_settings = 0, .hold = HOLD_HELD, .resume = OB_RESUME_TARGET_REMOVABLE));
    CHECK_EQ(o.action, BOOT_AUTOBOOT);
    CHECK_EQ(o.target, OPENBOOT_BOOT_TARGET_REMOVABLE);
}

TEST(menu_requests) {
    run(B(.set = S(), .cmd_boot = "menu"));
    CHECK_EQ(o.action, BOOT_MENU);
    CHECK_EQ(o.why, BOOT_WHY_KEY);
    run(B(.use_settings = 0, .hold = HOLD_HELD, .resume = OB_RESUME_MENU));
    CHECK_EQ(o.action, BOOT_MENU);
    CHECK_EQ(o.why, BOOT_WHY_KEY);
    run(B(.use_settings = 0, .hold = HOLD_HELD, .resume = OB_RESUME_NO_AUTOBOOT));
    CHECK_EQ(o.action, BOOT_MENU);
    CHECK_EQ(o.why, BOOT_WHY_KEY);
}

TEST(no_fd_is_menu_e6) {
    run(B(.set = S(), .fd_ok = 0));
    CHECK_EQ(o.action, BOOT_MENU);
    CHECK_EQ(o.code, 6);
}

TEST(held_resume_without_fd_is_menu_e6) {
    run(B(.use_settings = 0, .hold = HOLD_HELD, .fd_ok = 0));
    CHECK_EQ(o.action, BOOT_MENU);
    CHECK_EQ(o.code, 6);
}

TEST(only_an_instruction_or_a_choice_names_a_target) {
    CHECK(!boot_policy_names_target(B(.use_settings = 0, .hold = HOLD_DEBUG, .cmd_target = "nonsense")));
    CHECK(boot_policy_names_target(B(.cmd_target = "auto")));
    CHECK(boot_policy_names_target(B(.hold = HOLD_HELD, .resume = OB_RESUME_TARGET_REMOVABLE)));
    CHECK(boot_policy_names_target(B(.chosen = 1)));
    CHECK(!boot_policy_names_target(B(.set = S())));
}

TEST(removable_flag_beats_cmd_target) {
    run(B(.use_settings = 0, .hold = HOLD_HELD, .resume = OB_RESUME_TARGET_REMOVABLE, .cmd_target = "internal"));
    CHECK_EQ(o.target, OPENBOOT_BOOT_TARGET_REMOVABLE);
}

TEST(cmd_target_menu_held_autoboots_target_menu) {
    run(B(.use_settings = 0, .hold = HOLD_HELD, .cmd_target = "menu"));
    CHECK_EQ(o.action, BOOT_AUTOBOOT);
    CHECK_EQ(o.target, OPENBOOT_BOOT_TARGET_MENU);
}

TEST(launch_at) {
    CHECK_EQ(boot_launch_at_ms(1, 2700, 0), 10000);
    CHECK_EQ(boot_launch_at_ms(1, 9800, 0), 10300);
    CHECK_EQ(boot_launch_at_ms(0, 0, 0), 10000);
    CHECK_EQ(boot_launch_at_ms(1, 2700, 30), 30000);
}

TEST(why_lines) {
    char t[96];
    u32 n;

    n = boot_why_text(BOOT_WHY_FAILS, 4, 3, t, sizeof t);
    CHECK_EQ(n, strlen(t));
    CHECK_STR(t, "failed to start 3 times in a row, last E4");
    n = boot_why_text(BOOT_WHY_KEY, 0, 0, t, sizeof t);
    CHECK(n && n == strlen(t));
    CHECK_EQ(boot_why_text(BOOT_WHY_AUTOBOOT_OFF, 0, 0, t, sizeof t), 0); /* a configured state, nothing to explain */
    CHECK_EQ(boot_why_text(BOOT_WHY_NO_DEFAULT, 0, 0, t, sizeof t), 0);
    CHECK_EQ(boot_why_text(BOOT_WHY_DEFAULT_MISSING, 0, 0, t, sizeof t), 0); /* ob_menu_banner names the GUID */
}

/* boot_layout_target: what the layout carries */
static u32 lt;
static bool dg;
static bool layout(const struct boot_in *in, bool set, u32 set_target, bool has_window) {
    lt = 99;
    return boot_layout_target(in, set, set_target, has_window, &lt, &dg);
}

TEST(layout_internal_with_window_stays_internal) {
    CHECK(layout(B(.chosen = 1), true, OPENBOOT_BOOT_TARGET_INTERNAL, true));
    CHECK_EQ(lt, OPENBOOT_BOOT_TARGET_INTERNAL);
    CHECK(!dg);
}

TEST(layout_internal_without_window_is_auto_and_said) {
    CHECK(layout(B(.chosen = 1), true, OPENBOOT_BOOT_TARGET_INTERNAL, false));
    CHECK_EQ(lt, OPENBOOT_BOOT_TARGET_AUTO);
    CHECK(dg);
    CHECK(layout(B(.cmd_target = "internal"), false, 0, false));
    CHECK_EQ(lt, OPENBOOT_BOOT_TARGET_AUTO);
}

TEST(layout_no_instruction_no_record_even_after_autoboot_ran) {
    /* a held plain resume on a development image: uefi_autoboot ran with AUTO, nothing asked for a record */
    CHECK(!layout(B(.use_settings = 0, .hold = HOLD_HELD), true, OPENBOOT_BOOT_TARGET_AUTO, true));
    CHECK(!layout(B(.use_settings = 0, .hold = HOLD_DEBUG), false, 0, true));
}

TEST(layout_autoboot_target_wins_when_something_asked) {
    CHECK(layout(B(.chosen = 1), true, OPENBOOT_BOOT_TARGET_REMOVABLE, true));
    CHECK_EQ(lt, OPENBOOT_BOOT_TARGET_REMOVABLE);
}

/* boot_layout_esp: which partition the record names */
static const u8 WIN[16] = {9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9};
static const u8 NONE[16];
static u8 le[16];

TEST(layout_esp_is_the_chosen_entrys_partition) {
    boot_layout_esp(OPENBOOT_BOOT_TARGET_REMOVABLE, USB, WIN, true, le);
    CHECK_MEM(le, USB, 16);
    boot_layout_esp(OPENBOOT_BOOT_TARGET_INTERNAL, USB, WIN, true, le);
    CHECK_MEM(le, USB, 16);
}

TEST(layout_esp_of_a_token_is_the_windows_but_no_stick_is_named_by_it) {
    boot_layout_esp(OPENBOOT_BOOT_TARGET_INTERNAL, NONE, WIN, true, le);
    CHECK_MEM(le, WIN, 16);
    boot_layout_esp(OPENBOOT_BOOT_TARGET_AUTO, NONE, WIN, true, le);
    CHECK_MEM(le, WIN, 16);
    boot_layout_esp(OPENBOOT_BOOT_TARGET_REMOVABLE, NONE, WIN, true, le); /* the firmware would look for a stick with the internal ESP's GUID */
    CHECK_MEM(le, NONE, 16);
    boot_layout_esp(OPENBOOT_BOOT_TARGET_AUTO, NONE, WIN, false, le);
    CHECK_MEM(le, NONE, 16);
}

TEST(layout_menu_entry_gets_a_record_on_a_development_image) {
    /* the operator picked an entry in the menu: its target goes to the firmware even with no token and no standalone build */
    CHECK(layout(B(.use_settings = 0, .hold = HOLD_DEBUG, .chosen = 1), true, OPENBOOT_BOOT_TARGET_MENU, true));
    CHECK_EQ(lt, OPENBOOT_BOOT_TARGET_MENU);
    CHECK(layout(B(.use_settings = 0, .hold = HOLD_DEBUG, .chosen = 1), true, OPENBOOT_BOOT_TARGET_REMOVABLE, false));
    CHECK_EQ(lt, OPENBOOT_BOOT_TARGET_REMOVABLE);
    CHECK(!layout(B(.use_settings = 0, .hold = HOLD_DEBUG, .chosen = 0), true, OPENBOOT_BOOT_TARGET_MENU, true));
}

/* ob-default's loader path reaches the record only for the ESP it names and a target that starts an ESP */
static struct ob_settings lset;
static const u8 LP[] = "\\EFI\\debian\\grubaa64.efi";
static u8 lo[96];

static void loader_set(void)
{
    memset(&lset, 0, sizeof lset);
    lset.has_default = true;
    memcpy(lset.default_esp, USB, 16);
    memcpy(lset.default_loader, LP, sizeof LP - 1);
    lset.default_loader_len = sizeof LP - 1;
}

TEST(layout_loader_is_the_defaults_for_the_esp_it_names) {
    loader_set();
    boot_layout_loader(&lset, OPENBOOT_BOOT_TARGET_REMOVABLE, USB, lo);
    CHECK(!strcmp((const char *)lo, "\\EFI\\debian\\grubaa64.efi"));
    boot_layout_loader(&lset, OPENBOOT_BOOT_TARGET_INTERNAL, USB, lo);
    CHECK(lo[0]);
}

TEST(layout_loader_is_none_for_another_esp_a_menu_macos_or_no_settings) {
    loader_set();
    boot_layout_loader(&lset, OPENBOOT_BOOT_TARGET_INTERNAL, WIN, lo);
    CHECK(!lo[0]);
    boot_layout_loader(&lset, OPENBOOT_BOOT_TARGET_MENU, USB, lo);
    CHECK(!lo[0]);
    lset.default_macos = true;
    boot_layout_loader(&lset, OPENBOOT_BOOT_TARGET_INTERNAL, USB, lo);
    CHECK(!lo[0]);
    loader_set();
    boot_layout_loader(NULL, OPENBOOT_BOOT_TARGET_INTERNAL, USB, lo);
    CHECK(!lo[0]);
    lset.default_loader_len = 0;
    boot_layout_loader(&lset, OPENBOOT_BOOT_TARGET_INTERNAL, USB, lo);
    CHECK(!lo[0]);
}

/* The record an autoboot with no monitor target hands the firmware (uefi_launch.c boot_target_for_layout, no uefi_set_monitor_policy, so no g_boot_loader), the way
 * d9591d3's installed autoboot builds it: INTERNAL, the ESP of the stored default (esp:184DEB02), and the loader of that default when it has one. The integration
 * (ac246cf's target handling) must leave all three as they were. */
TEST(autoboot_record_unchanged_without_target) {
    struct ob_settings sl = {.store = OBST_OK, .autoboot = 1, .has_default = 1};

    memcpy(sl.default_esp, E, 16);
    run(B(.set = &sl));
    CHECK_EQ(o.action, BOOT_AUTOBOOT);
    CHECK(layout(B(.set = &sl, .chosen = 1), true, o.target, true));
    CHECK_EQ(lt, OPENBOOT_BOOT_TARGET_INTERNAL);
    CHECK(!dg);
    boot_layout_esp(lt, o.esp, WIN, true, le);
    CHECK_MEM(le, E, 16);
    boot_layout_loader(&sl, lt, le, lo);
    CHECK(!lo[0]); /* a default with no loader: the firmware's own choice */
    memcpy(sl.default_loader, LP, sizeof LP - 1);
    sl.default_loader_len = sizeof LP - 1;
    boot_layout_loader(&sl, lt, le, lo);
    CHECK(!strcmp((const char *)lo, "\\EFI\\debian\\grubaa64.efi"));
}

/* boot_start: the internal-disk start prepares the window before it tests it, and launches only on a good window.
 * The fake window is "not prepared" until window_prepare ran, as el2_nvme_med is until el2_nvme_med_prepare ran; the fake launch
 * prepares the window the way uefi_launch does (boot_window_once), and is the only thing that can write to the disk. */
struct fake {
    bool good;        /* what the GPT check of the prepare will say */
    bool prep_fail;   /* uefi_prepare refuses */
    bool win_done;    /* boot_window_once's flag */
    bool prepared;    /* the prepare of the window ran */
    int window_prepares, prepares, launches, disk_writes, order;
    int prepared_at, tested_at;
    const char *reason;
    struct boot_start_ops ops;
};
static int f_prepare(void *c) { struct fake *f = c; f->prepares++; return f->prep_fail ? -2 : 5000; }
static void f_window_prepare_raw(void *c)
{
    struct fake *f = c;

    f->window_prepares++;
    f->prepared = true;
    f->prepared_at = ++f->order;
}
static void f_window_prepare(void *c)
{
    struct fake *f = c;

    boot_window_once(&f->win_done, f_window_prepare_raw, f);
}
static bool f_window_ok(void *c, const char **reason)
{
    struct fake *f = c;

    f->tested_at = ++f->order;
    *reason = !f->prepared ? "not prepared" : f->good ? "ok" : f->reason;
    return f->prepared && f->good;
}
static int f_launch(void *c, int prepared)
{
    struct fake *f = c;

    f_window_prepare(f);
    f->launches++;
    f->disk_writes += f->good; /* a guest only writes inside a window that was accepted */
    return -4;
}
static void fake_init(struct fake *f, bool good)
{
    *f = (struct fake){.good = good, .reason = "apple-overlap"};
    f->ops = (struct boot_start_ops){f, f_prepare, f_window_prepare, f_window_ok, f_launch};
}
static enum boot_start start(struct fake *f, bool need_window, const char **reason)
{
    int rc = 0;

    *reason = "";
    return boot_start(&f->ops, need_window, &rc, reason);
}

/* unattended autoboot (uefi_autoboot) and the menu's start run the same sequence; two names so a failure says which */
static void internal_good(void)
{
    struct fake f;
    const char *why;

    fake_init(&f, true);
    CHECK_EQ(start(&f, true, &why), BOOT_START_RETURNED);
    CHECK_EQ(f.launches, 1);
    CHECK_EQ(f.window_prepares, 1);
    CHECK(f.prepared_at < f.tested_at);
}

static void internal_refused(void)
{
    struct fake f;
    const char *why;

    fake_init(&f, false);
    CHECK_EQ(start(&f, true, &why), BOOT_START_WINDOW_REFUSED);
    CHECK_STR(why, "apple-overlap"); /* the check's own reason, not "not prepared" */
    CHECK_EQ(f.launches, 0);
    CHECK_EQ(f.disk_writes, 0);
}

TEST(autoboot_internal_good_window_launches) { internal_good(); }
TEST(autoboot_internal_refused_window_never_launches_and_names_the_reason) { internal_refused(); }
TEST(menu_internal_good_window_launches) { internal_good(); }
TEST(menu_internal_refused_window_never_launches_and_names_the_reason) { internal_refused(); }

TEST(a_failed_prepare_neither_prepares_the_window_nor_launches) {
    struct fake f;
    const char *why;
    int rc = 0;

    fake_init(&f, true);
    f.prep_fail = true;
    why = "";
    CHECK_EQ(boot_start(&f.ops, true, &rc, &why), BOOT_START_PREPARE_FAILED);
    CHECK_EQ(rc, -2);
    CHECK_EQ(f.window_prepares, 0);
    CHECK_EQ(f.launches, 0);
}

/* a no-write build: el2_nvme_med_window_ok is true with "ok (not enabled)" for an accepted GPT, false for a refused one */
TEST(no_write_build_accepted_window_launches_refused_window_does_not) {
    struct fake f;
    const char *why;

    fake_init(&f, true);
    CHECK_EQ(start(&f, true, &why), BOOT_START_RETURNED);
    CHECK_EQ(f.launches, 1);
    fake_init(&f, false);
    f.reason = "no-gpt";
    CHECK_EQ(start(&f, true, &why), BOOT_START_WINDOW_REFUSED);
    CHECK_STR(why, "no-gpt");
    CHECK_EQ(f.launches, 0);
}

/* the monitor's `uefi launch` goes straight to uefi_launch: the window is prepared there, once; a second start, or an early prepare, is not a second prepare */
TEST(monitor_launch_prepares_the_window_once) {
    struct fake f;

    fake_init(&f, true);
    f_launch(&f, 0);
    CHECK_EQ(f.window_prepares, 1);
    f_launch(&f, 0);
    CHECK_EQ(f.window_prepares, 1);
    CHECK_EQ(f.launches, 2);
}

TEST(window_prepared_by_the_start_is_not_prepared_again_by_the_launch) {
    struct fake f;
    const char *why;

    fake_init(&f, true);
    CHECK_EQ(start(&f, true, &why), BOOT_START_RETURNED);
    CHECK_EQ(f.window_prepares, 1);
    /* a refused start (launch returned) and a retry from the menu */
    CHECK_EQ(start(&f, true, &why), BOOT_START_RETURNED);
    CHECK_EQ(f.window_prepares, 1);
}

TEST(a_start_without_a_window_check_does_not_test_or_prepare_it_itself) {
    struct fake f;
    const char *why;

    fake_init(&f, false);
    CHECK_EQ(start(&f, false, &why), BOOT_START_RETURNED);
    CHECK_EQ(f.tested_at, 0);
    CHECK_EQ(f.launches, 1);
}

/* the launch's own prepare must give the mediator's DMA bounds again: a handoff that differs refuses the launch */
TEST(win_ranges_unprepared_or_equal_are_ok) {
    struct boot_win_ranges a = {0x800000000ull, 0x3f000000ull, 0x83f000000ull, 0x1000000ull};
    struct boot_win_ranges b = a;

    CHECK(boot_win_ranges_ok(NULL, &a));
    CHECK(boot_win_ranges_ok(&a, &b));
}

TEST(win_ranges_that_differ_refuse_the_launch) {
    struct boot_win_ranges a = {0x800000000ull, 0x3f000000ull, 0, 0};
    struct boot_win_ranges b = a;

    b.ram_size -= 0x1000000;        /* the GOP buffer withheld the second time */
    CHECK(!boot_win_ranges_ok(&a, &b));
    b = a;
    b.media_base = 0x83f000000ull;  /* the stick appeared between the two prepares */
    b.media_size = 0x1000000;
    CHECK(!boot_win_ranges_ok(&a, &b));
    b = a;
    b.ram_base += 0x1000;
    CHECK(!boot_win_ranges_ok(&a, &b));
}

/* The launch compares the handoff it jumps with against the ranges the mediator took, at the second prepare (before the hand-over) and again at the
 * third (hand_over_usb_ports re-prepares after a dropped port): a moved range refuses with -EL2_OVERLAP and says both sets on the console. */
struct say_log {
    int calls;
    struct boot_win_ranges now, taken;
};

static void say(void *ctx, const struct boot_win_ranges *taken, const struct boot_win_ranges *now)
{
    struct say_log *l = ctx;

    l->calls++;
    l->taken = *taken;
    l->now = *now;
}

TEST(win_ranges_verdict_refuses_a_moved_range_with_overlap_and_says_both) {
    struct boot_win_ranges taken = {0x800000000ull, 0x3f000000ull, 0x83f000000ull, 0x1000000ull};
    struct boot_win_ranges third = taken;
    struct say_log l = {0};

    CHECK_EQ(boot_win_ranges_verdict(&taken, &taken, say, &l), 0);   /* the second prepare: the same */
    CHECK_EQ(l.calls, 0);
    CHECK_EQ(boot_win_ranges_verdict(&taken, &third, say, &l), 0);   /* the third prepare: the same */
    CHECK_EQ(l.calls, 0);
    third.ram_size -= 0x1000000;                                     /* a dropped port re-prepared with a different window */
    CHECK_EQ(boot_win_ranges_verdict(&taken, &third, say, &l), -EL2_OVERLAP);
    CHECK_EQ(l.calls, 1);
    CHECK_EQ(l.now.ram_size, third.ram_size);
    CHECK_EQ(l.taken.ram_size, taken.ram_size);
    CHECK_EQ(l.taken.media_base, taken.media_base);
}

TEST(win_ranges_verdict_without_a_prepared_window_is_ok) {
    struct boot_win_ranges now = {0x800000000ull, 0x3f000000ull, 0, 0};
    struct say_log l = {0};

    CHECK_EQ(boot_win_ranges_verdict(NULL, &now, say, &l), 0);
    CHECK_EQ(l.calls, 0);
}

/* the monitor's boot policy (uefi launch target= esp= loader=) */
static const char *lp(const char *text, struct boot_launch_policy *p) { return boot_launch_parse(text, p); }

TEST(launch_policy_removable_alone) {
    struct boot_launch_policy p;

    CHECK(!lp("target=removable", &p));
    CHECK_EQ(p.target, OPENBOOT_BOOT_TARGET_REMOVABLE);
    CHECK(!p.has_esp);
    CHECK_EQ(p.loader[0], 0);
}

TEST(launch_policy_targets_esp_and_loader_in_any_order) {
    struct boot_launch_policy p;

    CHECK(!lp("target=auto", &p));
    CHECK_EQ(p.target, OPENBOOT_BOOT_TARGET_AUTO);
    CHECK(!lp("target=internal", &p));
    CHECK_EQ(p.target, OPENBOOT_BOOT_TARGET_INTERNAL);
    CHECK(!lp("loader=\\EFI\\BOOT\\BOOTAA64.EFI esp=184DEB02-559C-4FF4-9451-DC8E645CAD76 target=removable", &p));
    CHECK_EQ(p.target, OPENBOOT_BOOT_TARGET_REMOVABLE);
    CHECK(p.has_esp);
    CHECK_MEM(p.esp, E, 16); /* GPT order */
    CHECK_STR((const char *)p.loader, "\\EFI\\BOOT\\BOOTAA64.EFI");
}

TEST(launch_policy_refuses_what_it_does_not_know) {
    struct boot_launch_policy p;
    static const char *const bad[] = {
        "", "esp=184DEB02-559C-4FF4-9451-DC8E645CAD76", "target=menu", "target=", "target=Removable", "target=removable target=auto", "target=removable x",
        "target=removable foo=bar", "target=removable esp=184DEB02", "target=removable esp=184DEB02-559C-4FF4-9451-0123456789AG",
        "target=removable esp=184DEB02-559C-4FF4-9451-DC8E645CAD76 esp=184DEB02-559C-4FF4-9451-DC8E645CAD76",
        "target=removable loader=\\EFI\\BOOT\\BOOTAA64.EFI", /* a loader needs an esp */
        "target=removable esp=184DEB02-559C-4FF4-9451-DC8E645CAD76 loader=EFI\\BOOT\\BOOTAA64.EFI",
        "target=removable esp=184DEB02-559C-4FF4-9451-DC8E645CAD76 loader=\\EFI\\..\\x.efi",
        "target=removable esp=184DEB02-559C-4FF4-9451-DC8E645CAD76 loader=\\EFI\\BOOT\\x.txt",
    };

    for (unsigned i = 0; i < sizeof bad / sizeof *bad; i++)
        CHECK(lp(bad[i], &p) != NULL);
}

/* dbgcore=give (all-cores plan T10): a fourth word of the launch policy text. Alone it makes no boot policy (has_target false); with target= both are set. */
TEST(launch_policy_dbgcore_give_alone_has_no_target) {
    struct boot_launch_policy p;

    CHECK(lp("dbgcore=give", &p) == NULL);
    CHECK(p.dbg_give);
    CHECK(!p.has_target);
}

TEST(launch_policy_dbgcore_give_with_target) {
    struct boot_launch_policy p;

    CHECK(lp("dbgcore=give target=removable", &p) == NULL);
    CHECK(p.dbg_give && p.has_target);
    CHECK_EQ(p.target, OPENBOOT_BOOT_TARGET_REMOVABLE);
    CHECK(lp("target=removable", &p) == NULL);
    CHECK(!p.dbg_give && p.has_target);
}

TEST(launch_policy_dbgcore_refuses_other_values_and_repeats) {
    struct boot_launch_policy p;

    CHECK(lp("dbgcore=keep", &p) != NULL);
    CHECK(lp("dbgcore=", &p) != NULL);
    CHECK(lp("dbgcore=give dbgcore=give", &p) != NULL);
    CHECK(lp("dbgcore=give esp=00000000-0000-0000-0000-000000000001", &p) != NULL); /* esp= still needs target= */
    CHECK(lp("loader=\\EFI\\BOOT\\BOOTAA64.EFI dbgcore=give", &p) != NULL);
}

/* Secure Boot for a boot: an explicit on wins, an explicit off beats the default, the default is the internal target of a record only */
TEST(secureboot_cmd_values) {
    CHECK_EQ(boot_secureboot_cmd(NULL), SB_CMD_NONE);
    CHECK_EQ(boot_secureboot_cmd("1"), SB_CMD_ON);
    CHECK_EQ(boot_secureboot_cmd("on"), SB_CMD_ON);
    CHECK_EQ(boot_secureboot_cmd("0"), SB_CMD_OFF);
    CHECK_EQ(boot_secureboot_cmd("off"), SB_CMD_OFF);
    CHECK_EQ(boot_secureboot_cmd("ON"), SB_CMD_BAD);
    CHECK_EQ(boot_secureboot_cmd(""), SB_CMD_BAD);
    CHECK_EQ(boot_secureboot_cmd("2"), SB_CMD_BAD);
}

TEST(secureboot_default_off_build_is_the_one_shot_only) {
    CHECK(!boot_secureboot_wanted(SB_CMD_NONE, false, false, true, OPENBOOT_BOOT_TARGET_INTERNAL));
    CHECK(!boot_secureboot_wanted(SB_CMD_BAD, false, false, true, OPENBOOT_BOOT_TARGET_INTERNAL));
    CHECK(!boot_secureboot_wanted(SB_CMD_OFF, false, false, true, OPENBOOT_BOOT_TARGET_INTERNAL));
    CHECK(boot_secureboot_wanted(SB_CMD_ON, false, false, false, OPENBOOT_BOOT_TARGET_AUTO));
    CHECK(boot_secureboot_wanted(SB_CMD_NONE, true, false, false, OPENBOOT_BOOT_TARGET_AUTO));
}

TEST(secureboot_default_on_covers_the_internal_windows_only) {
    CHECK(boot_secureboot_wanted(SB_CMD_NONE, false, true, true, OPENBOOT_BOOT_TARGET_INTERNAL));
    CHECK(boot_secureboot_wanted(SB_CMD_BAD, false, true, true, OPENBOOT_BOOT_TARGET_INTERNAL)); /* a typo is never "off by accident" */
    CHECK(!boot_secureboot_wanted(SB_CMD_NONE, false, true, true, OPENBOOT_BOOT_TARGET_REMOVABLE));
    CHECK(boot_secureboot_wanted(SB_CMD_NONE, false, true, true, OPENBOOT_BOOT_TARGET_AUTO)); /* `uefi launch target=auto` ends on the internal Windows */
    CHECK(!boot_secureboot_wanted(SB_CMD_NONE, false, true, false, OPENBOOT_BOOT_TARGET_AUTO)); /* no record: nothing named a target */
    CHECK(!boot_secureboot_wanted(SB_CMD_OFF, false, true, true, OPENBOOT_BOOT_TARGET_AUTO));
    CHECK(!boot_secureboot_wanted(SB_CMD_NONE, false, false, true, OPENBOOT_BOOT_TARGET_AUTO));
    CHECK(!boot_secureboot_wanted(SB_CMD_NONE, false, true, true, OPENBOOT_BOOT_TARGET_MENU));
    CHECK(!boot_secureboot_wanted(SB_CMD_NONE, false, true, false, OPENBOOT_BOOT_TARGET_INTERNAL)); /* no record: nothing named the target */
}

TEST(secureboot_explicit_off_beats_the_default_explicit_on_beats_off) {
    CHECK(!boot_secureboot_wanted(SB_CMD_OFF, false, true, true, OPENBOOT_BOOT_TARGET_INTERNAL));
    CHECK(boot_secureboot_wanted(SB_CMD_ON, false, true, true, OPENBOOT_BOOT_TARGET_REMOVABLE));
    CHECK(boot_secureboot_wanted(SB_CMD_OFF, true, true, true, OPENBOOT_BOOT_TARGET_INTERNAL)); /* the monitor's explicit on */
}
