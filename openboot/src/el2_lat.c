/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "el2_lat.h"

struct el2_lat_row el2_lat_rows[EL2_LAT_ROWS]; /* row i: cpu index i, the last row (EL2_LAT_HELPER_ROW) is the launch helper */

u32 el2_lat_bucket(u64 us)
{
    if (us <= 10)
        return 0;
    if (us <= 50)
        return 1;
    if (us <= 200)
        return 2;
    if (us <= 1000)
        return 3;
    return 4;
}

void el2_lat_note(struct el2_lat *l, u64 us)
{
    volatile struct el2_lat *v = l;

    v->n++;
    v->sum_us += us;
    if (us > v->max_us)
        v->max_us = us;
    v->hist[el2_lat_bucket(us)]++;
}
