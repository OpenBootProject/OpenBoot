/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* ACC counter-bank witness decode (plan Task BU4-6; design 25.1 Z1, Z2). Pure: types.h only, no clock,
 * no MMIO, no printf, no floating point. REPORT ONLY: nothing in the guard, policy or sequencer calls it,
 * and the object is not linked into the image.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed
 * registers), later a native Windows driver.
 *
 * Labels: window base of physical complex c = 0x210e20000 + c * 0x1000000 = IODeviceMemory[16 + 10c]
 * (PROVEN value, ioreg-devicetree.txt:7265; device-index link INFERRED). Bank 0 word n (entries into
 * state n) at base + 0x400 + 8n, bank 1 word n (residency time in state n) at base + 0x500 + 8n, 64-bit
 * (PROVEN: AppleT6050PMGR getCPUPerfCounter <kext address>-0x264c). n is the PSC[4:0] value, n = 0 the
 * idle slot (PROVEN: getPerfStateTableIndex <kext address>-0x4b98). n limits 20/20/22 (PROVEN: cmp
 * w20,#0x14 at 0x24a8/0x262c, cmp w20,#0x16 at 0x2548). Unit of bank 1 is 24 MHz, INFERRED (Z2): never
 * converted here. */
#ifndef CPUPERF_ACCW_H
#define CPUPERF_ACCW_H

#include "types.h"

#define ACCW_NCOMPLEX 3u
#define ACCW_BANK0_OFF 0x400u
#define ACCW_BANK1_OFF 0x500u

u32 accw_n_limit(u32 complex);               /* 20, 20, 22; 0 for complex >= 3 */
u64 accw_pa(u32 complex, bool bank1, u32 n); /* 0 when complex >= 3 or n >= accw_n_limit(complex) */

enum accw_rc { ACCW_ONE, ACCW_NONE, ACCW_SEVERAL, ACCW_BACKWARDS, ACCW_BAD_ARGS };

struct accw_result {
    enum accw_rc rc;
    u32 n;          /* ONE: the n that grew; BACKWARDS: the first n that decreased; else 0 */
    u32 grown_mask; /* bit n set for every n with after[n] > before[n] (n < 32) */
    u64 delta;      /* ONE: after[n] - before[n]; else 0 */
};

/* before/after: bank-1 words n = 0..count-1 of one complex. NULL, count == 0 or count > accw_n_limit ->
 * BAD_ARGS. Any after[n] < before[n] -> BACKWARDS (macOS reloads the words after a cluster power-down;
 * EL2 cannot tell a reload from a wrap). Else one grown n -> ONE, none -> NONE, two or more -> SEVERAL. */
struct accw_result accw_decode(u32 complex, const u64 *before, const u64 *after, u32 count);

/* `accw c<c> one n=<n> psc=<n> delta=<d>` | `accw c<c> none` | `accw c<c> several mask=0x<hex>` |
 * `accw c<c> backwards n=<n>` | `accw c<c> bad-args`; NUL-terminated, truncated to cap; returns length. */
size_t accw_format(u32 complex, const struct accw_result *r, char *buf, size_t cap);

#endif
