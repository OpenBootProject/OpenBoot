/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The synchronous external abort EL2 gives the guest when it touches a page that stage 2 no longer maps
 * (the real ANS and SART pages under NVME_MED). Pure: the registers the abort would have left, as values.
 */

#ifndef EL2_SEA_H
#define EL2_SEA_H

#include "types.h"

struct el2_sea {
    u64 esr_el1, far_el1, elr_el1, spsr_el1, new_pc, new_spsr;
};

/*
 * spsr and elr are the guest's SPSR_EL2 and ELR_EL2 at the abort, vbar its VBAR_EL1. The vector is EL1t +0x000, EL1h +0x200, EL0
 * +0x400 (synchronous). ESR_EL1: EC 0x25 from EL1 or 0x24 from EL0, IL 1, ISS DFSC 0x10 (synchronous external abort), WnR is_write.
 * new_spsr is EL1h with DAIF all set; spsr_el1 = spsr, elr_el1 = elr, far_el1 = far.
 */
void el2_sea_compute(u64 spsr, u64 elr, u64 vbar, u64 far, bool is_write, struct el2_sea *out);

#endif
