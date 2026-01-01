/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "nvme_gpt_policy.h"
#include "string.h"
#include "dbg/dbg_util.h"

#define ENTRY 128u

/* ESP C12A7328-F81F-11D2-BA4B-00A0C93EC93B, MSR E3C9E316-0B5C-4DB8-817D-F92DF00215AE, Basic Data
 * EBD0A0A2-B9E5-4433-87C0-68B6B72699C7, WinRE DE94BBA4-06D1-4D40-A16A-BFD50179D6AC, in entry byte order */
static const u8 win_types[4][16] = {
    {0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11, 0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b},
    {0x16, 0xe3, 0xc9, 0xe3, 0x5c, 0x0b, 0xb8, 0x4d, 0x81, 0x7d, 0xf9, 0x2d, 0xf0, 0x02, 0x15, 0xae},
    {0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44, 0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7},
    {0xa4, 0xbb, 0x94, 0xde, 0xd1, 0x06, 0x40, 0x4d, 0xa1, 0x6a, 0xbf, 0xd5, 0x01, 0x79, 0xd6, 0xac},
};

static u64 ld64(const u8 *p)
{
    u64 v = 0;
    for (int i = 7; i >= 0; i--)
        v = v << 8 | p[i];
    return v;
}

static bool all_zero(const u8 *p, u32 n)
{
    for (u32 i = 0; i < n; i++) {
        if (p[i])
            return false;
    }
    return true;
}

static const u8 *ref_entry(const struct gpt_raw *ref, u32 slot)
{
    return (const u8 *)ref->blk + 2 * 4096 + slot * ENTRY; /* blocks 2-5 are one 16 KiB array */
}

static bool inside(const u8 *e, struct gpt_win w)
{
    u64 first = ld64(e + 32), last = ld64(e + 40);
    return first <= last && first >= w.first && last <= w.last;
}

bool gpt_slot_apple(const struct gpt_raw *ref, u32 slot, struct gpt_win w)
{
    if (slot >= GPT_MAX_ENTRIES)
        return true; /* fail closed: out of range is never changeable */
    const u8 *e = ref_entry(ref, slot);
    return !all_zero(e, 16) && !inside(e, w);
}

static bool win_type_ok(const u8 *e)
{
    for (u32 t = 0; t < 4; t++) {
        if (!memcmp(e, win_types[t], 16))
            return true;
    }
    return false;
}

static int refuse(char *why, u32 cap, const char *tag, u32 slot)
{
    char t[8];
    int n = 0;
    u32 len = 0;
    do {
        t[n++] = (char)('0' + slot % 10);
        slot /= 10;
    } while (slot);
    for (; *tag; tag++) {
        if (len + 1 < cap)
            why[len] = *tag;
        len++;
    }
    if (len + 1 < cap)
        why[len] = ' ';
    len++;
    while (n--) {
        if (len + 1 < cap)
            why[len] = t[n];
        len++;
    }
    if (cap)
        why[len < cap ? len : cap - 1] = 0;
    return -1;
}

/* A used entry that slot is checked against: an earlier slot (already judged, so a pair is reported at the later slot), or an
 * Apple slot, which no later check would compare against this slot. */
static bool compared_with(const struct gpt_raw *ref, const u8 *arr, u32 slot, u32 other, struct gpt_win w)
{
    return other != slot && !all_zero(arr + other * ENTRY, 16) && (other < slot || gpt_slot_apple(ref, other, w));
}

int gpt_policy_array(const struct gpt_raw *ref, const u8 *staged_arr, struct gpt_win w, char *why, u32 cap)
{
    for (u32 slot = 0; slot < GPT_MAX_ENTRIES; slot++) {
        const u8 *e = staged_arr + slot * ENTRY;
        if (gpt_slot_apple(ref, slot, w)) {
            if (memcmp(e, ref_entry(ref, slot), ENTRY))
                return refuse(why, cap, "apple-slot", slot);
            continue;
        }
        if (all_zero(e, ENTRY))
            continue;
        if (!win_type_ok(e))
            return refuse(why, cap, "win-type", slot);
        if (!inside(e, w))
            return refuse(why, cap, "win-range", slot);
        for (u32 o = 0; o < GPT_MAX_ENTRIES; o++) {
            if (compared_with(ref, staged_arr, slot, o, w) && !memcmp(e + 16, staged_arr + o * ENTRY + 16, 16))
                return refuse(why, cap, "dup-guid", slot);
        }
        for (u32 o = 0; o < GPT_MAX_ENTRIES; o++) {
            const u8 *p = staged_arr + o * ENTRY;
            if (compared_with(ref, staged_arr, slot, o, w) && ld64(e + 32) <= ld64(p + 40) && ld64(p + 32) <= ld64(e + 40))
                return refuse(why, cap, "overlap", slot);
        }
    }
    return 0;
}

static enum gpt_verdict deny(char *why, u32 cap, const char *a, const char *b, const char *c)
{
    const char *part[3] = {a, b, c};
    u32 len = 0;
    for (u32 i = 0; i < 3 && part[i]; i++) {
        for (const char *p = part[i]; *p; p++) {
            if (len + 1 < cap)
                why[len] = *p;
            len++;
        }
        if (i < 2 && part[i + 1]) {
            if (len + 1 < cap)
                why[len] = ' ';
            len++;
        }
    }
    if (cap)
        why[len < cap ? len : cap - 1] = 0;
    return GPV_REFUSE;
}

static const struct {
    const char *name;
    u32 off, len;
} hdr_fields[] = {
    {"sig", 0, 8},     {"rev", 8, 4},      {"size", 12, 4},   {"my", 24, 8},       {"alt", 32, 8},    {"first", 40, 8},
    {"last", 48, 8},   {"disk", 56, 16},   {"entries", 72, 8}, {"count", 80, 4},   {"esize", 84, 4},
};

#define HDR_MIN 92u
#define HDR_CRC_OFF 16u
#define ARRAY_BYTES (GPT_MAX_ENTRIES * ENTRY)

static u32 ld32(const u8 *p)
{
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

/* The header CRC is over header-size bytes with its own field read as zero. */
static bool hdr_crc_ok(const u8 *h)
{
    static const u8 zero[4];
    u32 size = ld32(h + 12);
    if (size < HDR_MIN || size > 4096)
        return false;
    u32 crc = dbg_crc32(0, h, HDR_CRC_OFF);
    crc = dbg_crc32(crc, zero, 4);
    crc = dbg_crc32(crc, h + HDR_CRC_OFF + 4, size - HDR_CRC_OFF - 4);
    return crc == ld32(h + HDR_CRC_OFF);
}

bool gpt_set_sealed(const struct gpt_raw *r)
{
    return hdr_crc_ok(r->blk[1]) && hdr_crc_ok(r->blk[10]) && dbg_crc32(0, r->blk[2], ARRAY_BYTES) == ld32(r->blk[1] + 88) &&
           dbg_crc32(0, r->blk[6], ARRAY_BYTES) == ld32(r->blk[10] + 88) && !memcmp(r->blk[2], r->blk[6], ARRAY_BYTES);
}

enum gpt_verdict gpt_policy_check(const struct gpt_raw *ref, const struct gpt_raw *staged, struct gpt_win w, char *why, u32 cap)
{
    static const u32 hdr_blk[2] = {1, 10}, arr_blk[2] = {2, 6};
    static const char *const copy[2] = {"pri", "bak"};
    if (cap)
        why[0] = 0;
    if (!memcmp(ref->blk, staged->blk, sizeof(ref->blk)))
        return GPV_NOOP;
    if (memcmp(ref->blk[0], staged->blk[0], 4096))
        return deny(why, cap, "pmbr", 0, 0);
    for (u32 c = 0; c < 2; c++) {
        for (u32 f = 0; f < sizeof(hdr_fields) / sizeof(hdr_fields[0]); f++) {
            if (memcmp(ref->blk[hdr_blk[c]] + hdr_fields[f].off, staged->blk[hdr_blk[c]] + hdr_fields[f].off, hdr_fields[f].len))
                return deny(why, cap, "hdr", copy[c], hdr_fields[f].name);
        }
    }
    for (u32 c = 0; c < 2; c++) {
        if (!hdr_crc_ok(staged->blk[hdr_blk[c]]))
            return deny(why, cap, "hdr-crc", copy[c], 0);
    }
    for (u32 c = 0; c < 2; c++) {
        if (dbg_crc32(0, staged->blk[arr_blk[c]], ARRAY_BYTES) != ld32(staged->blk[hdr_blk[c]] + 88))
            return deny(why, cap, "arr-crc", copy[c], 0);
    }
    if (memcmp(staged->blk[2], staged->blk[6], ARRAY_BYTES))
        return deny(why, cap, "pair", 0, 0);
    if (gpt_policy_array(ref, staged->blk[2], w, why, cap))
        return GPV_REFUSE;
    return GPV_ALLOW;
}
