// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* cpuperf_psc.c: PSC sequencer (design D§5.4.1, ). See cpuperf_psc.h. */
#include "cpuperf_psc.h"

bool psc_addr_allowed(u64 pa)
{
    return pa == 0x210e20020ULL || pa == 0x211e20020ULL || pa == 0x212e20020ULL;
}

u64 psc_compose(u64 cur, u8 idx)
{
    return (cur & ~PSC_IDX) | (((u64)idx + 2) & PSC_IDX) | PSC_SET;
}

enum psc_rc psc_begin(const struct psc_io *io, const struct psc_cluster *c, u8 idx, u64 *cur_out)
{
    if (!io || !io->rd64 || !io->wr64 || !c || !psc_addr_allowed(c->pa))
        return PSC_REFUSED;
    u64 cur = io->rd64(io->ctx, c->pa);
    if (cur_out)
        *cur_out = cur;
    if (cur & (PSC_BUSY | PSC_APSC_PND))
        return PSC_BUSY_NOW;
    if (c->nstates == 0 || c->nstates > PSC_MAX_STATES || idx >= c->nstates)
        return PSC_RANGE;
    u64 low = cur & PSC_IDX;
    if (low < 2 || low > (u64)c->nstates + 1)
        return PSC_CONVENTION;
    if (low == (u64)idx + 2)
        return PSC_NOOP;
    if (io->wr64(io->ctx, c->pa, psc_compose(cur, idx)) < 0)
        return PSC_REFUSED;
    return PSC_WRITTEN;
}

enum psc_rc psc_check(const struct psc_io *io, const struct psc_cluster *c, u8 idx)
{
    if (!io || !io->rd64 || !c || !psc_addr_allowed(c->pa))
        return PSC_REFUSED;
    u64 cur = io->rd64(io->ctx, c->pa);
    if (cur & PSC_BUSY)
        return PSC_PENDING;
    if ((cur & PSC_IDX) == (u64)idx + 2)
        return PSC_DONE;
    return PSC_MISMATCH;
}

int psc_dry_wr64(void *ctx, u64 pa, u64 v)
{
    struct psc_dry *d = ctx;
    if (d) {
        if (d->would_write != 0xffffffffu)
            d->would_write++;
        d->last_pa = pa;
        d->last_val = v;
    }
    return -1;
}
