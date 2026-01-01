/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* PSC sequencer: compose, begin and check of one cluster p-state request, with an address
 * allowlist and a dry-run store (design D§5.4.1). Pure: types.h only, no clock, no MMIO of its
 * own (the caller passes rd64/wr64), no printf, no floating point.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with
 * EL2-backed registers), later a native Windows driver.
 *
 * PSC words 0x210e20020 / 0x211e20020 / 0x212e20020 and the bit positions [4:0] = idx + 2, 7, 23,
 * 25, 31 are PROVEN for the code path (design D§2 F1-F2); bit 23 is the APSC disable bit (PROVEN:
 * AppleT6050PMGR enableAPSC <kext address>-0x1e30 sets it for enable == false; m1n1 cpufreq.c CLUSTER_PSTATE_M2_APSC_DIS) and is
 * preserved; bit 7 is APSC busy (enableAPSC waits on it, m1n1 CLUSTER_PSTATE_APSC_BUSY). The cpm power-up words (design D§5.4.2) and every other address
 * are never accessed: psc_begin and psc_check refuse before any read. Nothing in
 * this file stores to hardware; psc_dry_wr64 only counts. */
#ifndef CPUPERF_PSC_H
#define CPUPERF_PSC_H

#include "types.h"

#define PSC_IDX 0x1fULL /* [4:0] = idx + 2 */
#define PSC_APSC_PND (1ULL << 7)
#define PSC_B23 (1ULL << 23) /* preserved, never changed */
#define PSC_SET (1ULL << 25)
#define PSC_BUSY (1ULL << 31)

struct psc_io {
    u64 (*rd64)(void *ctx, u64 pa);
    int (*wr64)(void *ctx, u64 pa, u64 v); /* <0: refused by the allowlist or compiled out */
    void *ctx;
};

/* nstates must be 1..PSC_MAX_STATES (30): [4:0] = idx + 2 holds at most 31, so 31 or more states
 * would wrap the field; psc_begin returns PSC_RANGE without a write outside that limit. */
#define PSC_MAX_STATES 30
struct psc_cluster {
    u64 pa;
    u8 nstates;
}; /* {0x210e20020,15}, {0x211e20020,15}, {0x212e20020,20} */

enum psc_rc {
    PSC_WRITTEN,
    PSC_NOOP,
    PSC_BUSY_NOW,
    PSC_RANGE,
    PSC_CONVENTION,
    PSC_REFUSED,
    PSC_DONE,
    PSC_PENDING,
    PSC_MISMATCH
};

/* (cur & ~PSC_IDX) | ((idx + 2) & PSC_IDX) | PSC_SET; every other bit of cur is kept. */
u64 psc_compose(u64 cur, u8 idx);
/* Order: allowlist (PSC_REFUSED before any read); read; BUSY or APSC_PND -> PSC_BUSY_NOW;
 * idx >= nstates -> PSC_RANGE; cur[4:0] outside [2, nstates + 1] -> PSC_CONVENTION; equal to
 * idx + 2 -> PSC_NOOP; wr64 < 0 -> PSC_REFUSED; else PSC_WRITTEN. cur_out (may be NULL) gets the
 * value read, whenever a read happened. */
enum psc_rc psc_begin(const struct psc_io *io, const struct psc_cluster *c, u8 idx, u64 *cur_out);
/* Non-allowed pa -> PSC_REFUSED (no read); BUSY -> PSC_PENDING; [4:0] == idx + 2 -> PSC_DONE;
 * else PSC_MISMATCH. The caller bounds PENDING by time. */
enum psc_rc psc_check(const struct psc_io *io, const struct psc_cluster *c, u8 idx);
/* True for exactly the three PSC words. */
bool psc_addr_allowed(u64 pa);

/* Dry-run store: counts, records, returns -1 (the write is never made). */
struct psc_dry {
    u32 would_write;
    u64 last_pa, last_val;
};
int psc_dry_wr64(void *ctx /* struct psc_dry * */, u64 pa, u64 v);

#endif
