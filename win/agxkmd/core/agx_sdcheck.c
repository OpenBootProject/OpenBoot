// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* See agx_sdcheck.h. */
#include "agx_sdcheck.h"

#define SD_SELF_RELATIVE 0x8000u
#define SD_DACL_PRESENT 0x0004u
#define SD_HDR 20u
#define ACL_HDR 8u
#define ACE_HDR 4u
/* FILE_WRITE_DATA, APPEND, WRITE_EA, DELETE_CHILD, WRITE_ATTRIBUTES, DELETE, WRITE_DAC, WRITE_OWNER, GENERIC_ALL, GENERIC_WRITE, MAXIMUM_ALLOWED */
#define WRITE_LIKE (0x00000002u | 0x00000004u | 0x00000010u | 0x00000040u | 0x00000100u | 0x00010000u | 0x00040000u | 0x00080000u | 0x10000000u | 0x40000000u | 0x02000000u)

enum { SID_OTHER = 0, SID_SYSTEM, SID_ADMINS, SID_TI, SID_CREATOR };

static uint32_t rd16(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return rd16(p) | (rd16(p + 2) << 16); }

/* the SID at sd + off: its byte size in *size (0 = malformed) and its class */
static int sid_class(const uint8_t *sd, size_t len, size_t off, size_t *size)
{
    static const uint32_t ti[5] = {956008885u, 3418522649u, 1831038044u, 1853292631u, 2271478464u};
    const uint8_t *s;
    unsigned n, i;
    uint64_t auth = 0;

    *size = 0;
    if (off > len || len - off < 8)
        return SID_OTHER;
    s = sd + off;
    n = s[1];
    if (s[0] != 1 || n > 15 || len - off < 8 + 4 * (size_t)n)
        return SID_OTHER;
    *size = 8 + 4 * (size_t)n;
    for (i = 0; i < 6; i++)
        auth = (auth << 8) | s[2 + i];
    if (auth == 5 && n == 1 && rd32(s + 8) == 18)
        return SID_SYSTEM;
    if (auth == 5 && n == 2 && rd32(s + 8) == 32 && rd32(s + 12) == 544)
        return SID_ADMINS;
    if (auth == 5 && n == 6 && rd32(s + 8) == 80) {
        for (i = 0; i < 5; i++)
            if (rd32(s + 12 + 4 * i) != ti[i])
                return SID_OTHER;
        return SID_TI;
    }
    if (auth == 3 && n == 1 && rd32(s + 8) == 0)
        return SID_CREATOR;
    return SID_OTHER;
}

static int refuse(const char **why, const char *w)
{
    if (why)
        *why = w;
    return 0;
}

int agx_sd_admin_only(const uint8_t *sd, size_t len, const char **why)
{
    size_t off_owner, off_dacl, acl_size, p, end, sz;
    unsigned count, i, c;

    if (why)
        *why = NULL;
    if (sd == NULL || len < SD_HDR || sd[0] != 1)
        return refuse(why, "security descriptor missing or malformed");
    if ((rd16(sd + 2) & SD_SELF_RELATIVE) == 0)
        return refuse(why, "security descriptor is not self-relative");
    off_owner = rd32(sd + 4);
    off_dacl = rd32(sd + 16);
    if (off_owner == 0)
        return refuse(why, "no owner");
    c = (unsigned)sid_class(sd, len, off_owner, &sz);
    if (sz == 0)
        return refuse(why, "owner SID malformed");
    if (c != SID_SYSTEM && c != SID_ADMINS && c != SID_TI)
        return refuse(why, "owner is not SYSTEM / Administrators");
    if ((rd16(sd + 2) & SD_DACL_PRESENT) == 0 || off_dacl == 0)
        return refuse(why, "NULL DACL (everyone has full access)");
    if (off_dacl > len || len - off_dacl < ACL_HDR)
        return refuse(why, "DACL truncated");
    acl_size = rd16(sd + off_dacl + 2);
    count = rd16(sd + off_dacl + 4);
    if (acl_size < ACL_HDR || acl_size > len - off_dacl)
        return refuse(why, "DACL size malformed");
    p = off_dacl + ACL_HDR;
    end = off_dacl + acl_size;
    for (i = 0; i < count; i++) {
        unsigned type;
        size_t ace_size, sid_off = 0;
        uint32_t mask;

        if (p > end || end - p < ACE_HDR)
            return refuse(why, "ACE truncated");
        type = sd[p];
        ace_size = rd16(sd + p + 2);
        if (ace_size < ACE_HDR + 4 || ace_size > end - p)
            return refuse(why, "ACE size malformed");
        switch (type) {
        case 1: /* denied */
        case 6: /* denied object */
        case 10: /* denied callback */
        case 12: /* denied callback object */
            p += ace_size;
            continue;
        case 0: /* allowed */
        case 9: /* allowed callback */
            sid_off = p + 8;
            break;
        case 5: /* allowed object: mask, flags, up to two GUIDs, SID */
        case 11: /* allowed callback object */
            if (ace_size < 12)
                return refuse(why, "object ACE malformed");
            sid_off = p + 12 + ((rd32(sd + p + 8) & 1u) ? 16u : 0u) + ((rd32(sd + p + 8) & 2u) ? 16u : 0u);
            break;
        default:
            return refuse(why, "unknown ACE type");
        }
        mask = rd32(sd + p + 4);
        if ((mask & WRITE_LIKE) != 0) {
            if (sid_off >= p + ace_size)
                return refuse(why, "ACE SID missing");
            c = (unsigned)sid_class(sd, p + ace_size, sid_off, &sz);
            if (sz == 0)
                return refuse(why, "ACE SID malformed");
            if (c != SID_SYSTEM && c != SID_ADMINS && c != SID_TI && c != SID_CREATOR)
                return refuse(why, "a principal other than SYSTEM / Administrators can write");
        }
        p += ace_size;
    }
    return 1;
}
