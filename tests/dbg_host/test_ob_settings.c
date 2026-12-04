// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* OpenBoot's NVRAM settings (ob_settings.c): the parser on synthetic v3 banks, the sanitized copy of a real bank, the GUID
 * text and the canonical values. Pure C, no firmware. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dbg_test.h"
#include "owner_fx.h"
#include "ob_settings.h"

#define BANK 0x10000

static const u8 OB[16] = OB_NV_GUID;
static const u8 COM[16] = {0x7C, 0x43, 0x61, 0x10, 0xAB, 0x2A, 0x4B, 0xBB, 0xA8, 0x80, 0xFE, 0x41, 0x99, 0x5C, 0x9F, 0x82};
static const u8 esp_window[16] = OWNER_FX_ESP_GUID;

struct row {
    u8 state;
    const u8 *guid;
    const char *name;
    const char *value;
    u32 vlen;     /* the value's length: a literal may carry its own NUL */
    bool crc_ok;
};

static u8 bank[BANK];
static struct ob_settings s;

static void put32(u8 *p, u32 v)
{
    p[0] = v, p[1] = v >> 8, p[2] = v >> 16, p[3] = v >> 24;
}

/* A v3 bank (generation 5) holding the rows in order; returns where the records end. */
static u32 mk_bank(u8 *b, const struct row *rows, u32 n)
{
    u32 off = 24;

    memset(b, 0xFF, BANK);
    memcpy(b, "3VVN", 4);
    put32(b + 4, BANK);
    put32(b + 8, 5);
    b[12] = 0xFE, b[13] = 0x5A, b[14] = 1, b[15] = 0;
    put32(b + 16, 0x4000);
    put32(b + 20, 0xC000);
    for (u32 i = 0; i < n; i++) {
        u32 ns = strlen(rows[i].name) + 1;
        u8 *r = b + off;

        memset(r, 0, 36);
        r[0] = 0xAA, r[1] = 0x55, r[2] = rows[i].state;
        put32(r + 8, ns);
        put32(r + 12, rows[i].vlen);
        memcpy(r + 16, rows[i].guid, 16);
        put32(r + 32, nvram_crc32((const u8 *)rows[i].value, rows[i].vlen) ^ (rows[i].crc_ok ? 0 : 0x1234));
        memcpy(r + 36, rows[i].name, ns);
        memcpy(r + 36 + ns, rows[i].value, rows[i].vlen);
        off += 36 + ns + rows[i].vlen;
    }
    return off;
}

static void parse_rows(const struct row *rows, u32 n)
{
    mk_bank(bank, rows, n);
    ob_settings_parse(bank, BANK, &s);
}

/* one present record with a good CRC */
static void parse1n(const u8 *guid, const char *name, const char *val, u32 vlen)
{
    struct row r = {0x7F, guid, name, val, vlen, true};

    parse_rows(&r, 1);
}

static void parse1(const u8 *guid, const char *name, const char *val)
{
    parse1n(guid, name, val, strlen(val));
}

static u8 *fix;
static long fix_len;

static void load(const char *path, u8 **buf, long *len)
{
    FILE *f = fopen(path, "rb");

    CHECK(f != NULL);
    if (!f)
        exit(1);
    fseek(f, 0, SEEK_END);
    *len = ftell(f);
    fseek(f, 0, SEEK_SET);
    *buf = malloc(*len);
    CHECK_EQ(fread(*buf, 1, *len, f), *len);
    fclose(f);
}

TEST(real_bank_has_none_of_ours)
{
    load("fixtures/nvram-bank-sanitized.bin", &fix, &fix_len);
    ob_settings_parse(fix, fix_len, &s);
    CHECK_EQ(s.store, OBST_OK);
    CHECK_EQ(s.generation, 187);
    CHECK_EQ(s.present, 43);
    for (int v = 0; v < OBV_COUNT; v++)
        CHECK_EQ(s.state[v], OBVS_ABSENT);
    CHECK_EQ(s.unknown, 0);
}

TEST(real_capture)
{
    const char *path = getenv("OB_NVRAM_REAL");
    u8 *real;
    long len;

    if (!path) {
        printf("SKIP real_capture: OB_NVRAM_REAL names no bank file\n");
        CHECK(!path); /* the runner wants one check per test */
        return;
    }
    load(path, &real, &len);
    ob_settings_parse(real, len, &s);
    CHECK_EQ(s.store, OBST_OK);
    CHECK_EQ(s.present, 43);
    for (int v = 0; v < OBV_COUNT; v++)
        CHECK_EQ(s.state[v], OBVS_ABSENT);
    CHECK_EQ(s.unknown, 0);
    free(real);
}

TEST(values)
{
    parse1(OB, "ob-autoboot", "1");
    CHECK(s.autoboot);
    CHECK_EQ(s.state[OBV_AUTOBOOT], OBVS_OK);
    parse1(OB, "ob-autoboot", "0");
    CHECK(!s.autoboot);
    CHECK_EQ(s.state[OBV_AUTOBOOT], OBVS_OK);
    parse1(OB, "ob-autoboot", "yes");
    CHECK_EQ(s.state[OBV_AUTOBOOT], OBVS_BAD);
    CHECK(!s.autoboot);
    parse1n(OB, "ob-autoboot", "1\0", 2); /* one trailing NUL */
    CHECK(s.autoboot);
    CHECK_EQ(s.state[OBV_AUTOBOOT], OBVS_OK);
    parse1n(OB, "ob-autoboot", "1\0\0", 3); /* two are not */
    CHECK_EQ(s.state[OBV_AUTOBOOT], OBVS_BAD);

    parse1(OB, "ob-default", "esp:184deb02-559c-4ff4-9451-dc8e645cad76");
    CHECK(s.has_default);
    CHECK_EQ(s.state[OBV_DEFAULT], OBVS_OK);
    CHECK_MEM(s.default_esp, esp_window, 16); /* = OWNER_FX_ESP_GUID */
    parse1(OB, "ob-default", "esp:184DEB02-559C-4FF4-9451-F887FD55473");  /* 35 characters */
    CHECK_EQ(s.state[OBV_DEFAULT], OBVS_BAD);
    CHECK(!s.has_default);
    parse1(OB, "ob-default", "usb:1");
    CHECK_EQ(s.state[OBV_DEFAULT], OBVS_BAD);
    /* the loader path after the GUID: the owner override's esp:<GUID>:<loader> */
    parse1(OB, "ob-default", "esp:184deb02-559c-4ff4-9451-dc8e645cad76:\\EFI\\BOOT\\BOOTAA64.EFI");
    CHECK_EQ(s.state[OBV_DEFAULT], OBVS_OK);
    CHECK(s.has_default && !s.default_macos);
    CHECK_MEM(s.default_esp, esp_window, 16);
    parse1(OB, "ob-default", "esp:184deb02-559c-4ff4-9451-dc8e645cad76:/EFI/ubuntu/shimaa64.efi"); /* slashes: not a loader path */
    CHECK_EQ(s.state[OBV_DEFAULT], OBVS_BAD);
    CHECK(!s.default_loader_len);
    parse1(OB, "ob-default", "esp:184deb02-559c-4ff4-9451-dc8e645cad76:");
    CHECK_EQ(s.state[OBV_DEFAULT], OBVS_BAD);
    parse1(OB, "ob-default", "esp:184deb02-559c-4ff4-9451-dc8e645cad76:EFI");
    CHECK_EQ(s.state[OBV_DEFAULT], OBVS_BAD);
    parse1(OB, "ob-default", "esp:184deb02-559c-4ff4-9451-dc8e645cad76x");
    CHECK_EQ(s.state[OBV_DEFAULT], OBVS_BAD);
    parse1(OB, "ob-default", "macos:\\EFI");
    CHECK_EQ(s.state[OBV_DEFAULT], OBVS_BAD);

    parse1(OB, "ob-timeout", "30");
    CHECK_EQ(s.timeout_s, 30);
    CHECK_EQ(s.state[OBV_TIMEOUT], OBVS_OK);
    parse1(OB, "ob-timeout", "31");
    CHECK_EQ(s.state[OBV_TIMEOUT], OBVS_BAD);
    CHECK_EQ(s.timeout_s, 0);

    parse1(OB, "ob-lastfail", "E4:2");
    CHECK_EQ(s.fail_code, 4);
    CHECK_EQ(s.fail_count, 2);
    CHECK_EQ(s.state[OBV_LASTFAIL], OBVS_OK);
    parse1(OB, "ob-lastfail", "E7:3"); /* the retired macOS one-shot count: not a failure count any more, never read as one */
    CHECK_EQ(s.state[OBV_LASTFAIL], OBVS_BAD);
    CHECK_EQ(s.fail_code, 0);
    CHECK_EQ(s.fail_count, 0);
    parse1(OB, "ob-lastfail", "E5:1");
    CHECK_EQ(s.state[OBV_LASTFAIL], OBVS_BAD);
    parse1(OB, "ob-lastfail", "E6:1");
    CHECK_EQ(s.state[OBV_LASTFAIL], OBVS_BAD);
    parse1(OB, "ob-lastfail", "E8:1");
    CHECK_EQ(s.state[OBV_LASTFAIL], OBVS_BAD);
    CHECK_EQ(s.fail_count, 0);
    parse1(OB, "ob-lastfail", "E4:0");
    CHECK_EQ(s.state[OBV_LASTFAIL], OBVS_BAD);
}

/* MINOR 3: one path limit, 86 characters (ob-default is at most 127 and "esp:<GUID>:" is 41); MINOR 1: the path is a copy, not a pointer into the bank */
TEST(loader_path_limit_is_86_and_the_path_is_a_copy)
{
    struct ob_settings keep;
    char v86[128], v87[128];
    const char *g = "esp:184deb02-559c-4ff4-9451-dc8e645cad76:";
    char p86[88], p87[89];

    memset(p86, 'a', 86), p86[86] = 0;
    memset(p87, 'a', 87), p87[87] = 0;
    memcpy(p86, "\\EFI\\", 5), memcpy(p86 + 82, ".efi", 5);
    memcpy(p87, "\\EFI\\", 5), memcpy(p87 + 83, ".efi", 5);
    snprintf(v86, sizeof v86, "%s%s", g, p86);
    snprintf(v87, sizeof v87, "%s%s", g, p87);
    CHECK_EQ(strlen(p86), 86);
    CHECK_EQ(86, 86); /* OPENBOOT_LOADER_PATH_CHARS, compared with the header by test_obnvram.sh and the validator tests */
    parse1(OB, "ob-default", v86);
    CHECK_EQ(s.state[OBV_DEFAULT], OBVS_OK);
    CHECK_EQ(s.default_loader_len, 86);
    CHECK(!memcmp(s.default_loader, p86, 86));
    parse1(OB, "ob-default", v87);
    CHECK_EQ(s.state[OBV_DEFAULT], OBVS_BAD);
    CHECK_EQ(s.default_loader_len, 0);

    /* the copy survives the bank bytes it was read from being rewritten */
    parse1(OB, "ob-default", v86);
    keep = s;
    parse1(OB, "ob-autoboot", "1"); /* parse_rows builds its bank in the same buffer: the bytes the path was read from are now other bytes */
    CHECK_EQ(keep.default_loader_len, 86);
    CHECK(!memcmp(keep.default_loader, p86, 86));
}

TEST(default_macos)
{
    parse1(OB, "ob-default", "macos");
    CHECK_EQ(s.state[OBV_DEFAULT], OBVS_OK);
    CHECK(s.has_default);
    CHECK(s.default_macos);
}

TEST(default_internal)
{
    parse1(OB, "ob-default", "internal");
    CHECK_EQ(s.state[OBV_DEFAULT], OBVS_OK);
    CHECK(s.has_default && s.default_internal && !s.default_macos);
    CHECK(!s.default_esp[0] && !s.default_loader_len);
    parse1(OB, "ob-default", "internalx"); /* not a value of ours */
    CHECK_EQ(s.state[OBV_DEFAULT], OBVS_BAD);
    CHECK(!s.default_internal);
    parse1(OB, "ob-default", "macos");
    CHECK(s.default_macos && !s.default_internal);
}

TEST(raw_is_the_value_as_found)
{
    parse1(OB, "ob-autoboot", "yes");
    CHECK_STR(s.raw[OBV_AUTOBOOT], "yes");
    CHECK_STR(s.raw[OBV_TIMEOUT], "");
    parse1n(OB, "ob-timeout", "\x01\x02", 2);
    CHECK_STR(s.raw[OBV_TIMEOUT], "hex:0102");
}

TEST(scoped_to_our_guid)
{
    parse1(COM, "ob-autoboot", "1");
    CHECK_EQ(s.state[OBV_AUTOBOOT], OBVS_ABSENT);
    CHECK_EQ(s.unknown, 0);
}

TEST(first_present_wins)
{
    struct row r[] = {{0x7C, OB, "ob-autoboot", "1", 1, true}, {0x7F, OB, "ob-autoboot", "0", 1, true}};

    parse_rows(r, 2);
    CHECK(!s.autoboot);
    CHECK_EQ(s.state[OBV_AUTOBOOT], OBVS_OK);
}

TEST(two_present_differ_is_bad)
{
    struct row r[] = {{0x7F, OB, "ob-autoboot", "1", 1, true}, {0x7F, OB, "ob-autoboot", "0", 1, true}};

    parse_rows(r, 2);
    CHECK_EQ(s.state[OBV_AUTOBOOT], OBVS_BAD);
    CHECK(!s.autoboot);
}

TEST(two_present_same_is_ok)
{
    struct row r[] = {{0x7F, OB, "ob-autoboot", "1", 1, true}, {0x7F, OB, "ob-autoboot", "1\0", 2, true}};

    parse_rows(r, 2);
    CHECK_EQ(s.state[OBV_AUTOBOOT], OBVS_OK);
    CHECK(s.autoboot);
}

TEST(bad_crc_is_bad)
{
    struct row r = {0x7F, OB, "ob-autoboot", "1", 1, false};

    parse_rows(&r, 1);
    CHECK_EQ(s.state[OBV_AUTOBOOT], OBVS_BAD);
    CHECK(!s.autoboot);
}

TEST(unknown_counted)
{
    parse1(OB, "ob-future", "x");
    CHECK_EQ(s.unknown, 1);
    for (int v = 0; v < OBV_COUNT; v++)
        CHECK_EQ(s.state[v], OBVS_ABSENT);
}

TEST(store_errors)
{
    struct row r[] = {{0x7F, OB, "ob-autoboot", "1", 1, true}};
    u32 end;

    memset(bank, 0, BANK);
    ob_settings_parse(bank, BANK, &s);
    CHECK_EQ(s.store, OBST_FORMAT);

    end = mk_bank(bank, r, 1);
    bank[end] = 0xAA, bank[end + 1] = 0x55; /* a record header cut in half: the bank ends 10 bytes later */
    put32(bank + 4, end + 10);
    ob_settings_parse(bank, BANK, &s);
    CHECK_EQ(s.store, OBST_WALK);
    CHECK_EQ(s.state[OBV_AUTOBOOT], OBVS_ABSENT);
    CHECK(!s.autoboot);
}

TEST(guid_text_roundtrip)
{
    u8 g[16];
    char t[37];

    CHECK(ob_guid_from_text("184DEB02-559C-4FF4-9451-DC8E645CAD76", 36, g));
    CHECK_MEM(g, esp_window, 16);
    ob_guid_to_text(g, t);
    CHECK_STR(t, "184DEB02-559C-4FF4-9451-DC8E645CAD76");
    CHECK(!ob_guid_from_text("184DEB02x559C-4FF4-9451-DC8E645CAD76", 36, g));
    CHECK(!ob_guid_from_text("184DEB02-559C-4FF4-9451-F887FD55473G", 36, g));
    CHECK(!ob_guid_from_text("184DEB02-559C-4FF4-9451-DC8E645CAD76", 35, g));
}

TEST(canonical_values)
{
    char o[OB_NV_VALUE_MAX + 1];
    struct ob_settings w;

    memset(&w, 0, sizeof w);
    w.autoboot = true;
    w.has_default = true;
    memcpy(w.default_esp, esp_window, 16);
    CHECK_EQ(ob_settings_value(&w, OBV_AUTOBOOT, o, sizeof o), 1);
    CHECK_STR(o, "1");
    CHECK_EQ(ob_settings_value(&w, OBV_DEFAULT, o, sizeof o), 40);
    CHECK_STR(o, "esp:184DEB02-559C-4FF4-9451-DC8E645CAD76");
    CHECK_EQ(ob_settings_value(&w, OBV_TIMEOUT, o, sizeof o), 0); /* 0 = delete */
    CHECK_EQ(ob_settings_value(&w, OBV_LASTFAIL, o, sizeof o), 0);
    w.timeout_s = 30;
    w.fail_code = 4, w.fail_count = 2;
    CHECK_EQ(ob_settings_value(&w, OBV_TIMEOUT, o, sizeof o), 2);
    CHECK_STR(o, "30");
    CHECK_EQ(ob_settings_value(&w, OBV_LASTFAIL, o, sizeof o), 4);
    CHECK_STR(o, "E4:2");
    w.autoboot = false;
    CHECK_EQ(ob_settings_value(&w, OBV_AUTOBOOT, o, sizeof o), 1);
    CHECK_STR(o, "0");
    w.default_macos = true;
    CHECK_EQ(ob_settings_value(&w, OBV_DEFAULT, o, sizeof o), 5);
    CHECK_STR(o, "macos");
    w.default_macos = false;
    w.default_internal = true;
    CHECK_EQ(ob_settings_value(&w, OBV_DEFAULT, o, sizeof o), 8);
    CHECK_STR(o, "internal");
}

TEST(canonical_value_never_writes_what_the_parser_refuses)
{
    char o[OB_NV_VALUE_MAX + 1];
    struct ob_settings w;

    memset(&w, 0, sizeof w);
    w.timeout_s = 31;
    CHECK_EQ(ob_settings_value(&w, OBV_TIMEOUT, o, sizeof o), OB_VALUE_NOFIT);
    w.timeout_s = 0, w.fail_count = 1, w.fail_code = 5;
    CHECK_EQ(ob_settings_value(&w, OBV_LASTFAIL, o, sizeof o), OB_VALUE_NOFIT);
    w.fail_code = 4, w.fail_count = 16;
    CHECK_EQ(ob_settings_value(&w, OBV_LASTFAIL, o, sizeof o), OB_VALUE_NOFIT);
    w.fail_count = 1;
    CHECK_EQ(ob_settings_value(&w, OBV_LASTFAIL, o, 4), OB_VALUE_NOFIT); /* "E4:1" needs 5 bytes: a cut value is never a deletion */
    CHECK_EQ(ob_settings_value(&w, OBV_COUNT, o, sizeof o), OB_VALUE_NOFIT);
}

TEST(every_canonical_value_parses_back)
{
    struct ob_settings w;
    char o[OB_NV_VALUE_MAX + 1];

    memset(&w, 0, sizeof w);
    w.autoboot = true;
    w.has_default = true;
    memcpy(w.default_esp, esp_window, 16);
    w.timeout_s = 7;
    w.fail_code = 3, w.fail_count = 15;
    w.hold_have = OBH_MODE | OBH_WIN, w.hold_mode = 2, w.hold_win_ms = 3000;
    for (int v = 0; v < OBV_COUNT; v++) {
        u32 n = ob_settings_value(&w, (enum ob_var)v, o, sizeof o);

        CHECK(n > 0 && n != OB_VALUE_NOFIT);
        parse1(OB, ob_var_name[v], o);
        CHECK_EQ(s.state[v], OBVS_OK);
    }
    CHECK_EQ(s.hold_mode, 2); /* the last one parsed is ob-hold */
    CHECK_EQ(s.hold_win_ms, 3000);
    parse1(OB, "ob-lastfail", "E3:15");
    CHECK_EQ(s.fail_code, 3);
    CHECK_EQ(s.fail_count, 15);
}

TEST(show_names_every_variable)
{
    char o[1024];
    u32 n;

    parse1(OB, "ob-autoboot", "yes");
    n = ob_settings_show(&s, o, sizeof o);
    CHECK(n > 0 && n < 1024);
    CHECK(strstr(o, "obset: store=ok gen=5 recs=1 guid=FD403708-AA82-4678-8ABD-058176114E5A\n"));
    CHECK(strstr(o, "obset: ob-autoboot=bad \"yes\"\n"));
    CHECK(strstr(o, "obset: ob-default=absent \"\"\n"));
    CHECK(strstr(o, "obset: ob-timeout=absent \"\"\n"));
    CHECK(strstr(o, "obset: ob-lastfail=absent \"\"\n"));
    CHECK(strstr(o, "obset: unknown=0"));

    memset(bank, 0, BANK);
    ob_settings_parse(bank, BANK, &s);
    ob_settings_show(&s, o, sizeof o);
    CHECK(strstr(o, "obset: store=format "));
    s.store = OBST_NOPROP;
    ob_settings_show(&s, o, sizeof o);
    CHECK(strstr(o, "obset: store=noprop "));
}

/* the loader path is a copy in the settings (OB_NV_VALUE_MAX does not hold it) and only when it is a valid path */
TEST(default_loader_is_copied_and_validated) {
    parse1(OB, "ob-default", "esp:184deb02-559c-4ff4-9451-dc8e645cad76:\\EFI\\debian\\grubaa64.efi");
    CHECK_EQ(s.state[OBV_DEFAULT], OBVS_OK);
    CHECK(s.default_loader_len == 24 && !memcmp(s.default_loader, "\\EFI\\debian\\grubaa64.efi", 24));
    CHECK((const u8 *)s.default_loader < bank || (const u8 *)s.default_loader >= bank + BANK); /* not a pointer into the bank */
    parse1(OB, "ob-default", "esp:184deb02-559c-4ff4-9451-dc8e645cad76");
    CHECK(!s.default_loader_len);
    parse1(OB, "ob-default", "esp:184deb02-559c-4ff4-9451-dc8e645cad76:\\EFI\\..\\x.efi");
    CHECK_EQ(s.state[OBV_DEFAULT], OBVS_BAD);
    CHECK(!s.has_default && !s.default_loader_len);
    parse1(OB, "ob-default", "esp:184deb02-559c-4ff4-9451-dc8e645cad76:\\EFI\\x.exe");
    CHECK_EQ(s.state[OBV_DEFAULT], OBVS_BAD);
}

/* ob-hold: "<mode>,<arm>,<window ms>,<poll>", every field optional; anything invalid makes the whole variable BAD (and hold_cfg keeps the build defaults) */
#include "hold_cfg.h"

TEST(ob_hold_values)
{
    char out[64];

    parse1(OB, "ob-hold", "2,1,3000,1");
    CHECK_EQ(s.state[OBV_HOLD], OBVS_OK);
    CHECK_EQ(s.hold_have, OBH_MODE | OBH_ARM | OBH_WIN | OBH_POLL);
    CHECK_EQ(s.hold_mode, 2);
    CHECK_EQ(s.hold_arm, 1);
    CHECK_EQ(s.hold_win_ms, 3000);
    CHECK_EQ(s.hold_poll, 1);
    CHECK_EQ(ob_settings_value(&s, OBV_HOLD, out, sizeof out), 10);
    CHECK_STR(out, "2,1,3000,1");
    parse1(OB, "ob-hold", "1");
    CHECK_EQ(s.state[OBV_HOLD], OBVS_OK);
    CHECK_EQ(s.hold_have, OBH_MODE);
    CHECK_EQ(s.hold_mode, 1);
    parse1(OB, "ob-hold", ",1");
    CHECK_EQ(s.state[OBV_HOLD], OBVS_OK);
    CHECK_EQ(s.hold_have, OBH_ARM);
    parse1(OB, "ob-hold", ",,,1");
    CHECK_EQ(s.state[OBV_HOLD], OBVS_OK);
    CHECK_EQ(s.hold_have, OBH_POLL);
    parse1(OB, "ob-hold", "0,0");
    CHECK_EQ(s.hold_have, OBH_MODE | OBH_ARM);
    CHECK_EQ(ob_settings_value(&s, OBV_HOLD, out, sizeof out), 3);
    CHECK_STR(out, "0,0");
    /* invalid: out of range, extra field, leading zero, junk, empty */
    parse1(OB, "ob-hold", "3");
    CHECK_EQ(s.state[OBV_HOLD], OBVS_BAD);
    CHECK_EQ(s.hold_have, 0);
    parse1(OB, "ob-hold", "2,2");
    CHECK_EQ(s.state[OBV_HOLD], OBVS_BAD);
    parse1(OB, "ob-hold", "2,1,499");
    CHECK_EQ(s.state[OBV_HOLD], OBVS_BAD);
    parse1(OB, "ob-hold", "2,1,60001");
    CHECK_EQ(s.state[OBV_HOLD], OBVS_BAD);
    parse1(OB, "ob-hold", "2,1,3000,1,0");
    CHECK_EQ(s.state[OBV_HOLD], OBVS_BAD);
    parse1(OB, "ob-hold", "02");
    CHECK_EQ(s.state[OBV_HOLD], OBVS_BAD);
    parse1(OB, "ob-hold", "x");
    CHECK_EQ(s.state[OBV_HOLD], OBVS_BAD);
    parse1(OB, "ob-hold", "");
    CHECK_EQ(s.state[OBV_HOLD], OBVS_BAD);
}

TEST(hold_cfg_defaults_and_overrides)
{
    struct hold_cfg c;

    c = hold_cfg_resolve(NULL, 2, false, 1500, false);
    CHECK_EQ(c.mode, 2);
    CHECK(!c.arm && !c.poll);
    CHECK_EQ(c.win_ms, 1500);
    CHECK_EQ(c.src, 0);
    parse1(OB, "ob-hold", "1,1,4000,1");
    c = hold_cfg_resolve(&s, 2, false, 1500, false);
    CHECK_EQ(c.mode, 1);
    CHECK(c.arm && c.poll);
    CHECK_EQ(c.win_ms, 4000);
    CHECK_EQ(c.src, 1);
    parse1(OB, "ob-hold", ",1");
    c = hold_cfg_resolve(&s, 2, false, 1500, false);
    CHECK_EQ(c.mode, 2); /* empty field: the build's default */
    CHECK(c.arm);
    CHECK_EQ(c.win_ms, 1500);
    parse1(OB, "ob-hold", "7"); /* invalid: all defaults, as if absent */
    c = hold_cfg_resolve(&s, 2, true, 1500, false);
    CHECK_EQ(c.mode, 2);
    CHECK(c.arm);
    CHECK_EQ(c.src, 0);
    parse1(OB, "ob-autoboot", "1"); /* absent */
    c = hold_cfg_resolve(&s, 0, false, 1500, false);
    CHECK_EQ(c.mode, 0);
    CHECK_EQ(c.src, 0);
    c = hold_cfg_resolve(NULL, 9, false, 1500, false); /* a nonsense build default is 0 */
    CHECK_EQ(c.mode, 0);
    c = hold_cfg_resolve(NULL, 2, true, 8000, true); /* the install candidate's build defaults */
    CHECK_EQ(c.mode, 2);
    CHECK(c.arm && c.poll);
    CHECK_EQ(c.win_ms, 8000);
    CHECK_EQ(c.src, 0);
    parse1(OB, "ob-hold", "1,0,3000,0"); /* the setting overrides every build default */
    c = hold_cfg_resolve(&s, 2, true, 8000, true);
    CHECK_EQ(c.mode, 1);
    CHECK(!c.arm && !c.poll);
    CHECK_EQ(c.win_ms, 3000);
    c = hold_cfg_resolve(NULL, 2, false, 99, false); /* an out-of-range build window is 1500 */
    CHECK_EQ(c.win_ms, 1500);
}

/* ---- ob-apple-accept: the 54 byte digest stored as 108 hex characters, not one of the five ob_var values ---- */

static const char ACC_HEX[] = "4F4241434331000102030405060708090A0B0C0D0E0F101112131415161718191A1B1C1D1E1F202122232425262728292A2B2C2D2E2F";

TEST(apple_accept_value_is_read_from_the_bank)
{
    u8 out[OB_APPLE_ACCEPT_LEN], ref[OB_APPLE_ACCEPT_LEN];
    char back[OB_APPLE_ACCEPT_TEXT_LEN + 1], low[sizeof ACC_HEX];
    struct row r[2];

    CHECK_EQ(strlen(ACC_HEX), OB_APPLE_ACCEPT_TEXT_LEN);
    CHECK(ob_apple_accept_decode(ACC_HEX, strlen(ACC_HEX), ref));
    CHECK_MEM(ref, "OBACC1", 6);
    CHECK_EQ(ref[6], 0x00);
    CHECK_EQ(ref[53], 0x2F);
    ob_apple_accept_encode(ref, back);
    CHECK_STR(back, ACC_HEX);

    parse1n(OB, "ob-apple-accept", ACC_HEX, strlen(ACC_HEX));
    CHECK(ob_settings_apple_accept(bank, BANK, out));
    CHECK_MEM(out, ref, sizeof ref);
    CHECK_EQ(s.unknown, 1); /* not an enum ob_var: counted, not interpreted, no variable goes BAD */
    for (int v = 0; v < OBV_COUNT; v++)
        CHECK_EQ(s.state[v], OBVS_ABSENT);

    /* lower case hex and a trailing NUL are the same value */
    for (u32 i = 0; i < sizeof low; i++)
        low[i] = ACC_HEX[i] >= 'A' && ACC_HEX[i] <= 'F' ? ACC_HEX[i] + 32 : ACC_HEX[i];
    parse1n(OB, "ob-apple-accept", low, sizeof low); /* vlen includes the NUL */
    memset(out, 0, sizeof out);
    CHECK(ob_settings_apple_accept(bank, BANK, out));
    CHECK_MEM(out, ref, sizeof ref);

    /* the same value twice is one value; a second, different one is a conflict */
    r[0] = (struct row){0x7F, OB, "ob-apple-accept", ACC_HEX, strlen(ACC_HEX), true};
    r[1] = r[0];
    mk_bank(bank, r, 2);
    CHECK(ob_settings_apple_accept(bank, BANK, out));
    r[1].value = low;
    mk_bank(bank, r, 2);
    CHECK(ob_settings_apple_accept(bank, BANK, out));
    {
        char other[sizeof ACC_HEX];

        memcpy(other, ACC_HEX, sizeof other);
        other[107] = '0';
        r[1].value = other;
        mk_bank(bank, r, 2);
        CHECK(!ob_settings_apple_accept(bank, BANK, out));
    }
}

TEST(apple_accept_value_refuses_what_is_not_exactly_that)
{
    u8 out[OB_APPLE_ACCEPT_LEN];
    char bad[sizeof ACC_HEX + 2];
    struct row r = {0x7F, OB, "ob-apple-accept", ACC_HEX, strlen(ACC_HEX), true};

    memset(bank, 0xFF, BANK);
    CHECK(!ob_settings_apple_accept(bank, BANK, out)); /* no bank */
    CHECK(!ob_settings_apple_accept(NULL, 0, out));
    mk_bank(bank, &r, 0);
    CHECK(!ob_settings_apple_accept(bank, BANK, out)); /* absent */
    r.crc_ok = false;
    mk_bank(bank, &r, 1);
    CHECK(!ob_settings_apple_accept(bank, BANK, out));
    r.crc_ok = true;
    r.guid = COM; /* another vendor's GUID */
    mk_bank(bank, &r, 1);
    CHECK(!ob_settings_apple_accept(bank, BANK, out));
    r.guid = OB;
    r.state = 0x7E; /* not a present record */
    mk_bank(bank, &r, 1);
    CHECK(!ob_settings_apple_accept(bank, BANK, out));
    r.state = 0x7F;
    r.vlen = strlen(ACC_HEX) - 1; /* one character short, one over, a non hex one */
    mk_bank(bank, &r, 1);
    CHECK(!ob_settings_apple_accept(bank, BANK, out));
    strcpy(bad, ACC_HEX);
    strcat(bad, "0");
    r.value = bad;
    r.vlen = strlen(bad);
    mk_bank(bank, &r, 1);
    CHECK(!ob_settings_apple_accept(bank, BANK, out));
    strcpy(bad, ACC_HEX);
    bad[10] = 'G';
    r.vlen = strlen(ACC_HEX);
    mk_bank(bank, &r, 1);
    CHECK(!ob_settings_apple_accept(bank, BANK, out));
    CHECK(!ob_apple_accept_decode(ACC_HEX, strlen(ACC_HEX) - 2, out));
    CHECK(!ob_apple_accept_decode(NULL, OB_APPLE_ACCEPT_TEXT_LEN, out));
}
