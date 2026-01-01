/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "dbg/dbg_prof_core.h"

static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

u32 dbg_b64_encode(const u8 *in, u32 n, char *out)
{
    u32 o = 0;

    for (u32 i = 0; i < n; i += 3) {
        u32 left = n - i, v = (u32)in[i] << 16 | (left > 1 ? (u32)in[i + 1] << 8 : 0) | (left > 2 ? in[i + 2] : 0);

        out[o++] = b64[v >> 18 & 63];
        out[o++] = b64[v >> 12 & 63];
        out[o++] = left > 1 ? b64[v >> 6 & 63] : '=';
        out[o++] = left > 2 ? b64[v & 63] : '=';
    }
    out[o] = 0;
    return o;
}

#define OA_MASK 0x0000fffffffff000ULL

int dbg_prof_s1_walk(u64 ttbr0, u64 tcr, u64 va, dbg_prof_rd64 rd, void *ctx, u64 *pa, int *level)
{
    u32 t0sz = tcr & 0x3f, bits, levels, lvl;
    u64 table = ttbr0 & 0x0000fffffffffffeULL;

    *level = -1;
    if (((tcr >> 14) & 3) != 0)
        return DBG_PROF_WALK_GRANULE;
    if (t0sz < 16 || t0sz > 39)
        return DBG_PROF_WALK_RANGE;
    bits = 64 - t0sz;
    if (va >> bits)
        return DBG_PROF_WALK_RANGE;
    levels = (bits - 12 + 8) / 9;
    for (lvl = 4 - levels; lvl <= 3; lvl++) {
        u32 shift = 12 + 9 * (3 - lvl);
        u64 idx = (va >> shift) & 0x1ff, d;

        *level = (int)lvl;
        if (rd(ctx, table + idx * 8, &d))
            return DBG_PROF_WALK_READ;
        if (!(d & 1))
            return DBG_PROF_WALK_INVALID;
        if (lvl == 3) {
            if ((d & 3) != 3)
                return DBG_PROF_WALK_INVALID;
            *pa = (d & OA_MASK) | (va & 0xfff);
            return DBG_PROF_WALK_OK;
        }
        if ((d & 3) == 1) { /* a block: 1 GiB at level 1, 2 MiB at level 2 */
            u64 sz = 1ULL << shift;

            if (lvl == 0)
                return DBG_PROF_WALK_INVALID;
            *pa = (d & OA_MASK & ~(sz - 1)) | (va & (sz - 1));
            return DBG_PROF_WALK_OK;
        }
        table = d & OA_MASK;
    }
    return DBG_PROF_WALK_INVALID;
}

u32 dbg_prof_dump_fit(u32 room, u32 reserve, u32 stride)
{
    u32 full = dbg_prof_line_len(DBG_PROF_LINE_RECS, stride), n;

    if (!stride || room <= reserve)
        return 0;
    room -= reserve;
    n = room / full * DBG_PROF_LINE_RECS;
    room -= room / full * full;
    for (u32 k = DBG_PROF_LINE_RECS - 1; k; k--)
        if (room >= dbg_prof_line_len(k, stride))
            return n + k;
    return n;
}
