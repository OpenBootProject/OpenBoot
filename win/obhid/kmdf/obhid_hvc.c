// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "obhid_kmdf.h"

#ifdef __clang__
LONG64 ObhidHvc(ULONG64 Fid, ULONG64 X1, ULONG64 X2, ULONG64 X3, ULONG64 *OutX1)
{
    register ULONG64 r0 __asm__("x0") = Fid;
    register ULONG64 r1 __asm__("x1") = X1;
    register ULONG64 r2 __asm__("x2") = X2;
    register ULONG64 r3 __asm__("x3") = X3;

    /* SMCCC may return in x0..x3 and (1.2) clobber x4-x17 */
    __asm__ volatile("hvc #0" : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3) : : "memory",
                     "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17");
    if (OutX1 != NULL) {
        *OutX1 = r1;
    }
    return (LONG64)r0;
}
#else
/* MSVC has no inline assembly on ARM64: obhid_hvc_msvc.asm (armasm64) does hvc #0 on regs[0..3] in and out. */
extern void ObhidHvcRegs(ULONG64 *Regs);

LONG64 ObhidHvc(ULONG64 Fid, ULONG64 X1, ULONG64 X2, ULONG64 X3, ULONG64 *OutX1)
{
    ULONG64 regs[4];

    regs[0] = Fid;
    regs[1] = X1;
    regs[2] = X2;
    regs[3] = X3;
    ObhidHvcRegs(regs);
    if (OutX1 != NULL) {
        *OutX1 = regs[1];
    }
    return (LONG64)regs[0];
}
#endif
