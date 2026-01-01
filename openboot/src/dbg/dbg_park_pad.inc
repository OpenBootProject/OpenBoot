/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The park pad (DBG_PARK_ABI 2, dbg_park.h): the debug core's park routine inside the image's own text, in the last slot of the vector table (_vectors_start + 0x780,
 * the lower-EL AArch32 SError entry: no core here runs AArch32, so the entry is never taken). On a kernel-collection install a secondary core may fetch instructions
 * with the MMU off only inside iBoot's kernel-text region, the KC's read-only span: the DBG-region slot faulted the probe with ESR 0x8600000c (instruction abort,
 * permission, run kcfix-sl; the research notes). The pad lies in that span. The image copy of a sideload overwrites it while the parked core runs it, so the pushed image
 * must carry the same bytes at the same address (sideload_main.c checks before the go): every image of one layout does, it is this macro.
 *
 * x9 = the slot (DBG region): the magic is stored at [x9], the go word read from [x9, #8], with the MMU off (plain loads and stores go to memory). Then the probe pair:
 * x0 = DBG_PARK_PROBE_RET, return, which dbg_park_probe fetches with the MMU off before the go. Both fit the 0x80-byte vector slot (an assembler check below).
 */
.macro DBG_PARK_PAD
.globl dbg_park_pad
dbg_park_pad:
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
.globl dbg_park_pad_probe
dbg_park_pad_probe:
    movz x0, #0x5052
    ret
.globl dbg_park_pad_end
dbg_park_pad_end:
.endm
