/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "dockch_diag_core.h"
#include <stdio.h>
#include <string.h>

u32 dockch_diag_avail(const struct dockch_diag *d)
{
    u32 n = d->reg402c & 0xffff;

    return n ? n : d->reg4018 & 0x7f;
}

int dockch_diag_format(char *buf, size_t n, const struct dockch_diag *d)
{
    return snprintf(buf, n, "dockch: rx avail=%u (0x4018=0x%x 0x402c=0x%x) bytes=%u tx=%u free=0x%x passes=%u busy=%u lost=%u lock=%u last=%08x%08x", dockch_diag_avail(d),
                    (unsigned)d->reg4018, (unsigned)d->reg402c, (unsigned)d->rx, (unsigned)d->tx, (unsigned)(d->tx_free & 0xfff), (unsigned)d->passes, (unsigned)d->busy,
                    (unsigned)d->lost, (unsigned)d->lock, (unsigned)(d->last >> 32), (unsigned)d->last);
}

bool dockch_diag_due(const struct dockch_diag *prev, const struct dockch_diag *cur, bool verbose)
{
    if (verbose || cur->lost != prev->lost || cur->busy != prev->busy)
        return true;
    return dockch_diag_avail(prev) && dockch_diag_avail(cur) && cur->rx == prev->rx;
}

static int hexv(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

int dockch_diag_format_pkt(char *buf, size_t n, u32 len, bool ok, const char *body31)
{
    char cmd[40];
    size_t o = 0;
    const char *b = body31;

    if (!strncmp(b, "qRcmd,", 6)) {
        for (b += 6; hexv(b[0]) >= 0 && hexv(b[1]) >= 0 && o < sizeof cmd - 1; b += 2) {
            char c = (char)(hexv(b[0]) << 4 | hexv(b[1]));

            cmd[o++] = c >= 0x20 && c < 0x7f ? c : '.';
        }
    } else {
        for (; *b && o < sizeof cmd - 1; b++)
            cmd[o++] = *b >= 0x20 && *b < 0x7f ? *b : '.';
    }
    cmd[o] = 0;
    return snprintf(buf, n, "dockch: rsp got %u bytes, checksum %s, cmd=%s", (unsigned)len, ok ? "ok" : "bad", cmd);
}

int dockch_diag_format_trace(char *buf, size_t n, const u32 *raw, const u16 *cnt, u32 ring, u32 from, u32 to)
{
    int o = snprintf(buf, n, "dockch: rxtrace #%u..#%u:", (unsigned)from, (unsigned)(to - 1));

    for (u32 i = from; i < to && i - from < 16 && o > 0 && (size_t)o < n; i++)
        o += snprintf(buf + o, n - (size_t)o, " %x/%x", (unsigned)raw[i % ring], (unsigned)cnt[i % ring]);
    return o;
}

bool dockch_tx_admit(struct dockch_tx *t, u32 (*tx_free)(void), u64 (*ticks)(void), u64 budget)
{
    u64 start;

    if (tx_free()) {
        t->stuck = false;
        return true;
    }
    if (!t->stuck) {
        start = ticks();
        while (ticks() - start < budget) {
            if (tx_free())
                return true;
        }
        if (tx_free())
            return true;
        t->stuck = true;
    }
    t->drops++;
    return false;
}
