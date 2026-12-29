/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The M5 Max (K116c) trackpad firmware sends touch frames as report 0x5a where the M5 Pro's sends 0x75. This header turns a 0x5a
 * body into the 0x75 body, so the decoders (openboot/src/ui_mtp_core.c, obhid_ptp.c) and the capture ring keep one format.
 * Shared by the EL2 image and the Windows driver: integers only (neither may use FP registers), no library calls.
 *
 * 0x5a layout, from 256 captured frames of the M5 Max (tests/obhid_host/fixtures/touch5a.h of openboot-windows-drivers):
 *   +0 id, +7 u64 time in us, +15 u64 sequence, +23 u64 time again, +31 items up to the end.
 *   item: u8 kind, 16 bytes of ids, u8, u8, u8 type (+19), u16 payload length (+20), payload (+22).
 *   type 0x30, contacts: u32 count, u32 flags, count x 48 bytes: u8 id, state, class, side, then 11 floats: x, y (um), x and y
 *     speed, major and minor axis (um), angle, two touch-threshold inputs, pressure, 0. The first four bytes and the order are
 *     those of the 0x75 record, whose s16 x, y and axes are the firmware float / 10.
 *   type 0x50, one u32: the first item of the type is the physical button. */
#ifndef OBHID_TOUCH5A_H
#define OBHID_TOUCH5A_H

#ifndef T5A_FN
#define T5A_FN static
#endif

/* In x1 of a successful claim, next to the passthrough record's Flags (bits 0..2) and not in the record: this board's trackpad sends
 * 0x5a frames. OpenBoot sets it by the board's compatible string; without it obhid leaves 0x5a alone. */
#define OBHID_CLAIM_F_TOUCH_5A 0x100u

#define T5A_ID 0x5a
#define T5A_HDR 31
#define T5A_ITEM 22
#define T5A_REC 48
#define T5A_MAX 11                      /* contacts kept */
#define T5A_OUT_MAX (38 + 30 * T5A_MAX) /* bytes the caller's buffer must hold */

T5A_FN unsigned int t5a_u16(const unsigned char *p) { return p[0] | (unsigned int)p[1] << 8; }
T5A_FN unsigned int t5a_u32(const unsigned char *p) { return t5a_u16(p) | t5a_u16(p + 2) << 16; }

/* the float at p times 2^shift, truncated, within +-2^30 (NaN and infinities saturate) */
T5A_FN int t5a_int(const unsigned char *p, int shift)
{
    unsigned int f = t5a_u32(p), man = (f & 0x7fffff) | 0x800000, v;
    int e = (int)(f >> 23 & 0xff) - 150 + shift;

    if ((f >> 23 & 0xff) == 0 || e <= -24)
        return 0;
    v = e > 6 ? 0x40000000u : e >= 0 ? man << e : man >> -e;
    return f >> 31 ? -(int)v : (int)v;
}

T5A_FN void t5a_put(unsigned char *o, int v, int lo, int hi)
{
    v = v < lo ? lo : v > hi ? hi : v;
    o[0] = (unsigned char)v;
    o[1] = (unsigned char)((unsigned int)v >> 8);
}

/* Returns the length of the 0x75 body written to out (T5A_OUT_MAX bytes), or 0 if the input is not a well-formed 0x5a frame. */
T5A_FN unsigned int touch5a_to_75(const unsigned char *b, unsigned int len, unsigned char *out)
{
    unsigned int n = 0, contacts = 0, button_seen = 0, i, o;
    unsigned long long us;

    if (len < T5A_HDR || b[0] != T5A_ID)
        return 0;
    for (i = 0; i < T5A_OUT_MAX; i++)
        out[i] = 0;
    out[0] = 0x75;
    out[1] = b[15];
    us = t5a_u32(b + 7) | (unsigned long long)t5a_u32(b + 11) << 32;
    us /= 1000; /* 0x75 carries ms */
    for (i = 0; i < 4; i++)
        out[4 + i] = (unsigned char)(us >> (8 * i));
    for (o = T5A_HDR; o < len;) {
        const unsigned char *it = b + o, *p = it + T5A_ITEM;
        unsigned int plen;

        if (len - o < T5A_ITEM)
            return 0;
        plen = t5a_u16(it + 20);
        if (len - o - T5A_ITEM < plen)
            return 0;
        if (it[19] == 0x30 && !contacts) {
            if (plen < 8 || (plen - 8) / T5A_REC < t5a_u32(p))
                return 0;
            contacts = 1;
            n = t5a_u32(p) > T5A_MAX ? T5A_MAX : t5a_u32(p);
            for (i = 0; i < n; i++) {
                const unsigned char *s = p + 8 + T5A_REC * i, *f = s + 4;
                unsigned char *r = out + 38 + 30 * i;

                r[0] = s[0];
                r[1] = s[1];
                r[2] = s[2];
                r[3] = s[3];
                t5a_put(r + 4, t5a_int(f, 0) / 10, -32768, 32767);
                t5a_put(r + 6, t5a_int(f + 4, 0) / 10, -32768, 32767);
                t5a_put(r + 8, t5a_int(f + 8, 0) / 10, -32768, 32767);
                t5a_put(r + 10, t5a_int(f + 12, 0) / 10, -32768, 32767);
                t5a_put(r + 12, t5a_int(f + 16, 0) / 10, 0, 65535);
                t5a_put(r + 14, t5a_int(f + 20, 0) / 10, 0, 65535);
                t5a_put(r + 18, t5a_int(f + 28, 8), 0, 65535);
                t5a_put(r + 20, t5a_int(f + 32, 8), 0, 65535);
                t5a_put(r + 26, t5a_int(f + 36, 0), 0, 65535);
            }
        } else if (it[19] == 0x50 && plen >= 4 && !button_seen) {
            button_seen = 1;
            out[23] = p[0] & 1;
        }
        o += T5A_ITEM + plen;
    }
    if (!contacts)
        return 0;
    out[22] = (unsigned char)n;
    return 38 + 30 * n;
}

#endif
