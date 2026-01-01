/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * DBG_INLINE guard backend (DC-2): the dbg_guard.h API on the main core's own exception guard.
 * exception.c skips a faulting access silently and counts it in exc_count; there is no debug core
 * to restart and no SError latch of its own.
 */

#include "dbg/dbg_guard.h"
#include "dbg/dbg_hw.h"
#include "exception.h"

/* One access, then the barriers that make a fault it raises land inside the guard window. */
static int guarded_load(u64 addr, u32 width, u64 *val)
{
    enum exc_guard_t saved = exc_guard;
    int before = exc_count;
    u64 v;

    exc_guard = GUARD_SKIP | GUARD_SILENT;
    switch (width) {
        case 1:
            v = read8(addr);
            break;
        case 2:
            v = read16(addr);
            break;
        case 4:
            v = read32(addr);
            break;
        default:
            v = read64(addr);
            break;
    }
    dbg_dsb();
    sysop("isb");
    exc_guard = saved;
    if (exc_count != before)
        return DBG_EFAULT;
    *val = v;
    return DBG_OK;
}

static int guarded_store(u64 addr, u32 width, u64 v)
{
    enum exc_guard_t saved = exc_guard;
    int before = exc_count;

    exc_guard = GUARD_SKIP | GUARD_SILENT;
    switch (width) {
        case 1:
            write8(addr, v);
            break;
        case 2:
            write16(addr, v);
            break;
        case 4:
            write32(addr, v);
            break;
        default:
            write64(addr, v);
            break;
    }
    dbg_dsb();
    sysop("isb");
    exc_guard = saved;
    return exc_count != before ? DBG_EFAULT : DBG_OK;
}

#include "dbg/dbg_guard_access.h"

bool dbg_serror_pending(void)
{
    return false;
}

u64 dbg_guard_last_esr(void)
{
    return 0;
}
