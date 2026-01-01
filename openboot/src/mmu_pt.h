/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef MMU_PT_H
#define MMU_PT_H

#include "mmu_pte.h"
#include "types.h"

extern uint64_t ram_base;

/* The EL2 translation tables (mmu_pt.c). Pure: no system register is read or written. */

void mmu_pt_init(void);
u64 *mmu_pt_root(void);

/* What iBoot puts behind its BootArgs page and keeps read-only for every core that is not the boot core: three WFI pages (a CTRR instance of the secondary
 * cores, "M4+ SMP-RO", kboot.c; docs/chainload.md). One page of BootArgs, then those three: the span from the BootArgs page to top_of_kernel_data. */
#define MMU_IBOOT_SMP_RO_SPAN 0x10000ULL

/* The end of the DRAM range that must be mapped with 16 KiB pages only. A secondary core cannot use a 32 MiB block mapping of DRAM that holds the SMP-RO pages: the
 * CTRR does not take a block that crosses its boundary (the rule mmu_map already had for the image), so every access of that core into the block faults. Read from
 * hardware run tadfu-p1 (the installed object, window 0x10006b48000): the debug core could store nothing of the window below 0x10008000000, the end of the block the
 * SMP-RO pages were in, and everything above it; the image's block rule had left that block a block. The chainloaded runs never showed it: there the image covers
 * the pages and its block is split. This is the end of the 32 MiB block that holds the highest of the image's base, the SMP-RO pages (the BootArgs page +
 * MMU_IBOOT_SMP_RO_SPAN) and top_of_kernel_data: DRAM below it is mapped by pages. The last two count only when they are DRAM addresses (ram_base .. ram_end), so a
 * boot argument that is zero or a virtual address cannot turn all of DRAM into pages. */
u64 mmu_pt_l3_zone_end(u64 ram_end, u64 image_base, u64 boot_args, u64 top_of_kernel_data);
/* Takes effect for every mmu_map from now on; mmu_pt_init resets it (the image's block only). */
void mmu_pt_set_l3_zone(u64 end);
int mmu_map(u64 from, u64 to, u64 size);
int mmu_pt_add(u64 from, u64 to, size_t size, u8 attribute_index, u64 perms);

/* The DRAM identity map: PERM_RW (execute-never) when xn, else PERM_RWX. */
int mmu_pt_map_dram(u64 base, u64 size, bool xn);
/* The image [lo, hi): read-only, executable. */
int mmu_pt_map_text(u64 lo, u64 hi);
/* REGION_RWX_EL0, REGION_RW_EL0 and REGION_RX_EL1 views of [base, base + size); xn makes the first one non-executable for EL2, and with a pool
 * (pool_size != 0) the RX_EL1 view covers only [pool_lo, pool_lo + pool_size). */
int mmu_pt_map_ram_views(u64 base, u64 size, bool xn, u64 pool_lo, u64 pool_size);
/* A carve-out out of the identity map and all three views; call it after mmu_pt_build_ram's views exist. */
int mmu_pt_rm_carveout(u64 base, u64 size);
/* dram, text, views, then carveouts() (NULL: none), in that order. */
int mmu_pt_build_ram(u64 dram_base, u64 dram_size, u64 ram_size, u64 text_lo, u64 text_hi, bool xn, u64 pool_lo, u64 pool_size,
                     void (*carveouts)(void));
/* The address EL2 can execute for a host-supplied identity address (see mmu_pt.c); identity while the MMU is off. */
/* The identity address of a pool address given either as itself or as its REGION_RX_EL1 view; anything else is returned as it is. */
u64 mmu_pt_pool_ident(u64 addr, u64 pool_lo, u64 pool_size);
/* False when a `call` of addr would be an instruction abort at EL2: with the MMU on, XN and an executable pool, only the pool (by identity or view address, 4-aligned,
 * room for one instruction) and the image [text_lo, text_hi) execute. True in every other configuration. */
bool mmu_pt_call_ok(u64 addr, u64 text_lo, u64 text_hi, bool xn, bool mmu_on, u64 pool_lo, u64 pool_size);
u64 mmu_pt_exec_addr(u64 addr, u64 ram_lo, u64 ram_size, u64 text_lo, u64 text_hi, bool xn, bool mmu_on, u64 pool_lo, u64 pool_size);

#endif
