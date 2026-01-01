/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The two key sources of the virtual keyboard: the service core's key ring (physical keys) and the debug core's inject ring.
 * Pure: no MMIO, no globals. The caller holds vx_lock. */

#ifndef VINPUT_H
#define VINPUT_H

#include "types.h"
#include "input_status.h"
#include "vinput_page.h"
#include "vkbd.h"

#define VINPUT_KEYS_PER_POLL 16
#define VINPUT_INJ_PER_POLL 32

struct vinput_src {
    const struct input_status *keys;
    u64 key_cursor;
    bool started;
};

/* keys may be NULL (no input core): then only the inject ring is read. Physical first (at most 16 key-ring records), then injected (at most 32 events); returns the events applied or dropped. */
u32 vinput_poll(struct vinput_src *src, struct vinput_page *pg, struct vkbd *k);

#endif
