// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Fake PSC words for the sequencer host tests (tests only). Three words at the PSC addresses;
 * any other address reads 0 and a write to it is only logged. After a write a word reads BUSY
 * for busy_reads reads. The logs record every read address and every write. */
#ifndef FAKE_PSC_H
#define FAKE_PSC_H

#include "cpuperf_psc.h"
#include "types.h"

#define FAKE_PSC_WORDS 3
#define FAKE_PSC_WLOG_MAX 64
#define FAKE_PSC_RLOG_MAX 256

struct fake_psc_word {
    u64 pa;
    u64 val;
    u32 busy_reads; /* reads that return BUSY after a write */
    u32 busy_left;
    s32 forced_low5; /* -1 off; else reads return [4:0] forced to this */
    bool mismatch;   /* a write does not change [4:0] */
};

struct fake_psc_wr {
    u64 pa, v;
};

struct fake_psc {
    struct fake_psc_word w[FAKE_PSC_WORDS];
    struct fake_psc_wr wlog[FAKE_PSC_WLOG_MAX];
    u32 nw;
    u64 rlog[FAKE_PSC_RLOG_MAX];
    u32 nr;
};

/* All three words idle with [4:0] = 6 (table index 4), no BUSY, no forcing. */
void fake_psc_init(struct fake_psc *f);
const struct psc_io *fake_psc_io(struct fake_psc *f);
struct fake_psc_word *fake_psc_word_at(struct fake_psc *f, u64 pa);
u32 fake_psc_reads_of(const struct fake_psc *f, u64 pa);
u32 fake_psc_writes_of(const struct fake_psc *f, u64 pa);

#endif
