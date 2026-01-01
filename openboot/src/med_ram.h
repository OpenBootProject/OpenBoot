/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef MED_RAM_H
#define MED_RAM_H

#include "nvme_med.h"
#include "types.h"

/* The guest RAM ranges the mediator checks every guest DMA against. nvme_med_init keeps the pointer it is given (m->cfg = *c), so the ranges
 * must live as long as the mediator: el2_nvme_med_prepare copies them here, it never hands the mediator its caller's memory. */
#define MED_RAM_MAX 4u
struct med_ram_store {
    struct med_range r[MED_RAM_MAX];
    u32 n;
};

/* Copies n ranges (1..MED_RAM_MAX); false and an empty store otherwise. */
bool med_ram_store_set(struct med_ram_store *s, const struct med_range *src, u32 n);

#endif
