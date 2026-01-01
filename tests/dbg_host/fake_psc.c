// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "fake_psc.h"
#include <string.h>

static const u64 pas[FAKE_PSC_WORDS] = {0x210e20020ULL, 0x211e20020ULL, 0x212e20020ULL};

void fake_psc_init(struct fake_psc *f)
{
    memset(f, 0, sizeof(*f));
    for (int i = 0; i < FAKE_PSC_WORDS; i++) {
        f->w[i].pa = pas[i];
        f->w[i].val = 6;
        f->w[i].forced_low5 = -1;
    }
}

struct fake_psc_word *fake_psc_word_at(struct fake_psc *f, u64 pa)
{
    for (int i = 0; i < FAKE_PSC_WORDS; i++)
        if (f->w[i].pa == pa)
            return &f->w[i];
    return NULL;
}

static u64 f_rd64(void *ctx, u64 pa)
{
    struct fake_psc *f = ctx;
    if (f->nr < FAKE_PSC_RLOG_MAX)
        f->rlog[f->nr] = pa;
    f->nr++;
    struct fake_psc_word *w = fake_psc_word_at(f, pa);
    if (!w)
        return 0;
    u64 v = w->val;
    if (w->forced_low5 >= 0)
        v = (v & ~PSC_IDX) | ((u64)w->forced_low5 & PSC_IDX);
    if (w->busy_left) {
        w->busy_left--;
        v |= PSC_BUSY;
    }
    return v;
}

static int f_wr64(void *ctx, u64 pa, u64 v)
{
    struct fake_psc *f = ctx;
    if (f->nw < FAKE_PSC_WLOG_MAX) {
        f->wlog[f->nw].pa = pa;
        f->wlog[f->nw].v = v;
    }
    f->nw++;
    struct fake_psc_word *w = fake_psc_word_at(f, pa);
    if (w) {
        if (w->mismatch)
            v = (v & ~PSC_IDX) | (w->val & PSC_IDX);
        w->val = v;
        w->busy_left = w->busy_reads;
    }
    return 0;
}

const struct psc_io *fake_psc_io(struct fake_psc *f)
{
    static struct psc_io io;
    io.rd64 = f_rd64;
    io.wr64 = f_wr64;
    io.ctx = f;
    return &io;
}

u32 fake_psc_reads_of(const struct fake_psc *f, u64 pa)
{
    u32 n = 0;
    for (u32 i = 0; i < f->nr && i < FAKE_PSC_RLOG_MAX; i++)
        n += f->rlog[i] == pa;
    return n;
}

u32 fake_psc_writes_of(const struct fake_psc *f, u64 pa)
{
    u32 n = 0;
    for (u32 i = 0; i < f->nw && i < FAKE_PSC_WLOG_MAX; i++)
        n += f->wlog[i].pa == pa;
    return n;
}
