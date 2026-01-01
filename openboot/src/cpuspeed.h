/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* What the CPU clusters run at when the hypervisor starts the guest (the boot reading) and what the hardware can run at (the table
 * maximum), in MHz, from the p-state each cluster's PSC word names and the cluster's ADT p-state table. Pure:
 * types.h only, no MMIO of its own, no printf, no floating point. The firmware turns the result into SMBIOS Type 4 speeds
 * (OPENBOOT_EXT_CPUSPEED, uefi/OpenBootPkg/Drivers/OpenBootSmbiosDxe). Nothing here writes a register or a p-state.
 *
 * Unknown stays unknown: a failed read, a BUSY or pending PSC word, an index outside the table, or a missing table yields 0 MHz and
 * CPUSPEED_NO_INDEX, never a guess. The PSC words (T6050 cluster 0/1/2: 0x210e20020, 0x211e20020, 0x212e20020) and PSC[4:0] = table
 * index + 2 are PROVEN for the code path (boot values read 0x400106 / 0x400102 /
 * 0x400102 = index 4 / 0 / 0). */
#ifndef CPUSPEED_H
#define CPUSPEED_H

#include "types.h"

#define CPUSPEED_MAX_STATES 30U              /* PSC[4:0] holds at most 31 = idx + 2 */
#define CPUSPEED_NO_INDEX 0xFFFFFFFFU

#define CPUSPEED_PSC_IDX 0x1fULL             /* [4:0] = table index + 2 */
#define CPUSPEED_PSC_APSC_PND (1ULL << 7)
#define CPUSPEED_PSC_BUSY (1ULL << 31)

/* Result flags, the OPENBOOT_CPUSPEED_CL_BOOT / _TABLE values of the handoff record. */
#define CPUSPEED_F_BOOT (1U << 1)
#define CPUSPEED_F_TABLE (1U << 2)

struct cpuspeed_out {
    u32 flags;        /* CPUSPEED_F_* */
    u32 boot_mhz;     /* the reading at launch, 0 unknown */
    u32 max_mhz;      /* the table's top state: what the hardware can run at, 0 unknown, else >= boot_mhz */
    u32 index;        /* CPUSPEED_NO_INDEX unknown */
    u64 psc_raw;      /* the word given, 0 when no read happened */
};

/* PSC word -> table index. 0 and *idx set when BUSY and APSC-pending are clear and [4:0] - 2 is below nstates; -1 BUSY or pending
 * (a change is in flight), -2 index outside the table (or nstates 0 or above CPUSPEED_MAX_STATES). *idx is untouched on failure. */
int cpuspeed_psc_index(u64 psc, u32 nstates, u32 *idx);

/* True for 1..CPUSPEED_MAX_STATES nonzero, strictly increasing kHz values. */
bool cpuspeed_table_ok(const u32 *khz, u32 n);

/* kHz -> MHz, rounded to nearest (1308000 -> 1308). */
u32 cpuspeed_khz_to_mhz(u32 khz);

/* One cluster. psc_ok: the PSC word was read (psc is meaningful). khz/n: the cluster's table, n 0 for none (a table that fails
 * cpuspeed_table_ok counts as none). max_mhz is the table's top state (a capability, whatever the cluster runs now); boot_mhz is the
 * row the PSC word names, a snapshot that nothing refreshes. */
void cpuspeed_resolve(bool psc_ok, u64 psc, const u32 *khz, u32 n, struct cpuspeed_out *out);

/* The PSC word address of a cluster, 0 when it is not known for this chip. Only T6050 clusters 0..2 have one. cpm_impl_reg is the
 * ADT cpm-impl-reg of the cluster's first core; the PSC block sits 0x20000 below it, so a mismatch means the layout is not the one
 * the address was derived for and no read is made. */
u64 cpuspeed_psc_pa(u32 chip_id, u32 cluster, u64 cpm_impl_reg);

/* The processor name for an ADT root platform-name ("t6050" -> "Apple M5 Pro"), NUL-terminated into out[size]; an unknown but
 * printable platform name gives "Apple Silicon (<name>)", anything else "Apple Silicon". Returns the length, 0 when size is 0. */
u32 cpuspeed_name(const char *platform, u32 platform_len, char *out, u32 size);

#endif
