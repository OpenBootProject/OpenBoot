/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef MCC_H
#define MCC_H

#include "types.h"

#define MCC_CARVEOUT_MAX 12 /* TZ regions, their guard bands (the M5 Pro lists 3 + 3) */

struct mcc_carveout {
    u64 base;
    u64 size;
    bool band; /* a guard band below a TZ region, not the TZ region itself */
};

extern size_t mcc_carveout_count;
extern struct mcc_carveout mcc_carveouts[];

int mcc_init(void);
int mcc_unmap_carveouts(bool deny, bool bands);
int mcc_enable_cache(void);

#endif
