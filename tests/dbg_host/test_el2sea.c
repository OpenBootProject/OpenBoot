// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The synchronous external abort EL2 injects into the guest when it touches a real ANS or SART page: pure values. */
#include "dbg_test.h"
#include "el2_sea.h"

#define VBAR   0xfffff80000000000ULL
#define ELR    0xfffff80012345678ULL
#define FAR    0x41dcc0010ULL
#define SPSR_NZCV 0xa0000000ULL
#define EC(esr) (((esr) >> 26) & 0x3f)

TEST(sea_vector_offsets) {
    struct el2_sea s;

    el2_sea_compute(0x5, ELR, VBAR, FAR, false, &s); /* EL1h */
    CHECK_EQ(s.new_pc, VBAR + 0x200);
    CHECK_EQ(EC(s.esr_el1), 0x25);
    el2_sea_compute(0x4, ELR, VBAR, FAR, false, &s); /* EL1t */
    CHECK_EQ(s.new_pc, VBAR + 0x000);
    CHECK_EQ(EC(s.esr_el1), 0x25);
    el2_sea_compute(0x0, ELR, VBAR, FAR, false, &s); /* EL0t */
    CHECK_EQ(s.new_pc, VBAR + 0x400);
    CHECK_EQ(EC(s.esr_el1), 0x24);
}

TEST(sea_esr_fields) {
    struct el2_sea r, w;

    el2_sea_compute(0x5 | SPSR_NZCV, ELR, VBAR, FAR, false, &r);
    el2_sea_compute(0x5 | SPSR_NZCV, ELR, VBAR, FAR, true, &w);
    CHECK_EQ(r.esr_el1 & 0x3f, 0x10);        /* DFSC: synchronous external abort */
    CHECK_EQ(w.esr_el1 & 0x3f, 0x10);
    CHECK_EQ(r.esr_el1 & (1 << 6), 0);       /* WnR follows is_write */
    CHECK_EQ(w.esr_el1 & (1 << 6), 1 << 6);
    CHECK(r.esr_el1 & (1 << 25));            /* IL */
    CHECK_EQ(r.esr_el1 & ~(0x3fULL << 26) & ~(1ULL << 25) & ~0x3fULL, 0); /* nothing else set */
    CHECK_EQ(r.new_spsr, 0x3c5);             /* EL1h, DAIF all set */
    CHECK_EQ(r.spsr_el1, 0x5 | SPSR_NZCV);   /* the interrupted PSTATE, untouched */
    CHECK_EQ(r.elr_el1, ELR);
    CHECK_EQ(r.far_el1, FAR);
}
