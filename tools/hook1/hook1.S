// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* hook1: early-state probe spliced into the STOCK macOS kernelcache.
 *
 * Lives in the unused tail of __TEXT_BOOT_EXEC. build_hook1.py replaces the
 * stock entry stub's second instruction (`cmp x0,#4`) with `b hook_main`.
 *
 * On a cold boot (x0 == 0) it dumps the entry state as hex text into the boot
 * args command line (bootargs+0x6c, what PE_boot_args() returns), so the booted
 * macOS shows it via `sysctl kern.bootargs`. Every memory access is fault
 * tolerant: a temporary VBAR_EL1 skips the faulting instruction and sets x15.
 * Nothing but x9-x17 is touched; x0/x1/x2 and the flags are what XNU expects.
 *
 * Output: "openbootdbg=" then 16-hex-digit fields, each followed by ':' --
 *   x1(bootargs) x2(magic) VBAR SCTLR TCR TTBR0 TTBR1 MAIR SPSel SP MPIDR
 *   bootargs[0x00,0x08,0x10,0x18,0x20,0x28] magic[0x00,0x08,0x10,0x18]
 */

.section .text.main, "ax"

.globl hook_main
hook_main:
    cbnz x0, hook_ret               /* only the primary cold boot */
    mrs x9, vbar_el1
    adr x10, hook_vec
    msr vbar_el1, x10
    isb
    mov x15, #0

    add x11, x1, #0x6c              /* end of existing command line */
    mov x12, #0
1:  ldrb w13, [x11, x12]
    cbnz x15, 8f
    cbz w13, 2f
    add x12, x12, #1
    cmp x12, #200
    b.lo 1b
    b 8f
2:  add x11, x11, x12
    cbz x12, 3f
    mov w13, #' '
    strb w13, [x11], #1
3:  adr x14, hook_label
4:  ldrb w13, [x14], #1
    cbz w13, 5f
    strb w13, [x11], #1
    b 4b

5:  mov x14, x1
    bl hook_hex
    mov x14, x2
    bl hook_hex
    mov x14, x9
    bl hook_hex
    mrs x14, sctlr_el1
    bl hook_hex
    mrs x14, tcr_el1
    bl hook_hex
    mrs x14, ttbr0_el1
    bl hook_hex
    mrs x14, ttbr1_el1
    bl hook_hex
    mrs x14, mair_el1
    bl hook_hex
    mrs x14, spsel
    bl hook_hex
    mov x14, sp
    bl hook_hex
    mrs x14, mpidr_el1
    bl hook_hex
    ldr x14, [x1, #0x00]
    bl hook_hex
    ldr x14, [x1, #0x08]
    bl hook_hex
    ldr x14, [x1, #0x10]
    bl hook_hex
    ldr x14, [x1, #0x18]
    bl hook_hex
    ldr x14, [x1, #0x20]
    bl hook_hex
    ldr x14, [x1, #0x28]
    bl hook_hex
    ldr x14, [x2, #0x00]
    bl hook_hex
    ldr x14, [x2, #0x08]
    bl hook_hex
    ldr x14, [x2, #0x10]
    bl hook_hex
    ldr x14, [x2, #0x18]
    bl hook_hex
    strb wzr, [x11]
8:  msr vbar_el1, x9
    isb
hook_ret:
    cmp x0, #4                      /* the instruction we displaced */
    b stub_cont                     /* stock stub + 8 */

hook_hex:                           /* x14 -> 16 hex digits + ':' at [x11++] */
    cbnz x15, 9f
    mov x16, #60
1:  lsr x17, x14, x16
    and w17, w17, #0xf
    cmp w17, #10
    b.lo 2f
    add w17, w17, #('a' - '0' - 10)
2:  add w17, w17, #'0'
    strb w17, [x11], #1
    subs x16, x16, #4
    b.ge 1b
    mov w17, #':'
    strb w17, [x11], #1
9:  ret

hook_label:
    .asciz "openbootdbg="

.section .text.vec, "ax"
.balign 2048
.globl hook_vec
hook_vec:
.rept 16
    .balign 128
    b hook_exc
.endr
hook_exc:
    mrs x14, elr_el1
    add x14, x14, #4
    msr elr_el1, x14
    mov x15, #1
    eret
