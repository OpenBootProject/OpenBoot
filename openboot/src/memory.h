/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Portions derived from m1n1, MIT, see openboot/LICENSE.MIT */

#ifndef MEMORY_H
#define MEMORY_H

#include "cpu_regs.h"
#include "types.h"

#include "mmu_pte.h"

#ifndef __ASSEMBLER__

#include "utils.h"

extern uint64_t ram_base;

void ic_ivau_range(void *addr, size_t length);
void dc_ivac_range(void *addr, size_t length);
void dc_zva_range(void *addr, size_t length);
void dc_cvac_range(void *addr, size_t length);
void dc_cvau_range(void *addr, size_t length);
void dc_civac_range(void *addr, size_t length);

#define DCSW_OP_DCISW  0x0
#define DCSW_OP_DCCISW 0x1
#define DCSW_OP_DCCSW  0x2
void dcsw_op_all(u64 op_type);

void mmu_init(void);
void mmu_secondary_init(void);
void mmu_init_secondary(int cpu);
void mmu_shutdown(void);
void mmu_add_mapping(u64 from, u64 to, size_t size, u8 attribute_index, u64 perms);
void mmu_rm_mapping(u64 from, size_t size);
void mmu_rm_carveout(u64 base, size_t size);
void mmu_map_framebuffer(u64 addr, size_t size);
u64 mmu_exec_addr(u64 addr);
void mmu_exec_pool(u64 *lo, u64 *size);
void mmu_exec_prepare(u64 addr);
/* false when `call` of addr would be an instruction abort (outside the exec pool and the image while a pool restricts execution) */
bool mmu_exec_call_ok(u64 addr);
/* Is addr readable through EL2's own stage 1 (the address translation answers, no fault)? True while the MMU is off. For a physical address a coprocessor handed
 * over (an RTKit buffer with a preset IOVA) that EL2 is about to dereference: a carve-out the deny set took out of the map is refused instead of faulted on. */
bool mmu_el2_readable(u64 addr);

u64 mmu_disable(void);
void mmu_restore(u64 state);

static inline bool mmu_active(void)
{
    return (in_el2() ? mrs(SCTLR_EL2) : mrs(SCTLR_EL1)) & SCTLR_M;
}

#endif

#endif
