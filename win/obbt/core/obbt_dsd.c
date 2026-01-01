/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obbt core: an Integer property of the _DSD package as IOCTL_ACPI_EVAL_METHOD (V1) or IOCTL_ACPI_EVAL_METHOD_V2 returns it (WDK
 * shared/acpiioct.h layouts). V1 integers are 32 bits (run wlan2-k7: DataLength 4, the 2^40 dma-offset read 0); V2 carries 64. */
#include "obbt_core.h"

enum { ARG_INT = 0, ARG_STR = 1, ARG_BUF = 2, ARG_PKG = 3 };

static u32 rd16(const u8 *p) { return (u32)(p[0] | p[1] << 8); }
static u32 rd32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }

static int name_is(const u8 *s, u32 len, const char *name)
{
    u32 i;

    for (i = 0; i < len && name[i]; i++)
        if (s[i] != (u8)name[i])
            return 0;
    /* DataLength counts the NUL; accept it with or without */
    return !name[i] && (i == len || (i + 1 == len && s[i] == 0));
}

/* walks the arguments in [p, end); depth bounds the recursion */
static int walk(const u8 *p, const u8 *end, const char *name, u64 *val, u32 *width, int depth, u32 hdr)
{
    int after_name = 0;

    while ((u32)(end - p) >= hdr) {
        /* V1 argument: u16 Type, u16 DataLength, data @4; V2: u16 Type, (pad), u32 DataLength @4, data @8 */
        u32 type = rd16(p), dl = hdr == 8 ? rd32(p + 4) : rd16(p + 2), step;

        if (dl > (u32)(end - p))
            return -1;
        step = hdr + (dl < 4 ? 4 : dl);

        if ((u32)(end - p) < step)
            return -1;
        if (after_name) {
            if (type != ARG_INT || (dl != 4 && dl != 8))
                return -1;
            *val = dl == 8 ? (u64)rd32(p + hdr) | (u64)rd32(p + hdr + 4) << 32 : rd32(p + hdr);
            *width = dl;
            return 0;
        }
        if (type == ARG_STR && name_is(p + hdr, dl, name))
            after_name = 1;
        else if (type == ARG_PKG && depth < 4 && walk(p + hdr, p + hdr + dl, name, val, width, depth + 1, hdr) == 0)
            return 0;
        p += step;
    }
    return -1;
}

int obbt_dsd_int(const void *buf, u32 size, const char *name, u64 *val, u32 *width)
{
    const u8 *b = (const u8 *)buf;
    u32 len, hdr;

    if (!b || size < 12)
        return -1;
    if (rd32(b) == OBBT_ACPI_OUT_SIG)
        hdr = 4;
    else if (rd32(b) == OBBT_ACPI_OUT_SIG_V2)
        hdr = 8;
    else
        return -1;
    len = rd32(b + 4);
    if (len > size)
        len = size;
    if (len < 12)
        return -1;
    return walk(b + 12, b + len, name, val, width, 0, hdr);
}
