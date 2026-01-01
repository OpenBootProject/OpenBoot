/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* PTD slot and value decode; see ptd_decode.h. Integer only. */
#include "types.h"
#include "ptd_decode.h"

bool ptd_slot_pa(u64 base, u32 win_size, u32 slot, u64 *pa)
{
    if (!pa)
        return false;
    if ((u64)slot * PTD_SLOT_BYTES + PTD_SLOT_BYTES > (u64)win_size)
        return false;
    *pa = base + (u64)slot * PTD_SLOT_BYTES;
    return true;
}

void ptd_meta_decode(u64 meta, struct ptd_meta *m)
{
    if (!m)
        return;
    m->ts = meta >> 10;
    m->flags = (u8)(meta & 3);
}

bool ptd_meta_applied(u64 meta)
{
    return (meta & 2) != 0;
}

u32 ptd_budget_mw(u64 value)
{
    u32 h = (u32)(value & 0xffff);
    u32 e = (h >> 10) & 0x1f, f = h & 0x3ff;
    u64 sig;
    int x;

    if (h & 0x8000)
        return 0;
    if (e == 31)
        return f ? 0 : 0xffffffffu;
    if (e) {
        sig = f | 0x400;
        x = (int)e - 25;
    } else {
        sig = f;
        x = -24;
    }
    sig *= 1000;
    return (u32)(x >= 0 ? sig << x : sig >> -x);
}

u32 ptd_tr_limit_q24(u64 value)
{
    u32 cap = (u32)((value >> 32) & 0xffffff) << 8;
    return PTD_Q24_ONE - cap;
}

bool ptd_tr_alt_reason(u64 value)
{
    return ((value >> 57) & 1) != 0;
}
