//
// Raw EL2 OpenBoot -> EDK II SEC ABI. x0 is OPENBOOT_UEFI_HANDOFF *.
//
// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
//

#include <AsmMacroLib.h>
#include <OpenBootHandoffSize.h>

#define HANDOFF_VERSION_OFFSET       8
#define HANDOFF_HEADER_SIZE_OFFSET  12
#define HANDOFF_TOTAL_SIZE_OFFSET   16
#define HANDOFF_UEFI_BASE_OFFSET    72
#define HANDOFF_STACK_BASE_OFFSET   88
#define HANDOFF_STACK_SIZE_OFFSET   96

/* Bring-up: ~0.5 s spin so each marker stage is human-visible. */
.macro MARKER_DELAY
  movz  x13, #0x0000, lsl #16
  movk  x13, #0x0000
  movz  x14, #0x1DC0, lsl #16   /* ~0.5 s at ~1 GHz CNTPCT */
  mrs   x13, CNTPCT_EL0
  add   x14, x13, x14
0:
  mrs   x13, CNTPCT_EL0
  cmp   x13, x14
  b.lo  0b
.endm

ASM_FUNC(_ModuleEntryPoint)
  cbz   x0, _InvalidHandoff
  MOV64 (x9, 0x313049464545424f)
  ldr   x10, [x0]
  cmp   x9, x10
  b.ne  _InvalidHandoff
  ldr   w9, [x0, #HANDOFF_VERSION_OFFSET]
  cmp   w9, #2
  b.ne  _InvalidHandoff
  ldr   w9, [x0, #HANDOFF_HEADER_SIZE_OFFSET]
  cmp   w9, #OPENBOOT_HANDOFF_HEADER_SIZE
  b.ne  _InvalidHandoff
  ldr   w9, [x0, #HANDOFF_TOTAL_SIZE_OFFSET]
  cmp   w9, #OPENBOOT_HANDOFF_HEADER_SIZE
  b.lo  _InvalidHandoff


  ldr   x1, [x0, #HANDOFF_UEFI_BASE_OFFSET]
  ldr   x2, [x0, #HANDOFF_STACK_BASE_OFFSET]
  ldr   x3, [x0, #HANDOFF_STACK_SIZE_OFFSET]
  adds  x4, x2, x3
  b.cs  _InvalidHandoff
  mov   sp, x4
  mov   x29, xzr
  mov   x19, x0                    /* ArmEnableVFP clobbers x0-x3: keep the handoff */
  bl    ArmEnableVFP
  mov   x0, x19
  ldr   x1, [x0, #HANDOFF_UEFI_BASE_OFFSET]   /* reload: x1 was scratch in VFP enable */
  ldr   x2, [x0, #HANDOFF_STACK_BASE_OFFSET]
  ldr   x3, [x0, #HANDOFF_STACK_SIZE_OFFSET]
  ldr   x4, =ASM_PFX(CEntryPoint)
  blr   x4

_InvalidHandoff:
  wfe
  b     _InvalidHandoff
