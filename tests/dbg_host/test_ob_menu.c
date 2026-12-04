// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The boot menu's pure side (ob_menu.c): which entry the stored default names, which entries can be the default, the variables
 * one action writes, the record an entry starts. Synthetic settings and entries only. */
#include <string.h>
#include "boot_policy.h"
#include "dbg_test.h"
#include "ob_menu.h"
#include "derive_fx.h"

static const u8 OB[16] = OB_NV_GUID;
static const char E_TEXT[] = "184DEB02-559C-4FF4-9451-DC8E645CAD76";
static const char X_TEXT[] = "11111111-2222-3333-4444-555555555555";
static const char U_TEXT[] = "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE";

static void guid(u8 g[16], const char *t)
{
    CHECK(ob_guid_from_text(t, 36, g));
}

static struct ob_entry ent(u8 kind, bool present, const char *esp_text, const char *name)
{
    struct ob_entry e;

    memset(&e, 0, sizeof e);
    e.kind = kind;
    e.present = present;
    if (esp_text)
        guid(e.esp, esp_text);
    strcpy(e.name, name);
    return e;
}

static struct ob_settings sett(bool has_default, const char *esp_text, bool autoboot)
{
    struct ob_settings s;

    memset(&s, 0, sizeof s);
    s.store = OBST_OK;
    s.autoboot = autoboot;
    s.has_default = has_default;
    if (esp_text)
        guid(s.default_esp, esp_text);
    return s;
}

/* the internal Windows entry carries no ESP: it is found in the slot's window at boot */
#define WIN(p) ent(OBE_WIN_ESP, (p), NULL, "Windows (internal)")
#define USB(p, g) ent(OBE_USB, (p), (g), "USB: stick")
#define MAC(p) ent(OBE_MACOS, (p), NULL, "macOS")
#define FW() ent(OBE_FIRMWARE, true, NULL, "Firmware menu")
#define OPT() ent(OBE_OPTIONS, true, NULL, "Options")

static struct nvb_var v[4];
static char vb[4][OB_NV_VALUE_MAX + 1];
static const char *why;

TEST(default_by_guid_not_index)
{
    struct ob_entry a[3] = {MAC(true), USB(true, E_TEXT), WIN(true)}, b[2] = {WIN(true), MAC(true)};
    struct ob_settings s = sett(true, E_TEXT, true);

    CHECK_EQ(ob_menu_default(a, 3, &s), 1);
    CHECK_EQ(ob_menu_default(b, 2, &s), -1); /* the stored esp: names a medium by its GUID; the internal Windows has none to match */
}

TEST(default_internal_names_the_windows_entry)
{
    struct ob_entry a[3] = {USB(true, U_TEXT), WIN(true), MAC(true)}, off[2] = {WIN(false), MAC(true)};
    struct ob_settings s = sett(true, NULL, true);

    s.default_internal = true;
    CHECK_EQ(ob_menu_default(a, 3, &s), 1);
    CHECK_EQ(ob_menu_default(off, 2, &s), -1); /* the entry is not there (a build with no window): nothing starts */
    s.default_internal = false;
    CHECK_EQ(ob_menu_default(a, 3, &s), -1); /* a zero esp: names nothing */
}

TEST(no_stored_default_names_no_entry)
{
    struct ob_entry a[2] = {WIN(true), MAC(true)};
    struct ob_settings s = sett(false, NULL, true);

    CHECK_EQ(ob_menu_default(a, 2, &s), -1);
}

TEST(default_guid_not_found_is_missing)
{
    struct ob_entry a[2] = {WIN(true), MAC(true)};
    struct ob_settings s = sett(true, X_TEXT, true);

    CHECK_EQ(ob_menu_default(a, 2, &s), -1);
}

TEST(default_entry_not_present_is_missing)
{
    struct ob_entry a[2] = {WIN(false), MAC(true)};
    struct ob_settings s = sett(true, E_TEXT, true);

    CHECK_EQ(ob_menu_default(a, 2, &s), -1);
}

TEST(default_removable_esp_present_and_absent)
{
    struct ob_entry in[3] = {WIN(true), USB(true, U_TEXT), MAC(true)}, out[3] = {WIN(true), USB(false, U_TEXT), MAC(true)};
    struct ob_settings s = sett(true, U_TEXT, true);

    CHECK_EQ(ob_menu_default(in, 3, &s), 1);
    CHECK_EQ(ob_menu_default(out, 3, &s), -1); /* never another entry, never the internal ESP */
}

TEST(default_macos)
{
    struct ob_entry a[2] = {WIN(true), MAC(true)}, b[2] = {WIN(true), MAC(false)};
    struct ob_settings s = sett(true, NULL, true);

    s.default_macos = true;
    CHECK_EQ(ob_menu_default(a, 2, &s), 1);
    CHECK_EQ(ob_menu_default(b, 2, &s), -1);
}

TEST(default_esp_does_not_name_the_internal_windows_entry)
{
    struct ob_entry a[2] = {WIN(true), USB(true, X_TEXT)};
    struct ob_settings s = sett(true, X_TEXT, true);

    CHECK_EQ(ob_menu_default(a, 2, &s), 1);
}

TEST(which_entries_can_be_the_default)
{
    struct ob_entry win = WIN(true), win_off = WIN(false), usb = USB(true, U_TEXT), usb_noguid = USB(true, NULL), usb_off = USB(false, U_TEXT),
                    mac = MAC(true), mac_off = MAC(false), fw = FW(), opt = OPT();

    CHECK(ob_menu_can_default(&win)); /* named by its kind, no ESP needed */
    CHECK(!ob_menu_can_default(&win_off));
    CHECK(ob_menu_can_default(&usb));
    CHECK(!ob_menu_can_default(&usb_noguid)); /* a medium whose partition GUID is not known cannot be named */
    CHECK(!ob_menu_can_default(&usb_off));
    CHECK(ob_menu_can_default(&mac));
    CHECK(!ob_menu_can_default(&mac_off));
    CHECK(!ob_menu_can_default(&fw));
    CHECK(!ob_menu_can_default(&opt));
}

TEST(make_default_names_the_internal_windows)
{
    struct ob_entry w = WIN(true);
    struct ob_settings s = sett(false, NULL, false);

    CHECK_EQ(ob_menu_action_vars(OBA_MAKE_DEFAULT, &w, &s, v, vb, 4, &why), 1);
    CHECK_STR(v[0].name, "ob-default");
    CHECK_STR(v[0].value, "internal");
    CHECK_MEM(v[0].guid, OB, 16);
}

TEST(make_default_names_a_removable_esp)
{
    struct ob_entry u = USB(true, U_TEXT);
    struct ob_settings s = sett(false, NULL, false);

    CHECK_EQ(ob_menu_action_vars(OBA_MAKE_DEFAULT, &u, &s, v, vb, 4, &why), 1);
    CHECK_STR(v[0].value, "esp:AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE");
}

TEST(make_default_names_macos)
{
    struct ob_entry m = MAC(true);
    struct ob_settings s = sett(false, NULL, false);

    CHECK_EQ(ob_menu_action_vars(OBA_MAKE_DEFAULT, &m, &s, v, vb, 4, &why), 1);
    CHECK_STR(v[0].value, "macos");
}

TEST(make_default_refused_for_what_is_not_an_os)
{
    struct ob_entry f = FW(), o = OPT(), absent = WIN(false), noguid = USB(true, NULL);
    struct ob_settings s = sett(false, NULL, false);
    const struct ob_entry *no[] = {&f, &o, &absent, &noguid};

    for (unsigned i = 0; i < 4; i++) {
        why = NULL;
        CHECK_EQ(ob_menu_action_vars(OBA_MAKE_DEFAULT, no[i], &s, v, vb, 4, &why), 0);
        CHECK(why && *why);
    }
    CHECK_EQ(ob_menu_action_vars(OBA_MAKE_DEFAULT, NULL, &s, v, vb, 4, &why), 0);
}

TEST(autoboot_needs_a_default)
{
    struct ob_entry w = WIN(true);
    struct ob_settings s = sett(false, NULL, false);

    why = NULL;
    CHECK_EQ(ob_menu_action_vars(OBA_TOGGLE_AUTOBOOT, &w, &s, v, vb, 4, &why), 0);
    CHECK(why && strstr(why, "default"));
}

TEST(autoboot_toggles)
{
    struct ob_entry w = WIN(true);
    struct ob_settings off = sett(true, E_TEXT, false), on = sett(true, E_TEXT, true), on_nodef = sett(false, NULL, true);

    CHECK_EQ(ob_menu_action_vars(OBA_TOGGLE_AUTOBOOT, &w, &on, v, vb, 4, &why), 1);
    CHECK_STR(v[0].name, "ob-autoboot");
    CHECK_STR(v[0].value, "0");
    CHECK_EQ(ob_menu_action_vars(OBA_TOGGLE_AUTOBOOT, &w, &off, v, vb, 4, &why), 1);
    CHECK_STR(v[0].value, "1");
    CHECK_MEM(v[0].guid, OB, 16);
    CHECK_EQ(ob_menu_action_vars(OBA_TOGGLE_AUTOBOOT, &w, &on_nodef, v, vb, 4, &why), 1); /* turning it off never needs a default */
    CHECK_STR(v[0].value, "0");
}

TEST(start_clears_lastfail)
{
    struct ob_entry w = WIN(true);
    struct ob_settings s = sett(true, E_TEXT, true);

    s.fail_code = 4;
    s.fail_count = 2;
    CHECK_EQ(ob_menu_action_vars(OBA_START, &w, &s, v, vb, 4, &why), 1);
    CHECK_STR(v[0].name, "ob-lastfail");
    CHECK(v[0].value == NULL);
    s.fail_code = s.fail_count = 0;
    why = NULL;
    CHECK_EQ(ob_menu_action_vars(OBA_START, &w, &s, v, vb, 4, &why), 0);
    CHECK(why == NULL); /* nothing to write is not a refusal */
}

TEST(timeout_var)
{
    struct ob_settings s = sett(false, NULL, false);

    CHECK_EQ(ob_menu_timeout_vars(10, &s, v, vb, 4, &why), 1);
    CHECK_STR(v[0].name, "ob-timeout");
    CHECK_STR(v[0].value, "10");
    CHECK_MEM(v[0].guid, OB, 16);
    CHECK_EQ(ob_menu_timeout_vars(0, &s, v, vb, 4, &why), 1);
    CHECK(v[0].value == NULL); /* 0 is the absent value: delete */
    why = NULL;
    CHECK_EQ(ob_menu_timeout_vars(31, &s, v, vb, 4, &why), 0);
    CHECK(why && *why);
}

TEST(no_room_for_the_vars_is_a_refusal)
{
    struct ob_entry w = WIN(true);
    struct ob_settings s = sett(false, NULL, false);

    why = NULL;
    CHECK_EQ(ob_menu_action_vars(OBA_MAKE_DEFAULT, &w, &s, v, vb, 0, &why), 0);
    CHECK(why && *why);
}

TEST(targets)
{
    struct ob_entry w = WIN(true), u = USB(true, U_TEXT), f = FW(), o = OPT();
    u32 t = 99;
    u8 esp[16], e[16];

    memset(e, 0, 16);
    CHECK_EQ(ob_menu_start(&w, &t, esp), OBS_FIRMWARE);
    CHECK_EQ(t, OPENBOOT_BOOT_TARGET_INTERNAL);
    CHECK_MEM(esp, e, 16); /* the internal Windows names no ESP: the window's is found at boot */
    guid(e, U_TEXT);
    CHECK_EQ(ob_menu_start(&u, &t, esp), OBS_FIRMWARE);
    CHECK_EQ(t, OPENBOOT_BOOT_TARGET_REMOVABLE);
    CHECK_MEM(esp, e, 16);
    memset(esp, 0xEE, 16);
    CHECK_EQ(ob_menu_start(&f, &t, esp), OBS_FIRMWARE);
    CHECK_EQ(t, OPENBOOT_BOOT_TARGET_MENU);
    memset(e, 0, 16);
    CHECK_MEM(esp, e, 16);
    CHECK_EQ(ob_menu_start(&o, &t, esp), OBS_NONE);
}

/* MINOR 4: a USB entry that cannot name its stick (zero partition GUID) never starts, so "USB: A" cannot boot stick B */
TEST(usb_entry_with_an_unknown_guid_does_not_start)
{
    struct ob_entry u = USB(true, U_TEXT);
    u32 t = 99;
    u8 esp[16];

    memset(u.esp, 0, 16);
    CHECK_EQ(ob_menu_start(&u, &t, esp), OBS_NONE);
    CHECK(!ob_menu_can_default(&u));
}

/* the macOS entry kind starts the one-shot (bootmac_ui_restart), not a firmware launch: what ui_boot_hook switches on */
TEST(macos_kind_starts_the_one_shot)
{
    struct ob_entry m = MAC(true);
    u32 t = 99;
    u8 esp[16];

    CHECK_EQ(ob_menu_start(&m, &t, esp), OBS_MACOS);
    CHECK_EQ(t, 99); /* no record is made for it */
}

TEST(banner_default_not_on_this_disk)
{
    struct ob_entry a[2] = {WIN(true), MAC(true)};
    struct ob_settings s = sett(true, X_TEXT, true);
    char b[80];

    CHECK(ob_menu_banner(a, 2, &s, b, sizeof b) > 0);
    CHECK_STR(b, "Default {11111111...} is not on this disk");
}

TEST(banner_names_the_entry_that_lost_its_medium)
{
    struct ob_entry a[2] = {WIN(true), USB(false, U_TEXT)};
    struct ob_settings s = sett(true, U_TEXT, true);
    char b[80];

    CHECK(ob_menu_banner(a, 2, &s, b, sizeof b) > 0);
    CHECK_STR(b, "Default USB: stick {AAAAAAAA...} is not on this disk");
}

TEST(banner_macos_default_missing)
{
    struct ob_entry a[2] = {WIN(true), MAC(false)};
    struct ob_settings s = sett(true, NULL, true);
    char b[80];

    s.default_macos = true;
    CHECK(ob_menu_banner(a, 2, &s, b, sizeof b) > 0);
    CHECK_STR(b, "Default macOS is not available");
}

TEST(banner_internal_default_missing)
{
    struct ob_entry a[2] = {WIN(false), MAC(true)};
    struct ob_settings s = sett(true, NULL, true);
    char b[80];

    s.default_internal = true;
    CHECK(ob_menu_banner(a, 2, &s, b, sizeof b) > 0);
    CHECK_STR(b, "Default Windows (internal) is not available");
}

TEST(banner_bad_value)
{
    struct ob_entry a[1] = {WIN(true)};
    struct ob_settings s = sett(false, NULL, false);
    char b[80];

    s.state[OBV_DEFAULT] = OBVS_BAD;
    strcpy(s.raw[OBV_DEFAULT], "esp:nonsense");
    CHECK(ob_menu_banner(a, 1, &s, b, sizeof b) > 0);
    CHECK_STR(b, "ob-default: unreadable \"esp:nonsense\"");
}

TEST(banner_empty_when_the_default_is_found_or_none_is_stored)
{
    struct ob_entry a[2] = {WIN(true), MAC(true)};
    struct ob_settings found = sett(true, NULL, true), none = sett(false, NULL, false);
    char b[80] = "x";

    found.default_macos = true;
    CHECK_EQ(ob_menu_banner(a, 2, &found, b, sizeof b), 0);
    found.default_macos = false;
    found.default_internal = true;
    CHECK_EQ(ob_menu_banner(a, 2, &found, b, sizeof b), 0);
    CHECK_STR(b, "");
    CHECK_EQ(ob_menu_banner(a, 2, &none, b, sizeof b), 0);
}

/* ---- the Apple-entry accept page (derive_fx.h: the synthetic owner disk, a slot a correct install wrote for it) ---- */

#define RECOVERY 3 /* gfx_m5: ISC 0, APFS 1, OBLLLOG 2, Recovery 3 */

static void recovery_shrunk(struct cx *c)
{
    base(c);
    st64(E(c, RECOVERY) + 40, 0xA8F5C23 - 0x1000); /* macOS shrank Recovery */
    reread(c, true);
}

static void eval_accept(struct ob_accept *a, struct cx *c, const u8 *nv, u32 nv_len)
{
    ob_menu_accept_eval(a, &c->s, &c->v, &c->g, c->vgid, nv, nv_len);
}

TEST(accept_page_shown_on_apple_mismatch)
{
    static struct cx c;
    static struct ob_accept a;
    char page[512];

    base(&c);
    eval_accept(&a, &c, NULL, 0);
    CHECK_EQ(a.state, OBAC_NONE); /* the disk as installed: nothing to accept */
    CHECK(ob_menu_internal_allowed(&a));
    CHECK_EQ(ob_menu_accept_page(&a, page, sizeof page), 0);

    recovery_shrunk(&c);
    eval_accept(&a, &c, NULL, 0);
    CHECK_EQ(a.state, OBAC_OFFER);
    CHECK_STR(a.why, "apple-entries");
    CHECK_EQ(a.ndiff, 1);
    CHECK(!ob_menu_internal_allowed(&a)); /* INTERNAL is refused until accepted */
    CHECK(ob_menu_accept_page(&a, page, sizeof page) > 0);
    CHECK(strstr(page, "Apple entries changed\n") == page);
    CHECK(strstr(page, "~ Apple entry 2 last LBA 0x") != NULL);
    CHECK(strstr(page, " -> 0x") != NULL);
    CHECK(strstr(page, "read-only until you accept") != NULL);

    /* an added entry and a removed one are lines of their own */
    memset(E(&c, 0), 0, 128);
    put(&c, 6, GFX_LINUX, "77777777-0000-0000-0000-000000000001", 0xA800000, 0xA80FFFF);
    reread(&c, true);
    eval_accept(&a, &c, NULL, 0);
    CHECK_EQ(a.state, OBAC_OFFER);
    CHECK(ob_menu_accept_page(&a, page, sizeof page) > 0);
    CHECK(strstr(page, "- removed, was Apple entry 0\n") != NULL);
    CHECK(strstr(page, "+ added at table index 6\n") != NULL);
}

TEST(accept_writes_value)
{
    static struct cx c;
    static struct ob_accept a;
    struct nvb_var var[1];
    char val[OB_APPLE_ACCEPT_TEXT_LEN + 1];
    u8 raw[APPLE_ACCEPT_LEN], want[APPLE_ACCEPT_LEN];
    const char *why = NULL;

    recovery_shrunk(&c);
    eval_accept(&a, &c, NULL, 0);
    CHECK_EQ(ob_menu_accept_vars(&a, var, val, sizeof val, &why), 1);
    CHECK(why == NULL);
    CHECK(!memcmp(var[0].guid, OB, 16));
    CHECK_STR(var[0].name, "ob-apple-accept");
    CHECK_EQ(strlen(var[0].value), OB_APPLE_ACCEPT_TEXT_LEN);
    CHECK(ob_apple_accept_decode(var[0].value, strlen(var[0].value), raw));
    apple_accept_value(c.s.install_id, a.live_sha, want);
    CHECK_MEM(raw, want, APPLE_ACCEPT_LEN);
    CHECK_MEM(raw, "OBACC1", 6);

    /* a too small buffer writes nothing */
    CHECK_EQ(ob_menu_accept_vars(&a, var, val, OB_APPLE_ACCEPT_TEXT_LEN, &why), 0);
    CHECK(why != NULL);

    /* the stored value accepts exactly this live set of this install */
    eval_accept(&a, &c, raw, sizeof raw);
    CHECK_EQ(a.state, OBAC_ACCEPTED);
    CHECK(ob_menu_internal_allowed(&a));
    CHECK_EQ(ob_menu_accept_page(&a, val, sizeof val), 0);
    CHECK_EQ(ob_menu_accept_vars(&a, var, val, sizeof val, &why), 0); /* nothing on offer to accept again */
    CHECK(why != NULL);

    /* macOS changes another thing: the old digest is not the new set */
    st64(E(&c, 0) + 40, 0x500000);
    reread(&c, true);
    eval_accept(&a, &c, raw, sizeof raw);
    CHECK_EQ(a.state, OBAC_OFFER);

    /* the same digest for another install id does not accept */
    recovery_shrunk(&c);
    c.s.install_id[0] ^= 1;
    eval_accept(&a, &c, raw, sizeof raw);
    CHECK_EQ(a.state, OBAC_OFFER);

    /* the clearing form is a delete of the one name */
    CHECK_EQ(ob_menu_accept_clear_vars(var), 1);
    CHECK_STR(var[0].name, "ob-apple-accept");
    CHECK(var[0].value == NULL);
}

TEST(accept_not_offered_when_geometry_fails)
{
    static struct cx c;
    static struct ob_accept a;
    struct nvb_var var[1];
    char val[OB_APPLE_ACCEPT_TEXT_LEN + 1], page[256];
    const char *why = NULL;

    /* the Apple set differs and so does the binding: another volume group's slot is never offered */
    recovery_shrunk(&c);
    c.vgid[0] ^= 1;
    eval_accept(&a, &c, NULL, 0);
    CHECK_EQ(a.state, OBAC_NOT_OFFERED);
    CHECK_STR(a.why, "slot-vgid");
    CHECK(ob_menu_internal_allowed(&a)); /* a closed window is read-only, as for an empty slot */
    CHECK_EQ(ob_menu_accept_page(&a, page, sizeof page), 0);
    CHECK_EQ(ob_menu_accept_vars(&a, var, val, sizeof val, &why), 0);

    /* the Apple set differs and a foreign entry sits inside the Windows area */
    recovery_shrunk(&c);
    put(&c, 5, GFX_LINUX, "88888888-0000-0000-0000-000000000001", 0x6020100, 0x602A0FF);
    reread(&c, true);
    eval_accept(&a, &c, NULL, 0);
    CHECK_EQ(a.state, OBAC_NOT_OFFERED);
    CHECK_STR(a.why, "type");

    /* a changed disk size, a foreign disk GUID, a refusal that is not about the Apple set at all */
    recovery_shrunk(&c);
    c.g.nsze += 1;
    eval_accept(&a, &c, NULL, 0);
    CHECK_EQ(a.state, OBAC_NOT_OFFERED);
    recovery_shrunk(&c);
    c.s.disk_guid[3] ^= 1;
    eval_accept(&a, &c, NULL, 0);
    CHECK_EQ(a.state, OBAC_NOT_OFFERED);

    /* no slot, no live view */
    ob_menu_accept_eval(&a, NULL, &c.v, &c.g, c.vgid, NULL, 0);
    CHECK_EQ(a.state, OBAC_NOT_OFFERED);
    CHECK_STR(a.why, "slot-empty");
    ob_menu_accept_eval(&a, &c.s, NULL, &c.g, c.vgid, NULL, 0);
    CHECK_EQ(a.state, OBAC_NOT_OFFERED);
}
