/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Debug-core exception vectors (spec 5.2). IRQ, FIQ and SError stay masked, so only the
 * synchronous slot at the current EL with SPx does work. A fault while dbg_guard_armed is set is
 * recorded and the faulting access skipped; any other fault is a crash and restarts the runtime
 * (DC-21). Neither path touches exc_guard or exception.c.
 *
 * x0 and x1 are parked in TPIDR_EL0 and TPIDRRO_EL0 rather than on the stack, so a corrupt SP
 * cannot fault again inside the handler: the debug core never runs EL0.
 */

/* struct dbg_crash_rec: esr, elr, far, spsr, x[31] from offset 32; dbg_core.c asserts the layout */
#define FRAME_SIZE 304
#define X(n)       (32 + 8 * (n))

.macro hang
    .balign 0x80
    b .
.endm

.text
.balign 0x800
.globl dbg_vectors
dbg_vectors:
    hang                            // current EL, SP0: sync
    hang                            // irq
    hang                            // fiq
    hang                            // serror

    .balign 0x80                    // current EL, SPx: sync
    msr tpidr_el0, x0
    msr tpidrro_el0, x1
    adrp x0, dbg_guard_armed
    ldr w1, [x0, :lo12:dbg_guard_armed]
    cbz w1, 2f

    mrs x1, esr_el2
    adrp x0, dbg_guard_esr
    str x1, [x0, :lo12:dbg_guard_esr]
    mrs x1, far_el2
    adrp x0, dbg_guard_far
    str x1, [x0, :lo12:dbg_guard_far]
    mov w1, #1
    adrp x0, dbg_guard_hit
    str w1, [x0, :lo12:dbg_guard_hit]
    /* an instruction abort at this EL (EC 0x21) is a fetch the guard asked about (dbg_park_probe's branch into the slot): the faulting PC is the target itself, so
     * skipping 4 would fault again; return to the caller instead (x30, untouched by this handler). Every other guarded fault skips the instruction. */
    mrs x1, esr_el2
    ubfx x1, x1, #26, #6
    cmp x1, #0x21
    b.ne 1f
    msr elr_el2, x30
    b 3f
1:
    mrs x0, elr_el2
    add x0, x0, #4
    msr elr_el2, x0
3:
    mrs x0, tpidr_el0
    mrs x1, tpidrro_el0
    eret

    hang                            // irq
    hang                            // fiq
    hang                            // serror

    hang                            // lower EL, AArch64: sync
    hang
    hang
    hang

    hang                            // lower EL, AArch32: sync
    hang
    hang
    hang

    // crash: build the frame below the top of the debug-core stack, whatever SP was
2:
    adrp x0, dbg_stack_top
    ldr x0, [x0, :lo12:dbg_stack_top]
    sub x0, x0, #FRAME_SIZE
    mov sp, x0
    stp x2, x3, [sp, #X(2)]
    stp x4, x5, [sp, #X(4)]
    stp x6, x7, [sp, #X(6)]
    stp x8, x9, [sp, #X(8)]
    stp x10, x11, [sp, #X(10)]
    stp x12, x13, [sp, #X(12)]
    stp x14, x15, [sp, #X(14)]
    stp x16, x17, [sp, #X(16)]
    stp x18, x19, [sp, #X(18)]
    stp x20, x21, [sp, #X(20)]
    stp x22, x23, [sp, #X(22)]
    stp x24, x25, [sp, #X(24)]
    stp x26, x27, [sp, #X(26)]
    stp x28, x29, [sp, #X(28)]
    str x30, [sp, #X(30)]
    mrs x0, tpidr_el0
    mrs x1, tpidrro_el0
    stp x0, x1, [sp, #X(0)]
    mrs x0, esr_el2
    mrs x1, elr_el2
    stp x0, x1, [sp, #0]
    mrs x0, far_el2
    mrs x1, spsr_el2
    stp x0, x1, [sp, #16]
    mov x0, sp
    bl dbg_crash_restart
    b .

/* void dbg_on_stack(u64 top, void (*fn)(void)): SP = top, then fn, which never returns. */
.globl dbg_on_stack
.type dbg_on_stack, @function
dbg_on_stack:
    mov sp, x0
    mov x29, #0
    mov x30, #0
    br x1
