/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "med_ram.h"
#include "string.h"

bool med_ram_store_set(struct med_ram_store *s, const struct med_range *src, u32 n)
{
    s->n = 0;
    if (!n || n > MED_RAM_MAX)
        return false;
    memcpy(s->r, src, n * sizeof(struct med_range));
    s->n = n;
    return true;
}
