// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "dbg/dbg_park_pad.inc"
.section .text.boot
.globl _start
_start:
    ldr x0, =0x40400000
    mov sp, x0
    bl main
1:  wfi
    b 1b

/* Core 1, started by PSCI CPU_ON with the context id (the slot) in x0: say so, then park. */
.globl second
second:
    ldr x1, =0x40480000
    mov sp, x1
    mov x19, x0
    ldr x2, =0x43001000
    mov x3, #1
    str x3, [x2]
    mov x0, x19
    mov x1, #0 /* ABI 1: the routine copied into the slot */
    bl dbg_park
2:  wfi
    b 2b

/* The entry the new image gives the parked core (its reset vector): runs on core 1 with the MMU off, says so, waits. */
.globl reborn
reborn:
    ldr x2, =0x43001010
    ldr x3, [x2]
    cbnz x3, 4f
    mov x3, #1
    str x3, [x2]
    dsb sy
    /* the first restart parks again, now in the pad (ABI 2), at slot 2 */
    ldr x1, =0x40480000
    mov sp, x1
    ldr x0, =0x43000200
    mov x1, #1
    bl dbg_park
3:  wfe
    b 3b
4:  /* the second restart: from the pad */
    ldr x2, =0x43001018
    mov x3, #1
    str x3, [x2]
    dsb sy
5:  wfe
    b 5b

/* The park pad, as in the image's vector table (openboot/src/start.S), here in plain text */
.balign 0x80
DBG_PARK_PAD
