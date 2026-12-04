/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Stage-1 PMGR power rows of the T6050 apcie0 bring-up (stream D, plan WU5-15). Pure: no MMIO, no
 * platform calls, no globals. The planner turns the apcie0 clock-gates ids and the PMGR device records
 * into the ordered row list of the plan; the executor (plan WU5-16) reads each word through
 * guarded io and applies the per-word rule at run time. Row order: every record met in the four-slot v2
 * post-order parent walk (through no_ps records too, unk-R6-Q1-r6 (3): _updateDeviceStatus 0x2b84c-0x2b870)
 * is an APCIE_PS_CHECK_ON row first, then the APCIE_PS_ON writes: gate indices 2, 6, 8, 9 (3, 4 only when
 * GE is not harvested and the record has a PS word), then the AUS5 indices 15, 17, 11.
 * Facts: the plan (records, v2 parent slots, addresses), 3.1 (ApplePMGR _setPSLevel 0x28b5c-0x28c00,
 * PROVEN). */
#ifndef APCIE_T6050_PS_H
#define APCIE_T6050_PS_H

#include "types.h"
#include "apcie_t6050_params.h"

#define APCIE_PS_WAIT_US 8000u /* ApplePMGR 0x2ee00 ticks at 24 MHz [PROVEN PMGRK 0x28be4-0x28be8] */

/* One PMGR device record as the v2 layout decodes it. Firmware fills this with pmgr_ps_info_id (by id:
 * APCIE_PHY_SW names records 156 and 572); host tests build it from fixture literals. ps_addr == 0 means
 * the record has no PS word (flag 0x10 no_ps): such a record gets no row, but its parent slots are still
 * walked. */
struct apcie_ps_rec {
    u16 id;
    u8 flags; /* PMGR record byte 0; 0x10 = no_ps */
    u8 _pad;
    u16 parents[4]; /* v2 u16 slots at record +4, +6, +8, +0xa; 0 = none */
    u64 ps_addr;    /* CPU address of the PS word; 0 = none */
};

enum apcie_ps_op { APCIE_PS_CHECK_ON, APCIE_PS_ON };

struct apcie_ps_row {
    enum apcie_ps_op op;
    u16 id;
    u16 _pad;
    u64 ps_addr;
};

enum ps_act { PS_SKIP, PS_STOP, PS_WRITE_A_B, PS_WRITE_B };

/* ApplePMGR's per-word rule (the plan R-a..R-d, _setPSLevel with target 0xf). Pure.
 * ACTUAL = TARGET = 0xf and bits 30/10 clear -> PS_SKIP: an on domain is never rewritten.
 * R-b: bit 28 set and TARGET != 0xf -> PS_STOP: no PROVEN sequence (ApplePMGR panics here).
 * R-c: bit 28 set and TARGET = 0xf -> PS_WRITE_A_B with *a = w & 0xeffffcff and *b = (*a & 0xfffffcf0) | 0xf.
 * R-d: bit 28 clear -> PS_WRITE_B with *b = (w & 0xfffffcf0) | 0xf.
 * *a and *b are written only by the actions that define them. */
enum ps_act apcie_ps_next(u32 w, u32 *a, u32 *b);

/* Build the stage-1 row list. p gives the apcie0 clock-gates words (PMGR_DEVICE_ID in the low 16 bits; the
 * M5 is one die) and ge_present; recs/n is the record table. Checks come first in first-met walk order,
 * then the writes: gate indices 2, 6, 8, 9 (3, 4 only when ge_present is false and the record has a PS
 * word), then the AUS5 indices 15, 17, 11; a named index whose record has no PS word is skipped. Every
 * other id met in the four-slot post-order parent walk becomes an APCIE_PS_CHECK_ON row. Returns the row
 * count, or a negative code: -1 NULL argument, -2 a gate id at a named write index has no record, -3 an
 * id met in the parent walk has no record, -4 rows capacity (max), -5 the parent walk exceeded its depth
 * bound (a cyclic fixture). */
int apcie_t6050_ps_rows(const struct apcie_t6050_params *p, const struct apcie_ps_rec *recs, u32 n,
                        struct apcie_ps_row *rows, u32 max);

#endif
