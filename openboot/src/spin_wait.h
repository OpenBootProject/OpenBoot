/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* A bounded wait for a shared word to change, with the clock passed in so that a host test can drive it. */

#ifndef SPIN_WAIT_H
#define SPIN_WAIT_H

#include "types.h"

/* True as soon as *word != old; false once now() - start > timeout_ticks, start being the first now(). The word is read before the
 * clock in every round, so a change that comes with the last tick still counts. */
static inline bool spin_wait_change(const volatile u64 *word, u64 old, u64 timeout_ticks, u64 (*now)(void))
{
    u64 start = now();

    for (;;) {
        if (*word != old)
            return true;
        if (now() - start > timeout_ticks)
            return false;
    }
}

#endif
