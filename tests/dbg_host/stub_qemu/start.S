// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
.section .text.boot
.globl _start
_start:
    ldr x0, =0x40400000
    mov sp, x0
    bl main
1:  wfi
    b 1b
