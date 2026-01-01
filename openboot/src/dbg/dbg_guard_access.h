/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The width rule and the access loops of the dbg_guard.h API, shared by the two target backends
 * (dbg_core.c and dbg_inline.c); each backend supplies only the single guarded access. Define
 *     static int guarded_load(u64 addr, u32 width, u64 *val);
 *     static int guarded_store(u64 addr, u32 width, u64 val);
 * before including this file, each one access of exactly that width returning DBG_EFAULT if it
 * faults. This file defines dbg_mem_read/write and dbg_mmio_read/write, so include it once.
 */

#ifndef DBG_GUARD_ACCESS_H
#define DBG_GUARD_ACCESS_H

#include "dbg/dbg_guard.h"

/* The widest of 8/4/2/1 that is aligned and fits. */
static u32 access_width(u64 addr, u32 left)
{
    u32 w = 8;

    while (w > 1 && ((addr & (w - 1)) || left < w))
        w >>= 1;
    return w;
}

static bool valid_width(u32 width)
{
    return width == 1 || width == 2 || width == 4 || width == 8;
}

int dbg_mem_read(u64 addr, void *dst, u32 len)
{
    u8 *d = dst;

    while (len) {
        u32 w = access_width(addr, len);
        u64 v;

        if (guarded_load(addr, w, &v))
            return DBG_EFAULT;
        for (u32 i = 0; i < w; i++)
            d[i] = v >> (8 * i);
        addr += w;
        d += w;
        len -= w;
    }
    return DBG_OK;
}

int dbg_mem_write(u64 addr, const void *src, u32 len)
{
    const u8 *s = src;

    while (len) {
        u32 w = access_width(addr, len);
        u64 v = 0;

        for (u32 i = 0; i < w; i++)
            v |= (u64)s[i] << (8 * i);
        if (guarded_store(addr, w, v))
            return DBG_EFAULT;
        addr += w;
        s += w;
        len -= w;
    }
    return DBG_OK;
}

int dbg_mmio_read(u64 addr, u32 width, u64 *val)
{
    if (!valid_width(width))
        return DBG_EFAULT;
    return guarded_load(addr, width, val);
}

int dbg_mmio_write(u64 addr, u32 width, u64 val)
{
    if (!valid_width(width))
        return DBG_EFAULT;
    return guarded_store(addr, width, val);
}

#endif
