/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * OpenBoot's own settings in the Mac's NVRAM (design Amendment 1, Am1.2): variables of GUID FD403708-AA82-4678-8ABD-058176114E5A named
 * ob-*. This is the pure side: the parser of a v3 bank, the GUID text, the canonical values, the monitor text. The bank comes from
 * ob_settings_adt.c (the copy iBoot puts in /chosen nvram-proxy-data), so reading touches no flash.
 */

#ifndef OB_SETTINGS_H
#define OB_SETTINGS_H

#include "nvram_parse.h"
#include "types.h"

#define OB_NV_GUID      {0xfd, 0x40, 0x37, 0x08, 0xaa, 0x82, 0x46, 0x78, 0x8a, 0xbd, 0x05, 0x81, 0x76, 0x11, 0x4e, 0x5a}
#define OB_NV_GUID_TEXT "FD403708-AA82-4678-8ABD-058176114E5A"
#define OB_NV_VALUE_MAX 48

/* ob-apple-accept (installer plan, 3.2): the Apple-entry accept digest, apple_accept_value() = "OBACC1" || install_id || live_sha, 54 bytes. NVRAM values
 * are printable text, so it is stored as upper case hex (108 characters). It is longer than OB_NV_VALUE_MAX and is not one of enum ob_var: it is read from the
 * bank with ob_settings_apple_accept and written by the menu (ob_menu_accept_vars) and by macOS root (obnvram), and no other code writes it. */
#define OB_APPLE_ACCEPT_NAME     "ob-apple-accept"
#define OB_APPLE_ACCEPT_LEN      54u
#define OB_APPLE_ACCEPT_TEXT_LEN (2u * OB_APPLE_ACCEPT_LEN)

enum ob_var { OBV_AUTOBOOT, OBV_DEFAULT, OBV_TIMEOUT, OBV_LASTFAIL, OBV_HOLD, OBV_COUNT };
enum ob_var_state { OBVS_ABSENT, OBVS_OK, OBVS_BAD };
/* NOPROP: no ADT property; FORMAT: not v3; WALK: a record did not parse */
enum ob_store { OBST_OK, OBST_NOPROP, OBST_FORMAT, OBST_WALK };

struct ob_settings {
    u8 store;                                 /* enum ob_store; anything but OK leaves every variable ABSENT */
    u8 state[OBV_COUNT];                      /* enum ob_var_state */
    char raw[OBV_COUNT][OB_NV_VALUE_MAX + 1]; /* the value as found (nvram_value_text form), for menu lines and `obset` */
    u8 unknown;                               /* ob- records of our GUID with other names (counted, not interpreted) */
    u32 generation;                           /* the bank header's generation (0 when the header did not parse) */
    u32 present;                              /* present records walked, of every GUID */
    bool autoboot;
    bool has_default;                         /* ob-default holds a usable value: esp:<GUID>, internal or macos */
    bool default_internal;                    /* the default is the internal Windows entry, whose ESP is not stored: the firmware finds it in the slot-derived window at boot; default_esp is then zero */
    bool default_macos;                       /* the default is the macOS entry (owner override 2026-11-11); default_esp is then zero */
    u8 default_esp[16];                       /* GPT on-disk byte order */
    u8 default_loader[87];                    /* ob-default's ":<path>", a COPY (the bank buffer is rewritten by the next commit; OB_NV_VALUE_MAX does not hold it); valid
                                               * (OpenBootLoaderPath.h, at most OPENBOOT_LOADER_PATH_CHARS = 86 characters), not NUL terminated */
    u8 default_loader_len;                    /* 0: no path */
    u8 timeout_s;                             /* 0..30 */
    u8 fail_code, fail_count;                 /* 2..4, 1..15; 0, 0 when absent */
    /* ob-hold: "<mode>,<arm>,<window ms>,<poll>", every field optional (empty = the build's default): the debug hold's run-time switches (hold_cfg.h). hold_have is the mask of the
     * fields present (OBH_*); an invalid value makes the variable BAD and every field absent. */
    u8 hold_have, hold_mode, hold_arm, hold_poll;
    u32 hold_win_ms;
};

#define OBH_MODE 1u
#define OBH_ARM  2u
#define OBH_WIN  4u
#define OBH_POLL 8u

extern const char *const ob_var_name[OBV_COUNT]; /* "ob-autoboot", "ob-default", "ob-timeout", "ob-lastfail", "ob-hold" */

/* Parses the bank (len bytes of a v3 image). Only present (0x7F) records of OB_NV_GUID count; the first of a name in file order
 * wins, a second present record of the name with another value, a bad CRC or a value outside Am1.2's table make the variable BAD
 * (and its typed fields 0). A store error leaves every variable ABSENT. */
void ob_settings_parse(const u8 *bank, u32 len, struct ob_settings *out);

/* The stored accept value of the bank: true with the 54 bytes in out for a present record of our GUID named ob-apple-accept with a good CRC and exactly
 * OB_APPLE_ACCEPT_TEXT_LEN hex characters (either case); the first record of the name wins and a second present record with another value makes it false.
 * False for an absent, malformed or conflicting value (the digest then matches nothing). */
bool ob_settings_apple_accept(const u8 *bank, u32 len, u8 out[OB_APPLE_ACCEPT_LEN]);
/* hex text to the 54 bytes (false unless exactly OB_APPLE_ACCEPT_TEXT_LEN hex characters) and back (upper case, NUL terminated) */
bool ob_apple_accept_decode(const char *text, u32 len, u8 out[OB_APPLE_ACCEPT_LEN]);
void ob_apple_accept_encode(const u8 val[OB_APPLE_ACCEPT_LEN], char out[OB_APPLE_ACCEPT_TEXT_LEN + 1]);

/* 36 characters, hex in either case, to GPT on-disk bytes (the first three groups little endian) */
bool ob_guid_from_text(const char *t, u32 len, u8 out[16]);
void ob_guid_to_text(const u8 g[16], char out[37]); /* upper case, NUL terminated */

#define OB_VALUE_NOFIT 0xFFFFFFFFu
/* The canonical value of variable v for s (what the writer stores and the helper compares), NUL terminated in out, its length
 * returned. 0 = s holds no value: delete. OB_VALUE_NOFIT = refused (out too small, or a field outside Am1.2's table): never
 * a deletion, so a cut or out-of-range value cannot erase a variable. */
u32 ob_settings_value(const struct ob_settings *s, enum ob_var v, char *out, u32 cap);

/* The `monitor obset` reply: one line for the store, one per variable, then the unknown count. Returns its length (NUL terminated). */
u32 ob_settings_show(const struct ob_settings *s, char *out, u32 cap);

/* ob_settings_adt.c (device): parses /chosen nvram-proxy-data once, in place (no copy); later calls return the same */
const struct ob_settings *ob_settings_boot(void);
/* the stored ob-apple-accept of that same bank (ob_settings_apple_accept), read once; false when absent or not exactly the value */
bool ob_settings_boot_apple_accept(u8 out[OB_APPLE_ACCEPT_LEN]);

#endif
