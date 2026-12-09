/* SPDX-License-Identifier: (GPL-2.0-or-later OR BSD-2-Clause-Patent) */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* OPENBOOT_EXT_AGX (type 18) builder. Pure: no ADT, no MMIO. Wired into the image by AGX_EXT=1 (uefi_launch.c sets
 * EDK2_HANDOFF_LAYOUT_AGX; edk2_handoff.c produce_agx fills the record from the ADT /arm-io/sgx gfx-* properties). */

#ifndef AGX_EXT_H_
#define AGX_EXT_H_

#include "edk2_handoff.h"

#define AGX_EXT_GPU_BASE   0x2300000000ULL /* ADT arm-io/sgx reg[0] [PROVEN]; design 8.3 */
#define AGX_EXT_GPU_SIZE   0x3fdc000ULL    /*,628 ADT arm-io/sgx reg[0] size [PROVEN] */
#define AGX_EXT_INTID_OUTBOX 140U /* Ruling D-7 (project choice): vGIC INTID for AIC 2800 */
#define AGX_EXT_INTID_MCW    141U /* Ruling D-7 (project choice): AIC 2463 */
#define AGX_EXT_INTID_SAPT   142U /* Ruling D-7 (project choice): AIC 2465 */
#define AGX_EXT_PAGE         0x4000ULL /* 16 KiB */
#define AGX_EXT_FLAGS_KNOWN  (OPENBOOT_AGX_FLAG_REGIONS_FROM_ADT) /* DRAIN_ROW_LIVE is refused: row 450 disabled until ring readiness is proven */

/*
 * Fill *e from the nine {base,size} pairs in enum agx_region order. Entries 0..7 are DRAM and must be 16 KiB aligned in
 * base and size (0/0 is absent); entry 8 is a VA and is copied as is. IntidDrain is always 0: 143 is reserved for the
 * drain row (AIC 450) by Ruling D-7, but the row is disabled in this run (no proven KMD ring-ready event), so
 * OPENBOOT_AGX_FLAG_DRAIN_ROW_LIVE (whose contract needs IntidDrain nonzero) is refused with -3 and nothing is written
 * until a task enables it. Returns 0, -1 for a NULL argument, -2 for a misaligned region, -3 for unknown flag bits.
 */
int agx_ext_fill(OPENBOOT_AGX_EXTENSION *e, const u64 base[9], const u64 size[9], u32 flags);

/*
 * OPENBOOT_EXT_AGX_GUEST (type 29, task H; AGX_GUEST images): the gfx1 shared-ro pair (have_ro) and the four gfx1-asc INTIDs (fw1: 144..147,
 * AGX_EXT_FW1_INTID_FIRST..). Pure: no ADT. Returns 0 (record filled, header included), -1 NULL, -2 a misaligned pair (16 KiB, base and size),
 * AGX_GUEST_EXT_NOTHING (-3) when neither is asked for (no record). *e is zeroed first on every return but -1.
 */
#define AGX_EXT_FW1_INTID_FIRST 144U /* AIC 2801..2804 -> 144..147 (agx_irqfwd.h AGX_FWD_FW1_INTID_FIRST) */
#define AGX_GUEST_EXT_NOTHING (-3)
#ifdef EDK2_HANDOFF_DCP_FLIP
/* OB_DCP_FLIP images (openboot/Makefile): flip_intid != 0 adds OPENBOOT_AGX_GUEST_F_DCP_FLIP and FlipIntid, the flip service's vGIC SPI (dcp_flip.h DCPF_INTID); it alone also makes a record.
 * Other images keep the five-argument form, so their code does not change. */
int agx_guest_ext_fill(OPENBOOT_AGX_GUEST_EXTENSION *e, bool have_ro, u64 base, u64 size, bool fw1, u32 flip_intid);
#else
int agx_guest_ext_fill(OPENBOOT_AGX_GUEST_EXTENSION *e, bool have_ro, u64 base, u64 size, bool fw1);
#endif

#endif
