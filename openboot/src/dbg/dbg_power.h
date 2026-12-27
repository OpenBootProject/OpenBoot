/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* `monitor power` (SMC_TELEM=1 images): one line with the power source, the battery, system power, the hottest GPU and CPU sensor and the fans, from the
 * telemetry page the sampler fills (smc_telem.h), and the thermal guard's temperature from the cpuperf status page. Read-only: guarded reads of the two
 * pages. It never talks to the SMC, so it adds no engine user and no traffic next to the guard and the fans. */
#ifndef DBG_POWER_H
#define DBG_POWER_H

#include "cpuperf_status.h"
#include "floor_lease.h"
#include "smc_telem.h"
#include "types.h"

/* The line for page p at now_ms (the clock of p->ts_ms). guard and floor may be NULL: their fields print '?'. A value that is not valid, or a page older than
 * SMCT_STALE_MS, prints '?', never 0. The ages are those of the oldest key behind the values of their group. Returns the length; NUL terminated, never longer than cap - 1. */
size_t dbg_power_format(const struct smct_page *p, const struct cpuperf_status *guard, const struct floor_lease *floor, u64 now_ms, char *buf, size_t cap);
/* Copies the page at `addr` under its seqlock into *scratch, the guard's page at guard_addr and the clock-floor lease at floor_addr
 * (0: none), and formats. 0, an unreadable page or
 * one that never settles prints one line that says so. */
size_t dbg_power_show(u64 addr, u64 guard_addr, u64 floor_addr, u64 now_ms, struct smct_page *scratch, struct cpuperf_status *gscratch, char *buf, size_t cap);

#endif
