/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tsens_t6050.h. Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC / thermal zone with
 * EL2-backed registers), later a native Windows driver. This module only describes and decodes words that a read-only probe
 * already read. Pure: types.h only, no clock, no MMIO, no printf, no floating point (plan Task BU3-1). */
#ifndef TSENS_T6050_H
#define TSENS_T6050_H

#include "types.h"

#define TSENS_NCLUSTER     3u
#define TSENS_NSUB         3u
#define TSENS_NIDX         12u     /* largest per-sub count in the PMP cfg tables (PACC sub 0, verdict-r3 1.2) */
#define TSENS_NSITES       63u     /* ADT temp-sensor ids 7..69 (ADT L5782; handles 15, 13, 14) */
#define TSENS_SUB_STRIDE   0x8000u /* PROVEN: PMP region records of class 0x10649b0 (vt.py 0x10649b0) */
#define TSENS_SAMPLE_OFF   0x4000u /* PROVEN: driver +0x28 = PMP 0x1012908 `add w9,w9,#0x4,lsl #12` */
#define TSENS_ALARM_OFF    0x1008u /* PROVEN: driver +0x58 0x10129e8 (write) / +0x70 0x1012a6c (read) */
#define TSENS_IDX_STRIDE   0x200u  /* PROVEN: `lsl w9,w1,#9` in the same methods */
enum { TSENS_MACC0 = 0, TSENS_MACC1 = 1, TSENS_PACC = 2 };
/* PROVEN: PMP static device records 0x1065640 / 0x10656d8 / 0x1065770 (cfg MACC0 / MACC1 / PACC, PMPFW/0104fb74 L1272, L1433,
 * L2287) and ADT cpus: cluster 0 = cpu0-5 'M', 1 = cpu6-11 'M', 2 = cpu12-17 'P'. */
extern const u64 tsens_cluster_base[TSENS_NCLUSTER]; /* {0x210ee0000, 0x211ee0000, 0x212ee0000} */

struct tsens_site {
    u8 cluster;   /* TSENS_MACC0 / TSENS_MACC1 / TSENS_PACC */
    u8 sub;       /* 0..2 = ADT temp-sensor row word 3 */
    u8 idx;       /* 0..11 = ADT row word 4 */
    u8 adt_id;    /* ADT row word 0 */
    u16 cal64;    /* (w6 + w7) >> 10 of the ADT row, the PMP's calibration (vendor function, ETEXT 0x110336c) */
    u16 ptd_bit;  /* B of the PMP cfg entry: sub base + 0x10 * idx (static cfg 0x10700e0 / 0x106f320 / 0x106f990) */
    char name[8]; /* ADT row name, e.g. "Tp00ci" */
};
extern const struct tsens_site tsens_sites[TSENS_NSITES]; /* ADT id order 7..69 */

/* The nine sites read on hardware without a fault: `hwprobe tsens` of runs b-hwprobe-1, -2, -3 and b-r4b-2 (hw-run-b-hwprobe-1.md:72-80,
 * hw-run-b-r4b-1.md:83-91): PACC (0,0), MACC0 (0,0), MACC1 (0,0), PACC (1,3), PACC (2,0), MACC0 (1,3), MACC0 (2,0), MACC1 (1,3), MACC1 (2,0)
 * as (sub, idx). Every other site is UNREAD on hardware (U-B45) and may hang the bus. */
bool tsens_site_proven(u32 cluster, u32 sub, u32 idx);

struct tsens_sample { bool valid; s32 t64; }; /* t64 in 1/64 C (unit INFERRED: PMP scale 0.015625, PMPFW/01005290 L119) */

/* false (pa untouched) when pa NULL, cluster >= 3, sub >= 3 or idx >= 12; else base + 0x8000*sub + 0x4000 + 0x200*idx */
bool tsens_sample_pa(u32 cluster, u32 sub, u32 idx, u64 *pa);
/* same checks; base + 0x8000*sub + 0x1008 + 0x200*idx */
bool tsens_alarm_pa(u32 cluster, u32 sub, u32 idx, u64 *pa);
/* valid = bit 31; t64 = bits 14:0 sign-extended (bit 14 sign); bits 30:15 ignored (PMP 0x1012908 keeps only 14:0 and 31). */
void tsens_decode(u32 raw, struct tsens_sample *s);
/* PTD form: valid = bit 15; t64 = bits 14:0 sign-extended (PMPFW/01035044 L248-L250, 01005290 L92-L93). */
void tsens_decode_field(u16 field, struct tsens_sample *s);
s32 tsens_t64_to_mc(s32 t64);           /* (t64 * 125) / 8, C division (truncates toward zero) */
s32 tsens_cal_mc(s32 t64, u16 cal64);   /* tsens_t64_to_mc(t64 + cal64); no 15-bit wrap (the PMP wraps; we do not) */
u16 tsens_ptd_field(u64 word, u16 ptd_bit); /* (u16)(word >> (ptd_bit & 63)); W = 16 for every cluster site */
/* ptd_bit >> 6: entry index relative to the run-time range base R (UNRESOLVED: R is not known statically) */
u32 tsens_ptd_entry(u16 ptd_bit);
/* Max of tsens_cal_mc over the valid samples. false (outputs untouched) when raw, cal64, max_mc or nvalid is NULL, n == 0, or
 * no sample is valid; else *max_mc = the maximum, *nvalid = the count of valid samples. */
bool tsens_max_cal_mc(const u32 *raw, const u16 *cal64, u32 n, s32 *max_mc, u32 *nvalid);

#endif
