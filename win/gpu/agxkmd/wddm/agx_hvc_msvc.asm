; AgxHvcRegs(ULONG64 Regs[4]): x0..x3 = Regs[0..3], hvc #0, Regs[0..3] = x0..x3 (SMCCC: the callee may return in x0..x3).
; The same routine as win/input/obhid/kmdf/obhid_hvc_msvc.asm (proven there): SMCCC 1.2 lets the callee clobber x4-x17, so the pointer is kept in
; callee-saved x19 (saved and restored on the stack, with unwind data from ksarm64.h). Built only by build-agxkmd-m1.cmd, which also defines
; AGX_HVC_ASM for the C side (agx_os_wdm.c); the other build scripts leave both out and TlbiMode 2 / 3 then fall back to the EL1 TLBI.
; MSVC's __hvc intrinsic is not used: 19.50 returns x8 instead of x0 after the hvc (listing checked on build-vm, TLB.md section 4).
#include "ksarm64.h"
    TEXTAREA
    EXPORT AgxHvcRegs
    NESTED_ENTRY AgxHvcRegs
    PROLOG_SAVE_REG x19, #-16!
    mov     x19, x0
    ldp     x0, x1, [x19]
    ldp     x2, x3, [x19, #16]
    hvc     #0
    stp     x0, x1, [x19]
    stp     x2, x3, [x19, #16]
    EPILOG_RESTORE_REG x19, #16!
    EPILOG_RETURN
    NESTED_END AgxHvcRegs

; AgxHvc7(ULONG64 Regs[7]): the same call with x0..x6 in and out (DISPLAY.md 10, 068: the flip service of openboot/src/dcp_flip.h takes x1..x6 and answers in x0..x6).
    EXPORT AgxHvc7
    NESTED_ENTRY AgxHvc7
    PROLOG_SAVE_REG x19, #-16!
    mov     x19, x0
    ldp     x0, x1, [x19]
    ldp     x2, x3, [x19, #16]
    ldp     x4, x5, [x19, #32]
    ldr     x6, [x19, #48]
    hvc     #0
    stp     x0, x1, [x19]
    stp     x2, x3, [x19, #16]
    stp     x4, x5, [x19, #32]
    str     x6, [x19, #48]
    EPILOG_RESTORE_REG x19, #16!
    EPILOG_RETURN
    NESTED_END AgxHvc7
    END
