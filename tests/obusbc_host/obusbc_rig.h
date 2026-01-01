// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The rig of the obusbc host tests: a sparse register file per window, a log of the first 512 operations, a delay accumulator and a
 * switch for "this bit never clears". DCTL.CSFTRST self-clears when written, as a finished soft reset would. */
#ifndef OBUSBC_RIG_H
#define OBUSBC_RIG_H

#include "dbg_test.h"
#include "obusbc.h"

#define RIG_LOG 512u
#define RIG_REGS 256u

enum rig_kind { RIG_RD, RIG_WR };
struct rig_op {
    enum rig_kind kind;
    enum obusbc_win win;
    u32 off, val;
};
struct rig_reg {
    enum obusbc_win win;
    u32 off, val;
};
struct rig {
    struct rig_reg reg[RIG_REGS];
    u32 nreg;
    struct rig_op log[RIG_LOG];
    u32 nlog;      /* entries kept, at most RIG_LOG */
    u32 nwr;       /* every write, kept or not */
    u32 xhci_hits; /* every read or write of dwc3 below OBUSBC_DWC3_GLOBAL_BASE */
    u64 delay_us;
    int stuck;     /* reads of stuck_win/stuck_off always show stuck_mask */
    enum obusbc_win stuck_win;
    u32 stuck_off, stuck_mask;
};

void rig_init(struct rig *);
struct obusbc_os rig_os(struct rig *);
u32 rig_peek(const struct rig *, enum obusbc_win, u32 off);
void rig_poke(struct rig *, enum obusbc_win, u32 off, u32 val);
void rig_stick(struct rig *, enum obusbc_win, u32 off, u32 mask);
int rig_same_regs(const struct rig *, const struct rig *); /* every register of either file has the same value in the other */

#endif
