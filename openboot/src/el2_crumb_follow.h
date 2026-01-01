/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* CRUMB_FOLLOW=1 (test builds, M1 hang hunt; a build flag, no monitor command: the debug core's link boundary (check_boundary.sh) keeps it away from EL2 code): while the guest runs, every ~50 ms the EL2 tick copies the new records of the agxkmd breadcrumb page (the reserved range's
 * page at +0x4000, the page `hwprobe agxlog` reads) into the lifeline ring, which the console path carries to the host log. The last records before a whole-machine death
 * therefore survive in the console log. Read-only towards the guest: plain loads of a page the EL2 map reads, one claimant at a time, a try-lock on the console, no waiting.
 * Exit path: a build without CRUMB_FOLLOW. */
#ifndef EL2_CRUMB_FOLLOW_H
#define EL2_CRUMB_FOLLOW_H

#include "types.h"

/* the tick's call: now_ms from the counter */
void el2_crumb_follow_tick(u64 now_ms);
/* every record still unprinted, now (a guest that is stopping: the reset hold, a fatal); waits for the console lock a bounded time */
void el2_crumb_follow_flush(void);
#endif
