/** @file
  Software PMU system registers for cores that have no architectural PMU.

  The M5 cores implement no PMU, so every PMU register encoding is UNDEFINED
  and an access raises a synchronous exception with EC 0x00 at EL2, where
  there is no higher EL to trap to. bootmgfw.efi reads PMCCNTR_EL0 at entry as
  its start timestamp without checking ID_AA64DFR0_EL1. This driver completes
  such an access in the exception handler and resumes after the instruction.
  Boot services only: nothing here survives ExitBootServices.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiDxe.h>
#include <Library/ArmLib.h>
#include <Library/CpuExceptionHandlerLib.h>
#include <Library/DebugLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <OpenBootPmuEmu.h>
#include <Protocol/Cpu.h>
#include <Protocol/DebugSupport.h>

// X0..X28, FP, LR are contiguous in the context, so &X0 is X0..X30.
STATIC_ASSERT (
  OFFSET_OF (EFI_SYSTEM_CONTEXT_AARCH64, LR) == 30 * sizeof (UINT64),
  "X0..X30 must be contiguous"
  );

#define PMU_EMU_LOG_MAX  4

STATIC UINT32  mLogged;

// MRS or MSR (register): 1101 0101 00 L 1 o0 op1 CRn CRm op2 Rt, L = bit 21.
#define SYSREG_MOVE_MASK  0xFFD00000U
#define SYSREG_MOVE       0xD5100000U
#define SYSREG_L          BIT21
#define SYSREG_O0         BIT19

/**
  Completes one PMU register access in software.

  @param[in]      Insn     The instruction that raised the exception.
  @param[in,out]  X        X0..X30 of the interrupted context.
  @param[in]      Counter  CNTPCT_EL0, the value PMCCNTR_EL0 reads as.

  @retval TRUE   Insn is an MRS or MSR of a PMU register and has been completed.
  @retval FALSE  Anything else; X is untouched.
**/
BOOLEAN
PmuEmuStep (
  IN     UINT32  Insn,
  IN OUT UINT64  *X,
  IN     UINT64  Counter
  )
{
  UINT32  Op0;
  UINT32  Op1;
  UINT32  Crn;
  UINT32  Crm;
  UINT32  Op2;
  UINT32  Rt;

  if ((Insn & SYSREG_MOVE_MASK) != SYSREG_MOVE) {
    return FALSE;
  }

  // op0 is 2 + o0: 3 the system registers, 2 the debug ones.
  Op0 = ((Insn & SYSREG_O0) != 0) ? 3 : 2;
  Op1 = (Insn >> 16) & 7;
  Crn = (Insn >> 12) & 15;
  Crm = (Insn >> 8) & 15;
  Op2 = (Insn >> 5) & 7;
  Rt  = Insn & 31;
  if (!OpenBootPmuIsPmuRegister (Op0, Op1, Crn, Crm, Op2)) {
    return FALSE;
  }

  if (((Insn & SYSREG_L) != 0) && (Rt != 31)) {
    X[Rt] = OpenBootPmuReadValue (Op1, Crn, Crm, Op2, Counter);
  }

  return TRUE;
}

STATIC
VOID
EFIAPI
PmuEmuHandler (
  IN     EFI_EXCEPTION_TYPE  Type,
  IN OUT EFI_SYSTEM_CONTEXT  Context
  )
{
  EFI_SYSTEM_CONTEXT_AARCH64  *Frame;
  UINT32                      Insn;

  Frame = Context.SystemContextAArch64;
  if (((Frame->ESR >> 26) & 0x3F) == 0) {
    Insn = *(UINT32 *)(UINTN)Frame->ELR;
    if (PmuEmuStep (Insn, &Frame->X0, ArmReadCntPct ())) {
      if (mLogged < PMU_EMU_LOG_MAX) {
        mLogged++;
        DEBUG ((
          DEBUG_INFO,
          "OpenBoot PMU: %a S3_%u_C%u_C%u_%u at 0x%lx\n",
          ((Insn & SYSREG_L) != 0) ? "MRS" : "MSR",
          (Insn >> 16) & 7,
          (Insn >> 12) & 15,
          (Insn >> 8) & 15,
          (Insn >> 5) & 7,
          Frame->ELR
          ));
      }

      Frame->ELR += 4;
      return;
    }
  }

  // Taking over the synchronous vector replaced the default dump, so ask for it.
  DumpCpuContext (Type, Context);
}

EFI_STATUS
EFIAPI
OpenBootPmuEmuInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_CPU_ARCH_PROTOCOL         *Cpu;
  EFI_STATUS                    Status;
  CONST OPENBOOT_EL2_EXTENSION  *El2;

  Status = gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&Cpu);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = Cpu->RegisterInterruptHandler (Cpu, EXCEPT_AARCH64_SYNCHRONOUS_EXCEPTIONS, PmuEmuHandler);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "OpenBoot PMU: no synchronous exception handler, %r\n", Status));
  }

  El2 = OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_EL2);
  if ((El2 != NULL) && ((El2->Flags & OPENBOOT_EL2_PMU_TRAP) != 0)) {
    DEBUG ((DEBUG_INFO, "OpenBoot PMU: EL2 traps PMU accesses; this handler is the fallback\n"));
  }

  return Status;
}
