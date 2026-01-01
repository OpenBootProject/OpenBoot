/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "bootmac_value.h"

static const char hex[] = "0123456789ABCDEF";

void bootmac_fmt_guid(const uint8_t b[16], char out[BOOTMAC_GUID_TEXT])
{
    char *o = out;

    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10)
            *o++ = '-';
        *o++ = hex[b[i] >> 4];
        *o++ = hex[b[i] & 15];
    }
    *o = 0;
}

void bootmac_fmt_gpt_guid(const uint8_t raw[16], char out[BOOTMAC_GUID_TEXT])
{
    uint8_t b[16];

    for (int i = 0; i < 16; i++)
        b[i] = raw[i];
    b[0] = raw[3], b[1] = raw[2], b[2] = raw[1], b[3] = raw[0];
    b[4] = raw[5], b[5] = raw[4];
    b[6] = raw[7], b[7] = raw[6];
    bootmac_fmt_guid(b, out);
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

bool bootmac_guid_parse(const char *text, uint8_t out[16])
{
    uint8_t b[16];
    int n = 0;

    for (int i = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (text[i] != '-')
                return false;
            continue;
        }
        int h = hexval(text[i]);

        if (h < 0)
            return false;
        if (n & 1)
            b[n / 2] = (uint8_t)(b[n / 2] | h);
        else
            b[n / 2] = (uint8_t)(h << 4);
        n++;
    }
    if (text[36])
        return false;
    for (int i = 0; i < 16; i++)
        out[i] = b[i];
    return true;
}

void bootmac_value(const uint8_t part_unique_raw[16], const uint8_t vg[16], char out[BOOTMAC_VALUE_TEXT])
{
    char part[BOOTMAC_GUID_TEXT], v[BOOTMAC_GUID_TEXT];
    const char *role = BOOTMAC_ROLE_BOOT;
    char *o = out;

    bootmac_fmt_guid(part_unique_raw, part);
    bootmac_fmt_guid(vg, v);
    for (; *role; role++)
        *o++ = *role;
    *o++ = ':';
    for (const char *s = part; *s; s++)
        *o++ = *s;
    *o++ = ':';
    for (const char *s = v; *s; s++)
        *o++ = *s;
    *o = 0;
}

static char up(char c)
{
    return c >= 'a' && c <= 'z' ? (char)(c - 32) : c;
}

/* Does the field starting at s (ended by ':' or NUL) equal want, ignoring case? */
static int field_is(const char *s, const char *want)
{
    for (; *want; s++, want++) {
        if (up(*s) != up(*want))
            return 0;
    }
    return *s == ':' || *s == 0;
}

unsigned bootmac_match(const char *bootvol, const char *cand_part, const char *cand_vg)
{
    const char *f[3];
    unsigned m = 0;
    int n = 0;

    f[n++] = bootvol;
    for (const char *s = bootvol; *s && n < 3; s++) {
        if (*s == ':')
            f[n++] = s + 1;
    }
    if (field_is(f[0], BOOTMAC_ROLE_BOOT))
        m |= BOOTMAC_M_ROLE;
    if (n < 3)
        return m;
    if (cand_part && field_is(f[1], cand_part))
        m |= BOOTMAC_M_PART;
    if (cand_vg && field_is(f[2], cand_vg))
        m |= BOOTMAC_M_VG;
    return m;
}
