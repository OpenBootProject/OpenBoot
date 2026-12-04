/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "ob_settings.h"
#include <OpenBootLoaderPath.h>
#include "string.h"

const char *const ob_var_name[OBV_COUNT] = {"ob-autoboot", "ob-default", "ob-timeout", "ob-lastfail", "ob-hold"};

static const u8 ob_guid[16] = OB_NV_GUID;

/* d[0..n) is exactly the string s */
static bool is(const u8 *d, u32 n, const char *s)
{
    u32 i = 0;

    while (i < n && s[i] && d[i] == (u8)s[i])
        i++;
    return i == n && !s[i];
}

/* A value of the bank as text: one trailing NUL dropped, nothing but printable ASCII left. */
static bool value_text(const u8 *d, u32 n, u32 *len)
{
    if (n && !d[n - 1])
        n--;
    for (u32 i = 0; i < n; i++) {
        if (d[i] < 0x20 || d[i] > 0x7E)
            return false;
    }
    *len = n;
    return true;
}

/* decimal without sign, space or leading zero, lo..hi */
static bool decn(const u8 *d, u32 n, u32 maxn, u32 lo, u32 hi, u32 *out)
{
    u32 v = 0;

    if (!n || n > maxn || (n > 1 && d[0] == '0'))
        return false;
    for (u32 i = 0; i < n; i++) {
        if (d[i] < '0' || d[i] > '9')
            return false;
        v = v * 10 + (d[i] - '0');
    }
    if (v < lo || v > hi)
        return false;
    *out = v;
    return true;
}

static bool dec(const u8 *d, u32 n, u32 lo, u32 hi, u32 *out)
{
    return decn(d, n, 2, lo, hi, out);
}

static int hexv(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* text order bytes to GPT order and back: the first three groups swap their bytes */
static const u8 gpt_perm[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};

bool ob_guid_from_text(const char *t, u32 len, u8 out[16])
{
    u8 b[16];
    u32 k = 0;

    if (len != 36)
        return false;
    for (u32 i = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (t[i] != '-')
                return false;
            continue;
        }
        int h = hexv(t[i]);

        if (h < 0)
            return false;
        if (k & 1)
            b[k / 2] |= h;
        else
            b[k / 2] = h << 4;
        k++;
    }
    for (u32 i = 0; i < 16; i++)
        out[i] = b[gpt_perm[i]];
    return true;
}

void ob_guid_to_text(const u8 g[16], char out[37])
{
    static const char hexd[] = "0123456789ABCDEF";
    u32 o = 0;

    for (u32 i = 0; i < 16; i++) {
        u8 b = g[gpt_perm[i]];

        if (i == 4 || i == 6 || i == 8 || i == 10)
            out[o++] = '-';
        out[o++] = hexd[b >> 4];
        out[o++] = hexd[b & 15];
    }
    out[o] = 0;
}

static void clear_var(struct ob_settings *o, enum ob_var v)
{
    o->state[v] = OBVS_BAD;
    switch (v) {
    case OBV_AUTOBOOT:
        o->autoboot = false;
        break;
    case OBV_DEFAULT:
        o->has_default = o->default_macos = o->default_internal = false;
        for (u32 i = 0; i < 16; i++)
            o->default_esp[i] = 0;
        o->default_loader_len = 0;
        break;
    case OBV_TIMEOUT:
        o->timeout_s = 0;
        break;
    case OBV_HOLD:
        o->hold_have = o->hold_mode = o->hold_arm = o->hold_poll = 0;
        o->hold_win_ms = 0;
        break;
    default:
        o->fail_code = o->fail_count = 0;
        break;
    }
}

/* Am1.2's value table: true and the typed fields set when d/n is a valid value of v. */
static bool apply(struct ob_settings *o, enum ob_var v, const u8 *d, u32 n)
{
    u32 len, a, b;

    if (!value_text(d, n, &len))
        return false;
    switch (v) {
    case OBV_AUTOBOOT:
        if (len != 1 || (d[0] != '0' && d[0] != '1'))
            return false;
        o->autoboot = d[0] == '1';
        return true;
    case OBV_DEFAULT:
        if (is(d, len, "macos")) {
            o->has_default = o->default_macos = true;
            return true;
        }
        if (is(d, len, "internal")) { /* the internal Windows entry: its ESP is the one the install slot's window holds, found at boot (nothing about it is stored) */
            o->has_default = o->default_internal = true;
            return true;
        }
        /* esp:<GUID>, optionally :<loader path> (owner override 2026-11-11: the file the firmware starts on that ESP). The path is not copied (value
         * strings hold OB_NV_VALUE_MAX): it stays where it is in the bank, strictly validated (OpenBootLoaderPath.h), and travels to the boot-policy record. */
        if (len < 40 || len > 127 || !is(d, 4, "esp:") || (len > 40 && (len < 42 || d[40] != ':' || !OpenBootLoaderPathValid(d + 41, len - 41))) ||
            !ob_guid_from_text((const char *)d + 4, 36, o->default_esp))
            return false;
        o->has_default = true;
        if (len > 40) {
            memcpy(o->default_loader, d + 41, len - 41);
            o->default_loader_len = (u8)(len - 41);
        }
        return true;
    case OBV_TIMEOUT:
        if (!dec(d, len, 0, 30, &a))
            return false;
        o->timeout_s = a;
        return true;
    case OBV_HOLD: {
        /* "<mode>,<arm>,<window ms>,<poll>": up to four fields separated by commas, each one optional (empty), the first extra field or any bad one makes it all invalid */
        u32 f = 0, i = 0, v = 0, have = 0, mode = 0, arm = 0, win = 0, poll = 0;

        if (!len)
            return false;
        for (;;) {
            u32 st = i;

            while (i < len && d[i] != ',')
                i++;
            if (f >= 4)
                return false;
            if (i > st) {
                bool ok = false;

                switch (f) {
                case 0: ok = dec(d + st, i - st, 0, 2, &v), mode = v, have |= OBH_MODE; break;
                case 1: ok = dec(d + st, i - st, 0, 1, &v), arm = v, have |= OBH_ARM; break;
                case 2: ok = decn(d + st, i - st, 5, 500, 60000, &v), win = v, have |= OBH_WIN; break;
                default: ok = dec(d + st, i - st, 0, 1, &v), poll = v, have |= OBH_POLL; break;
                }
                if (!ok)
                    return false;
            }
            f++;
            if (i >= len)
                break;
            i++; /* the comma */
            if (i >= len) /* a trailing comma: one more, empty, field */
                break;
        }
        o->hold_have = (u8)have;
        o->hold_mode = (u8)mode;
        o->hold_arm = (u8)arm;
        o->hold_poll = (u8)poll;
        o->hold_win_ms = win;
        return true;
    }
    default:
        if (len < 4 || len > 5 || d[0] != 'E' || d[2] != ':' || !dec(d + 1, 1, 2, 4, &a) || !dec(d + 3, len - 3, 1, 15, &b))
            return false;
        o->fail_code = a;
        o->fail_count = b;
        return true;
    }
}

/* the value with one trailing NUL dropped, so "1" and "1\0" are one value */
static bool same_value(const u8 *a, u32 an, const u8 *b, u32 bn)
{
    if (an && !a[an - 1])
        an--;
    if (bn && !b[bn - 1])
        bn--;
    if (an != bn)
        return false;
    for (u32 i = 0; i < an; i++) {
        if (a[i] != b[i])
            return false;
    }
    return true;
}

static int var_of(const struct nvram_rec *r)
{
    for (int v = 0; v < OBV_COUNT; v++) {
        const char *n = ob_var_name[v];
        u32 i = 0;

        while (n[i] && i < r->name_len && r->name[i] == (u8)n[i])
            i++;
        if (!n[i] && i == r->name_len)
            return v;
    }
    return -1;
}

static bool is_ob_name(const struct nvram_rec *r)
{
    return r->name_len >= 3 && r->name[0] == 'o' && r->name[1] == 'b' && r->name[2] == '-';
}

void ob_settings_parse(const u8 *bank, u32 len, struct ob_settings *out)
{
    struct nvram_iter it;
    struct nvram_rec r;
    const u8 *first[OBV_COUNT];
    u32 first_len[OBV_COUNT];
    int rc;

    for (u32 i = 0; i < sizeof *out; i++)
        ((u8 *)out)[i] = 0;
    if (!bank || nvram_iter_init(&it, bank, len) || it.fmt != NVRAM_FMT_V3) {
        out->store = OBST_FORMAT;
        return;
    }
    it.skip_crc = false;
    out->generation = bank[8] | bank[9] << 8 | bank[10] << 16 | (u32)bank[11] << 24;
    while ((rc = nvram_iter_next(&it, &r)) > 0) {
        const u8 *g = bank + r.off + 16;
        int v;
        u32 i;

        if (r.state != NVRAM_REC_PRESENT)
            continue;
        out->present++;
        for (i = 0; i < 16 && g[i] == ob_guid[i]; i++)
            ;
        if (i < 16 || !is_ob_name(&r))
            continue;
        v = var_of(&r);
        if (v < 0) {
            if (out->unknown < 255)
                out->unknown++;
            continue;
        }
        if (out->state[v] == OBVS_ABSENT) {
            first[v] = r.data;
            first_len[v] = r.data_len;
            nvram_value_text(&r, out->raw[v], sizeof out->raw[v]);
            if (r.crc_ok && apply(out, (enum ob_var)v, r.data, r.data_len))
                out->state[v] = OBVS_OK;
            else
                clear_var(out, (enum ob_var)v);
        } else if (out->state[v] == OBVS_OK && (!r.crc_ok || !same_value(first[v], first_len[v], r.data, r.data_len))) {
            clear_var(out, (enum ob_var)v);
        }
    }
    if (rc < 0) {
        /* a record did not parse: what came before it is not trusted either */
        for (int v = 0; v < OBV_COUNT; v++) {
            out->state[v] = OBVS_ABSENT;
            out->raw[v][0] = 0;
        }
        out->unknown = 0;
        out->autoboot = out->has_default = out->default_macos = out->default_internal = false;
        out->default_loader_len = 0;
        for (u32 i = 0; i < 16; i++)
            out->default_esp[i] = 0;
        out->timeout_s = out->fail_code = out->fail_count = 0;
        out->store = OBST_WALK;
    }
}

bool ob_apple_accept_decode(const char *text, u32 len, u8 out[OB_APPLE_ACCEPT_LEN])
{
    if (!text || len != OB_APPLE_ACCEPT_TEXT_LEN)
        return false;
    for (u32 i = 0; i < OB_APPLE_ACCEPT_LEN; i++) {
        int hi = hexv(text[2 * i]), lo = hexv(text[2 * i + 1]);

        if (hi < 0 || lo < 0)
            return false;
        out[i] = (u8)(hi << 4 | lo);
    }
    return true;
}

void ob_apple_accept_encode(const u8 val[OB_APPLE_ACCEPT_LEN], char out[OB_APPLE_ACCEPT_TEXT_LEN + 1])
{
    static const char hexd[] = "0123456789ABCDEF";

    for (u32 i = 0; i < OB_APPLE_ACCEPT_LEN; i++) {
        out[2 * i] = hexd[val[i] >> 4];
        out[2 * i + 1] = hexd[val[i] & 15];
    }
    out[OB_APPLE_ACCEPT_TEXT_LEN] = 0;
}

bool ob_settings_apple_accept(const u8 *bank, u32 len, u8 out[OB_APPLE_ACCEPT_LEN])
{
    struct nvram_iter it;
    struct nvram_rec r;
    u8 first[OB_APPLE_ACCEPT_LEN];
    bool have = false, ok = false;
    int rc;

    if (!bank || nvram_iter_init(&it, bank, len) || it.fmt != NVRAM_FMT_V3)
        return false;
    it.skip_crc = false;
    while ((rc = nvram_iter_next(&it, &r)) > 0) {
        const u8 *g = bank + r.off + 16;
        u32 i;
        u8 val[OB_APPLE_ACCEPT_LEN];
        u32 n = r.data_len;
        bool good;

        if (r.state != NVRAM_REC_PRESENT)
            continue;
        for (i = 0; i < 16 && g[i] == ob_guid[i]; i++)
            ;
        if (i < 16 || !is(r.name, r.name_len, OB_APPLE_ACCEPT_NAME))
            continue;
        if (n && !r.data[n - 1])
            n--;
        good = r.crc_ok && ob_apple_accept_decode((const char *)r.data, n, val);
        if (!have) {
            have = true;
            ok = good;
            if (good)
                memcpy(first, val, sizeof first);
        } else if (ok && (!good || memcmp(first, val, sizeof first))) {
            ok = false;
        }
    }
    if (rc < 0 || !have || !ok)
        return false;
    memcpy(out, first, sizeof first);
    return true;
}

struct sb {
    char *p;
    u32 n, cap;
    bool cut; /* something did not fit */
};

static void put(struct sb *b, const char *s)
{
    for (; *s; s++) {
        if (b->n + 1 < b->cap)
            b->p[b->n++] = *s;
        else
            b->cut = true;
    }
    if (b->cap)
        b->p[b->n] = 0;
}

static void put_u32(struct sb *b, u32 v)
{
    char t[11];
    u32 i = sizeof t - 1;

    t[i] = 0;
    do {
        t[--i] = '0' + v % 10;
        v /= 10;
    } while (v);
    put(b, t + i);
}

u32 ob_settings_value(const struct ob_settings *s, enum ob_var v, char *out, u32 cap)
{
    struct sb b = {out, 0, cap, false};

    if (!cap)
        return OB_VALUE_NOFIT;
    switch (v) {
    case OBV_AUTOBOOT:
        put(&b, s->autoboot ? "1" : "0");
        break;
    case OBV_DEFAULT:
        if (!s->has_default)
            return out[0] = 0, 0;
        if (s->default_macos) {
            put(&b, "macos");
        } else if (s->default_internal) {
            put(&b, "internal");
        } else {
            char g[37];

            ob_guid_to_text(s->default_esp, g);
            put(&b, "esp:");
            put(&b, g);
        }
        break;
    case OBV_TIMEOUT:
        if (s->timeout_s > 30)
            return OB_VALUE_NOFIT;
        if (!s->timeout_s)
            return out[0] = 0, 0;
        put_u32(&b, s->timeout_s);
        break;
    case OBV_HOLD: {
        u32 last = s->hold_have & OBH_POLL ? 3 : s->hold_have & OBH_WIN ? 2 : s->hold_have & OBH_ARM ? 1 : 0;

        if (!s->hold_have)
            return out[0] = 0, 0;
        if (s->hold_mode > 2 || s->hold_arm > 1 || s->hold_poll > 1 || (s->hold_have & OBH_WIN && (s->hold_win_ms < 500 || s->hold_win_ms > 60000)))
            return OB_VALUE_NOFIT;
        for (u32 f = 0; f <= last; f++) {
            if (f)
                put(&b, ",");
            if (f == 0 && s->hold_have & OBH_MODE)
                put_u32(&b, s->hold_mode);
            else if (f == 1 && s->hold_have & OBH_ARM)
                put_u32(&b, s->hold_arm);
            else if (f == 2 && s->hold_have & OBH_WIN)
                put_u32(&b, s->hold_win_ms);
            else if (f == 3 && s->hold_have & OBH_POLL)
                put_u32(&b, s->hold_poll);
        }
        break;
    }
    case OBV_LASTFAIL:
        if (!s->fail_count)
            return out[0] = 0, 0;
        if (s->fail_code < 2 || s->fail_code > 4 || s->fail_count > 15)
            return OB_VALUE_NOFIT;
        put(&b, "E");
        put_u32(&b, s->fail_code);
        put(&b, ":");
        put_u32(&b, s->fail_count);
        break;
    default:
        return OB_VALUE_NOFIT;
    }
    return b.cut ? OB_VALUE_NOFIT : b.n;
}

static const char *const store_name[] = {"ok", "noprop", "format", "walk"};
static const char *const state_name[] = {"absent", "ok", "bad"};

u32 ob_settings_show(const struct ob_settings *s, char *out, u32 cap)
{
    struct sb b = {out, 0, cap, false};

    put(&b, "obset: store=");
    put(&b, store_name[s->store <= OBST_WALK ? s->store : OBST_WALK]);
    put(&b, " gen=");
    put_u32(&b, s->generation);
    put(&b, " recs=");
    put_u32(&b, s->present);
    put(&b, " guid=" OB_NV_GUID_TEXT "\n");
    for (int v = 0; v < OBV_COUNT; v++) {
        put(&b, "obset: ");
        put(&b, ob_var_name[v]);
        put(&b, "=");
        put(&b, state_name[s->state[v] <= OBVS_BAD ? s->state[v] : OBVS_BAD]);
        put(&b, " \"");
        put(&b, s->raw[v]);
        put(&b, "\"\n");
    }
    put(&b, "obset: unknown=");
    put_u32(&b, s->unknown);
    put(&b, "\n");
    return b.n;
}
