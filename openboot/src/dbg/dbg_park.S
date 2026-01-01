/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The debug core's park (dbg_park.h). */

.text

/* void dbg_park(u64 slot, u64 pad): x0 = the slot, x1 = 1 to run the park pad in the image's text (DBG_PARK_ABI 2, dbg_park_pad.inc), 0 to run the routine the main core
 * copied into the slot (ABI 1, a raw install, where a secondary may fetch from anywhere). Runs in the old image with the MMU on, for as long as it takes to turn the MMU
 * off and branch. SCTLR_EL2 I (bit 12), C (bit 2) and M (bit 0) clear, as mmu_shutdown does; the image and the DBG region are identity mapped, so the next
 * instruction fetch is the same address. No set/way cache operation: those are not coherent across cores. The main core cleans the old image by virtual address once
 * it sees the slot's magic. */
.globl dbg_park
.type dbg_park, @function
dbg_park:
    msr daifset, #0xf
    mov x9, x0
    mov x8, x1
    mrs x1, sctlr_el2
    mov x2, #((1 << 12) | (1 << 2) | (1 << 0))
    bic x1, x1, x2
    msr sctlr_el2, x1
    isb
    cbnz x8, 1f
    add x10, x9, #0x10 /* DBG_PARK_CODE_OFF; the slot routine finds its slot as its own address - 0x10 */
    mov x9, x10
    br x9
1:
    b dbg_park_pad /* x9 = the slot */
.size dbg_park, . - dbg_park

/* The routine the main core copies into the slot (position independent). x9 = its own address, the slot start + 0x10. The first u64 of the slot is the magic,
 * written with the MMU off (a plain store goes to memory); the second is the go word, read the same way (a load with the MMU off comes from memory, not a cache:
 * the new image cleans its line after writing it). WFE, not WFI: a pending masked interrupt wakes a WFI. On go: the instruction cache dropped (it holds the old
 * image's lines, and the new image's code lies at the same addresses), then a jump to the entry as a reset vector (x0 is not meaningful there). */
.balign 4
.globl dbg_park_slot_code
.type dbg_park_slot_code, @function
dbg_park_slot_code:
    sub x9, x9, #0x10
    movz x10, #0x4421
    movk x10, #0x4b45, lsl #16
    movk x10, #0x5241, lsl #32
    movk x10, #0x5041, lsl #48
    str x10, [x9]
    dsb sy
1:
    wfe
    ldr x11, [x9, #8]
    cbz x11, 1b
    ic iallu
    dsb sy
    isb
    br x11
.globl dbg_park_slot_code_end
dbg_park_slot_code_end:

/* u64 dbg_park_probe(u64 target): the park's MMU-off fetch, tried before the main core commits to the go (sideload_main.c park_probe). target is the probe pair the main
 * core staged at slot + DBG_PARK_PROBE_OFF (dbg_park_probe_code below). With SCTLR_EL2 M/C/I clear, exactly the state dbg_park leaves, it branches there and comes back:
 * x0 = DBG_PARK_PROBE_RET when the pair ran, 0 when the fetch faulted (dbg_vectors.S: an instruction abort while dbg_guard_armed is set returns to x30 with x0 as it was,
 * 0 here). Then the MMU is on again. No stack and no memory access between the two SCTLR writes, but the vector's guard words, which the caller cleaned to memory first.
 * Hardware run kc-plain2: on a kernel-collection install the debug core turned its MMU off, branched into its slot and never wrote the magic; this asks that question
 * while the answer can still be "carry on" (the core is still in its runtime). */
.globl dbg_park_probe
.type dbg_park_probe, @function
dbg_park_probe:
    mov x9, x0
    mov x10, x30
    mrs x11, sctlr_el2
    mov x2, #((1 << 12) | (1 << 2) | (1 << 0))
    bic x12, x11, x2
    mov x0, #0
    dsb sy
    msr sctlr_el2, x12
    isb
    blr x9
    msr sctlr_el2, x11
    isb
    mov x30, x10
    ret
.size dbg_park_probe, . - dbg_park_probe

/* The probe pair the main core copies to slot + DBG_PARK_PROBE_OFF (position independent): x0 = DBG_PARK_PROBE_RET (0x5052, "PR"), return. */
.balign 4
.globl dbg_park_probe_code
dbg_park_probe_code:
    movz x0, #0x5052
    ret
.globl dbg_park_probe_code_end
dbg_park_probe_code_end:
