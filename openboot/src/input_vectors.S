/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The vectors of the input core (input_loop.c). Any exception on that core, whatever its kind, records ESR_EL2, ELR_EL2 and FAR_EL2
 * in the input status page (input_fault_record) and parks the core in wfe. It never returns, prints nothing and touches no other
 * state, so a fault of the quiet driver cannot reach the console or the debug core's paths. input_fault_page holds the page address.
 */

.macro input_vec
    mrs x1, esr_el2
    mrs x2, elr_el2
    mrs x3, far_el2
    adrp x0, input_fault_page
    ldr x0, [x0, :lo12:input_fault_page]
    bl input_fault_record
1:  wfe
    b 1b
    .balign 0x80
.endm

.text
.balign 0x800
.globl input_vectors
.type input_vectors, @function
input_vectors:
    input_vec // current EL, SP0: sync, irq, fiq, serror
    input_vec
    input_vec
    input_vec
    input_vec // current EL, SPx
    input_vec
    input_vec
    input_vec
    input_vec // lower EL, AArch64
    input_vec
    input_vec
    input_vec
    input_vec // lower EL, AArch32
    input_vec
    input_vec
    input_vec
