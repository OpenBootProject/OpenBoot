/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Main-core code, like dbg_main.c: it reads through exc_guard, so the boundary check exempts it. */

#include "dbg/dbg_sysregs.h"
#include <stdarg.h>
#include "dbg/dbg_util.h"
#include "exception.h"

static u32 __attribute__((format(printf, 4, 5)))
put(char *buf, u32 max, u32 len, const char *fmt, ...)
{
    u32 left = max - len;
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = dbg_vsnprintf(buf + len, left, fmt, ap);
    va_end(ap);
    return len + ((u32)n < left ? (u32)n : left - 1);
}

bool dbg_sysreg_read_guarded(u64 (*read)(void), u64 *val)
{
    enum exc_guard_t saved = exc_guard;
    int before = exc_count;
    u64 v;

    exc_guard = GUARD_SKIP | GUARD_SILENT;
    v = read();
    exc_guard = saved;
    if (exc_count != before)
        return false;
    *val = v;
    return true;
}

u32 dbg_sysregs_format(char *buf, u32 max, const struct dbg_sysreg *t, u32 n)
{
    u32 len = 0;

    buf[0] = 0;
    for (u32 i = 0; i < n && len + 1 < max; i++) {
        u64 v;

        len = put(buf, max, len, "%s%s %s", i ? "\n" : "", t[i].name, t[i].enc);
        if (!dbg_sysreg_read_guarded(t[i].read, &v)) {
            len = put(buf, max, len, " UNDEF");
            continue;
        }
        len = put(buf, max, len, " 0x%016lx", v);
        for (u32 f = 0; f < 2 && t[i].field[f].name; f++) {
            const struct dbg_sysreg_field *fd = &t[i].field[f];

            len = put(buf, max, len, " %s=%lu", fd->name, (v >> fd->lsb) & (((u64)1 << fd->width) - 1));
        }
    }
    return len;
}
