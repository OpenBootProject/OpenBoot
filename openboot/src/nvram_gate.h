/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The one-user gate of the NOR (commit_busy in bootmac.c). Two cores must never build or commit the same bank, nor read it across a commit: bank_buf,
 * new_bank, the latch statics and the QSPI controller are shared. The commit (nvram_commit), `monitor nvram` and `bootvol` all hold it. A second user
 * is refused at once and never waited for: the caller reports a stop, nothing is written, and the first user finishes alone. */

#ifndef NVRAM_GATE_H
#define NVRAM_GATE_H

#include "stdbool.h"
#include "types.h"

/* true: the caller is now the only writer and must call nvram_gate_leave() on every path out. false: another core is writing. */
static inline bool nvram_gate_enter(u32 *busy)
{
    return !__atomic_exchange_n(busy, 1, __ATOMIC_ACQUIRE);
}

static inline void nvram_gate_leave(u32 *busy)
{
    __atomic_store_n(busy, 0, __ATOMIC_RELEASE);
}

#endif
