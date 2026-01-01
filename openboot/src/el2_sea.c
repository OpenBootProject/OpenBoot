/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "el2_sea.h"
#include "arm_cpu_regs.h"

#define DFSC_SYNC_EXTERNAL 0x10

void el2_sea_compute(u64 spsr, u64 elr, u64 vbar, u64 far, bool is_write, struct el2_sea *out)
{
    u64 ec, off;

    switch (spsr & SPSR_M_EL) {
    case SPSR_M_EL1T:
        ec = ESR_EC_DABORT;
        off = 0x000;
        break;
    case SPSR_M_EL1H:
        ec = ESR_EC_DABORT;
        off = 0x200;
        break;
    default:
        ec = ESR_EC_DABORT_LOWER;
        off = 0x400;
        break;
    }
    out->esr_el1 = FIELD_PREP(ESR_EC, ec) | ESR_IL | (is_write ? ESR_ISS_DABORT_WnR : 0) | DFSC_SYNC_EXTERNAL;
    out->far_el1 = far;
    out->elr_el1 = elr;
    out->spsr_el1 = spsr;
    out->new_pc = vbar + off;
    out->new_spsr = SPSR_D | SPSR_A | SPSR_I | SPSR_F | SPSR_M_EL1H;
}
