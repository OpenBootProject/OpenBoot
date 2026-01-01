/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* ptd_decode.h. Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed
 * registers), later a native Windows driver. This module only decodes words that a read-only probe already read.
 * Pure: types.h only, no clock, no MMIO, no printf, no floating point (plan Task BU2-1, D§18 W2-W4). */
#ifndef PTD_DECODE_H
#define PTD_DECODE_H

#include "types.h"

#define PTD_SLOT_BYTES     16u
#define PTD_PMGR_DB_BASE   0x284240000ULL /* PROVEN: AppleT6050PMGR::initRegMaps L23 RegMap 8 = /arm-io/pmgr reg[7]
                                             (ADT L5257); ApplePMGRNub::_readPTD kext code L26-32 reads
                                             RegMap 8 + (idx << 4), value at +0, meta at +8 (D§16 V6, D§18 W4) */
#define PTD_PMGR_DB_SIZE   0x4000u        /* PROVEN: /arm-io/mcc reg[2] size, pmp_ptd_db_reg_idx = 2 (ADT L4400, L4415) */
#define PTD_AON_DASH_BASE  0x28cdc0000ULL /* PROVEN: /arm-io/aon-ptd reg[0] 0x8cdc0000 + /arm-io parent 0x200000000
                                             (ADT L6162; IOREG L8263 address 10953162752); window 0, never read by probes */
#define PTD_AON_PEEK_BASE  0x28cde0000ULL /* PROVEN: reg[3]; ApplePTD::_ptdRead(.., true) uses this+0x110 = window 3 */
#define PTD_AON_WIN_SIZE   0x4000u        /* PROVEN: reg sizes 0x4000 (ADT L6162) */
#define PTD_Q24_ONE        0x1000000u     /* fixed_t<24> 1.0 (CLPC <kext address>) */

struct ptd_meta {
    u64 ts;   /* meta >> 10; unit UNRESOLVED */
    u8 flags; /* meta & 3 */
};
/* ts/flags: PROVEN, CLPC clientGetDashboard kext code L177/L182 and PMGR _readPTD L30-32. */

/* false (pa untouched) when pa is NULL or 16 * slot + 16 > win_size; else *pa = base + 16 * slot. */
bool ptd_slot_pa(u64 base, u32 win_size, u32 slot, u64 *pa);
void ptd_meta_decode(u64 meta, struct ptd_meta *m); /* m NULL: no-op */
bool ptd_meta_applied(u64 meta); /* bit 1: PROVEN, tbnz w21, #1 at CLPC <kext address> */
/* D§18 W2: binary16 in bits 15:0, upper bits ignored; sign set -> 0; exp 31 and mantissa 0 -> 0xffffffff; NaN -> 0;
 * else floor(sig * 1000 * 2^x). PROVEN: CLPC powerBudgetUpdate <kext address> fmov, ...998 fcvt s8, h0, ...a0c
 * 1000.0f, ...a18 fcvtzu. Unit W INFERRED-high. */
u32 ptd_budget_mw(u64 value);
/* (u32)(PTD_Q24_ONE - (((value >> 32) & 0xffffff) << 8)), 32-bit wrap kept as CLPC computes it (sub w2, w17, w9 at
 * CLPC <kext address>). PROVEN encoding; what the cap means physically is UNRESOLVED U-B20. */
u32 ptd_tr_limit_q24(u64 value);
bool ptd_tr_alt_reason(u64 value); /* bit 57 (tst w8, #2 after lsr #56 at CLPC <kext address>) */

#endif
