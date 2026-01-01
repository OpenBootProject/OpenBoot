/** @file
  Apple AIC v3 interrupt controller binding for the EDK II CPU/timer protocols.

  Register locations are supplied by stage 1 from the target ADT. This driver
  deliberately has no fallback register map: AIC v3 offsets are board-specific.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiDxe.h>
#include <Library/ArmHvcLib.h>
#include <Library/ArmLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <OpenBootPcSampler.h>
#include <Protocol/Cpu.h>
#include <Protocol/DebugSupport.h>
#include <Protocol/HardwareInterrupt.h>

#define AIC_EVENT_TYPE_MASK   0x00FF0000U
#define AIC_EVENT_TYPE_HARDWARE  0x00010000U
#define AIC_EVENT_IRQ_MASK    0x00000FFFU
#define AIC_EVENT_DIE_SHIFT   24
#define AIC_MAX_IACK_PER_ENTRY  4094U

STATIC CONST OPENBOOT_UEFI_HANDOFF  *mHandoff;
STATIC EFI_CPU_ARCH_PROTOCOL        *mCpu;
STATIC HARDWARE_INTERRUPT_HANDLER   *mHandlers;
STATIC UINTN                        mSourceCount;
STATIC EFI_HANDLE                   mHandle;
STATIC EFI_EVENT                    mExitBootServicesEvent;

// The generic timer raises FIQ directly and has no AIC line (measured,
// uefi/notes/timer-gtdt.md section 5). TimerDxe sees it as one source past
// the last AIC line, and AicTimerHandler delivers it.
STATIC HARDWARE_INTERRUPT_SOURCE   mTimerSource;
STATIC HARDWARE_INTERRUPT_HANDLER  mTimerHandler;
STATIC UINT32                      mFiqLogged;

// Under OpenBoot's EL2 (the OPENBOOT_EXT_EL2 record) the timer is a virtual IRQ
// that EL2 keeps pending until the guest calls hvc FiqDoneFid.
STATIC BOOLEAN                     mEl2Resident;
STATIC UINT32                      mFiqDoneFid;

#define AIC_FIQ_LOG_CNTP     BIT0
#define AIC_FIQ_LOG_CNTV     BIT1
#define AIC_FIQ_LOG_UNKNOWN  BIT2
#define AARCH64_SPSR_F       BIT6
#define ARCH_TIMER_FIRING(Ctl)  \
  (((Ctl) & (ARM_ARCH_TIMER_ENABLE | ARM_ARCH_TIMER_IMASK | ARM_ARCH_TIMER_ISTATUS)) == \
   (ARM_ARCH_TIMER_ENABLE | ARM_ARCH_TIMER_ISTATUS))

STATIC
EFI_HARDWARE_INTERRUPT_PROTOCOL  mAicProtocol;

// Global, not STATIC, and "used": its symbol stays in the .dll so a host that
// cannot halt the core can find the ring in memory.
volatile OPENBOOT_PC_SAMPLER  gOpenBootPcSampler __attribute__ ((used)) = {
  .Magic = OPENBOOT_PC_SAMPLER_MAGIC
};

STATIC
VOID
PcSamplerRecord (
  IN EFI_SYSTEM_CONTEXT  SystemContext
  )
{
  volatile OPENBOOT_PC_SAMPLE  *Sample;
  EFI_SYSTEM_CONTEXT_AARCH64   *Context;

  Context = SystemContext.SystemContextAArch64;
  Sample  = &gOpenBootPcSampler.Ring[gOpenBootPcSampler.Count % OPENBOOT_PC_SAMPLER_ENTRIES];
  Sample->Elr  = Context->ELR;
  Sample->Spsr = Context->SPSR;
  Sample->Lr   = Context->LR;
  Sample->Fp   = Context->FP;
  Sample->Sp   = Context->SP;
  gOpenBootPcSampler.Count = gOpenBootPcSampler.Count + 1;
}

STATIC
BOOLEAN
AicAddressValid (
  IN UINT64  Offset,
  IN UINTN   Die,
  IN UINT32  Stride,
  IN UINTN   WordIndex
  )
{
  UINT64  Address;

  if ((Die >= mHandoff->AicDieCount) ||
      (Offset > MAX_UINT64 - ((UINT64)Die * Stride)))
  {
    return FALSE;
  }
  Address = Offset + (UINT64)Die * Stride;
  if ((Address > MAX_UINT64 - (WordIndex * sizeof (UINT32))) ||
      (Address + WordIndex * sizeof (UINT32) > MAX_UINT64 - sizeof (UINT32)))
  {
    return FALSE;
  }
  return Address + WordIndex * sizeof (UINT32) + sizeof (UINT32) <= mHandoff->AicSize;
}

STATIC
EFI_STATUS
AicSourceLocation (
  IN HARDWARE_INTERRUPT_SOURCE  Source,
  OUT UINTN                     *Die,
  OUT UINTN                     *Irq
  )
{
  if (Source >= mSourceCount) {
    return EFI_UNSUPPORTED;
  }
  *Die = Source / mHandoff->AicIrqsPerDie;
  *Irq = Source % mHandoff->AicIrqsPerDie;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
AicMask (
  IN HARDWARE_INTERRUPT_SOURCE  Source,
  IN BOOLEAN                    Enable
  )
{
  UINTN   Die;
  UINTN   Irq;
  UINT64  Offset;
  UINT32  Stride;
  UINT64  Address;

  if (EFI_ERROR (AicSourceLocation (Source, &Die, &Irq))) {
    return EFI_UNSUPPORTED;
  }
  Offset = Enable ? mHandoff->AicMaskClearOffset : mHandoff->AicMaskSetOffset;
  Stride = Enable ? mHandoff->AicMaskClearStride : mHandoff->AicMaskSetStride;
  if (!AicAddressValid (Offset, Die, Stride, Irq / 32)) {
    return EFI_DEVICE_ERROR;
  }
  Address = mHandoff->AicBase + Offset + (UINT64)Die * Stride + (Irq / 32) * sizeof (UINT32);
  MmioWrite32 ((UINTN)Address, (UINT32)1U << (Irq % 32));
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
AicEnableInterruptSource (
  IN EFI_HARDWARE_INTERRUPT_PROTOCOL  *This,
  IN HARDWARE_INTERRUPT_SOURCE        Source
  )
{
  // The timer's own CTL.IMASK, which TimerDxe owns, gates the timer interrupt.
  if (Source == mTimerSource) {
    return EFI_SUCCESS;
  }
  return AicMask (Source, TRUE);
}

EFI_STATUS
EFIAPI
AicDisableInterruptSource (
  IN EFI_HARDWARE_INTERRUPT_PROTOCOL  *This,
  IN HARDWARE_INTERRUPT_SOURCE        Source
  )
{
  if (Source == mTimerSource) {
    return EFI_SUCCESS;
  }
  return AicMask (Source, FALSE);
}

EFI_STATUS
EFIAPI
AicGetInterruptSourceState (
  IN EFI_HARDWARE_INTERRUPT_PROTOCOL  *This,
  IN HARDWARE_INTERRUPT_SOURCE        Source,
  OUT BOOLEAN                         *InterruptState
  )
{
  UINTN   Die;
  UINTN   Irq;
  UINT64  Address;

  if (InterruptState == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  if (Source == mTimerSource) {
    *InterruptState = (mTimerHandler != NULL);
    return EFI_SUCCESS;
  }
  if (EFI_ERROR (AicSourceLocation (Source, &Die, &Irq))) {
    return EFI_UNSUPPORTED;
  }
  if (!AicAddressValid (mHandoff->AicMaskClearOffset, Die,
                        mHandoff->AicMaskClearStride, Irq / 32))
  {
    return EFI_DEVICE_ERROR;
  }
  Address = mHandoff->AicBase + mHandoff->AicMaskClearOffset +
            (UINT64)Die * mHandoff->AicMaskClearStride + (Irq / 32) * sizeof (UINT32);
  *InterruptState = (MmioRead32 ((UINTN)Address) & ((UINT32)1U << (Irq % 32))) != 0;
  return EFI_SUCCESS;
}

// Under OpenBoot's EL2: hvc FIQ_DONE retires the virtual IRQ (HCR_EL2.VI), and
// once the timer no longer fires EL2 lets the next one through.
STATIC
VOID
AicFiqDone (
  VOID
  )
{
  ARM_HVC_ARGS  Args = { .Arg0 = mFiqDoneFid };

  ArmCallHvc (&Args);
}

EFI_STATUS
EFIAPI
AicEndOfInterrupt (
  IN EFI_HARDWARE_INTERRUPT_PROTOCOL  *This,
  IN HARDWARE_INTERRUPT_SOURCE        Source
  )
{
  if (Source == mTimerSource) {
    // TimerDxe ends the tick before DxeCore's RestoreTPL unmasks I inside the
    // handler: a VI still set then is taken again at once (G2).
    if (mEl2Resident) {
      AicFiqDone ();
    }

    return EFI_SUCCESS;
  }
  // AIC IACK masks the line. EOI therefore re-enables that same source.
  return AicMask (Source, TRUE);
}

EFI_STATUS
EFIAPI
AicRegisterInterruptSource (
  IN EFI_HARDWARE_INTERRUPT_PROTOCOL  *This,
  IN HARDWARE_INTERRUPT_SOURCE        Source,
  IN HARDWARE_INTERRUPT_HANDLER       Handler
  )
{
  EFI_STATUS  Status;

  if (Source == mTimerSource) {
    if ((Handler == NULL) && (mTimerHandler == NULL)) {
      return EFI_INVALID_PARAMETER;
    }
    if ((Handler != NULL) && (mTimerHandler != NULL) && (mTimerHandler != Handler)) {
      return EFI_ALREADY_STARTED;
    }
    // TimerDxe registers its virtual, secure and non-secure IDs, all aliased
    // to this one source; the same callback is idempotent.
    mTimerHandler = Handler;
    return EFI_SUCCESS;
  }
  if (Source >= mSourceCount) {
    return EFI_UNSUPPORTED;
  }
  if ((Handler == NULL) && (mHandlers[Source] == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  if ((Handler != NULL) && (mHandlers[Source] != NULL) && (mHandlers[Source] != Handler)) {
    return EFI_ALREADY_STARTED;
  }
  if (Handler == NULL) {
    Status = AicMask (Source, FALSE);
    mHandlers[Source] = NULL;
    return Status;
  }

  mHandlers[Source] = Handler;
  return AicMask (Source, TRUE);
}

STATIC
VOID
EFIAPI
AicTimerHandler (
  IN EFI_EXCEPTION_TYPE   InterruptType,
  IN EFI_SYSTEM_CONTEXT   SystemContext
  );

STATIC
VOID
EFIAPI
AicIrqHandler (
  IN EFI_EXCEPTION_TYPE   InterruptType,
  IN EFI_SYSTEM_CONTEXT   SystemContext
  )
{
  UINT32  Event;
  UINTN   Iteration;
  UINTN   Source;
  UINTN   Die;

  // With IMO=1 physical IRQs go to EL2. The only IRQ delivered to the guest is its virtual timer.
  if (mEl2Resident) {
    AicTimerHandler (InterruptType, SystemContext);
    return;
  }

  PcSamplerRecord (SystemContext);
  for (Iteration = 0; Iteration < AIC_MAX_IACK_PER_ENTRY; ++Iteration) {
    Event = MmioRead32 ((UINTN)(mHandoff->AicBase + mHandoff->AicIackOffset));
    if ((Event & AIC_EVENT_TYPE_MASK) == 0) {
      return;
    }
    if ((Event & AIC_EVENT_TYPE_MASK) != AIC_EVENT_TYPE_HARDWARE) {
      DEBUG ((DEBUG_ERROR, "OpenBoot AIC: unsupported IACK event 0x%08x\n", Event));
      return;
    }

    Die = (Event >> AIC_EVENT_DIE_SHIFT) & 7U;
    Source = (Event & AIC_EVENT_IRQ_MASK) + Die * mHandoff->AicIrqsPerDie;
    if (Source >= mSourceCount) {
      DEBUG ((DEBUG_ERROR, "OpenBoot AIC: out-of-range source %u\n", Source));
      return;
    }
    if (mHandlers[Source] != NULL) {
      mHandlers[Source] (Source, SystemContext);
    } else {
      DEBUG ((DEBUG_ERROR, "OpenBoot AIC: masking spurious source %u\n", Source));
      AicMask (Source, FALSE);
    }
  }

  DEBUG ((DEBUG_ERROR, "OpenBoot AIC: IACK storm limit reached\n"));
}

// Deliver a firing timer to TimerDxe. TimerDxe runs on the virtual timer
// (ArmGenericTimerVirtCounterLib), so CNTV is the timer. Anything else gets
// masked, so an unhandled interrupt cannot dump-and-die or storm: an orphan
// timer gets CTL.IMASK. Under OpenBoot's EL2 every virtual IRQ ends with hvc
// FIQ_DONE, after the handler (the timer's EOI sends one more, before), and EL2
// owns the pending state. Without EL2, a source UEFI cannot acknowledge
// (no documented register) leaves FIQs masked in the interrupted context.
STATIC
VOID
EFIAPI
AicTimerHandler (
  IN EFI_EXCEPTION_TYPE   InterruptType,
  IN EFI_SYSTEM_CONTEXT   SystemContext
  )
{
  UINTN  Ctl;

  PcSamplerRecord (SystemContext);
  Ctl = ArmReadCntvCtl ();
  if (ARCH_TIMER_FIRING (Ctl)) {
    if (mTimerHandler != NULL) {
      mTimerHandler (mTimerSource, SystemContext);
    } else {
      ArmWriteCntvCtl (Ctl | ARM_ARCH_TIMER_IMASK);
      if ((mFiqLogged & AIC_FIQ_LOG_CNTV) == 0) {
        mFiqLogged |= AIC_FIQ_LOG_CNTV;
        DEBUG ((DEBUG_WARN, "OpenBoot AIC: CNTV interrupt with no timer handler, masked\n"));
      }
    }
  } else {
    Ctl = ArmReadCntpCtl ();
    if (ARCH_TIMER_FIRING (Ctl)) {
      ArmWriteCntpCtl (Ctl | ARM_ARCH_TIMER_IMASK);
      if ((mFiqLogged & AIC_FIQ_LOG_CNTP) == 0) {
        mFiqLogged |= AIC_FIQ_LOG_CNTP;
        DEBUG ((DEBUG_WARN, "OpenBoot AIC: CNTP interrupt (UEFI does not use CNTP), masked\n"));
      }
    } else {
      if (!mEl2Resident) {
        SystemContext.SystemContextAArch64->SPSR |= AARCH64_SPSR_F;
      }
      if ((mFiqLogged & AIC_FIQ_LOG_UNKNOWN) == 0) {
        mFiqLogged |= AIC_FIQ_LOG_UNKNOWN;
        DEBUG ((DEBUG_ERROR, "OpenBoot AIC: unknown interrupt source at 0x%lx\n",
                SystemContext.SystemContextAArch64->ELR));
      }
    }
  }

  if (mEl2Resident) {
    AicFiqDone ();
  }
}

STATIC
VOID
EFIAPI
AicExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  UINTN  Source;

  for (Source = 0; Source < mSourceCount; ++Source) {
    AicMask (Source, FALSE);
    mHandlers[Source] = NULL;
  }
  mTimerHandler = NULL;
}

EFI_STATUS
EFIAPI
OpenBootAicInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                    Status;
  CONST OPENBOOT_EL2_EXTENSION  *El2;

  mHandoff = OpenBootHandoffGet ();
  if ((mHandoff == NULL) || ((mHandoff->Flags & OPENBOOT_HANDOFF_HAS_AIC) == 0)) {
    return EFI_NOT_FOUND;
  }
  if ((mHandoff->AicIackOffset > MAX_UINT64 - sizeof (UINT32)) ||
      (mHandoff->AicIackOffset + sizeof (UINT32) > mHandoff->AicSize))
  {
    return EFI_DEVICE_ERROR;
  }

  El2 = OpenBootHandoffFindExtension (mHandoff, OPENBOOT_EXT_EL2);
  mEl2Resident = (El2 != NULL);
  if (mEl2Resident) {
    mFiqDoneFid = El2->FiqDoneFid;
  }

  mSourceCount = (UINTN)mHandoff->AicDieCount * mHandoff->AicIrqsPerDie;
  mTimerSource = mSourceCount;
  mHandlers = AllocateZeroPool (mSourceCount * sizeof (*mHandlers));
  if (mHandlers == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&mCpu);
  if (EFI_ERROR (Status)) {
    goto Error;
  }
  Status = mCpu->SetMemoryAttributes (
                    mCpu,
                    mHandoff->AicBase,
                    mHandoff->AicSize,
                    EFI_MEMORY_UC | EFI_MEMORY_XP
                    );
  if (EFI_ERROR (Status)) {
    goto Error;
  }
  Status = mCpu->RegisterInterruptHandler (mCpu, ARM_ARCH_EXCEPTION_IRQ, AicIrqHandler);
  if (EFI_ERROR (Status)) {
    goto Error;
  }
  if (!mEl2Resident) {
    Status = mCpu->RegisterInterruptHandler (mCpu, EXCEPT_AARCH64_FIQ, AicTimerHandler);
    if (EFI_ERROR (Status)) {
      goto Error;
    }
  }

  mAicProtocol.RegisterInterruptSource = AicRegisterInterruptSource;
  mAicProtocol.EnableInterruptSource = AicEnableInterruptSource;
  mAicProtocol.DisableInterruptSource = AicDisableInterruptSource;
  mAicProtocol.GetInterruptSourceState = AicGetInterruptSourceState;
  mAicProtocol.EndOfInterrupt = AicEndOfInterrupt;
  mHandle = NULL;
  Status = gBS->InstallProtocolInterface (
                  &mHandle,
                  &gHardwareInterruptProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  &mAicProtocol
                  );
  if (EFI_ERROR (Status)) {
    goto Error;
  }

  if (mHandoff->AicGlobalConfigOffset != 0) {
    if (mHandoff->AicGlobalConfigOffset > MAX_UINT32 - sizeof (UINT32) ||
        mHandoff->AicGlobalConfigOffset + sizeof (UINT32) > mHandoff->AicSize)
    {
      Status = EFI_DEVICE_ERROR;
      goto Error;
    }
    MmioOr32 ((UINTN)(mHandoff->AicBase + mHandoff->AicGlobalConfigOffset), 1U);
  }

  // AicTimerIrq is not used: the timer has no AIC line (timer-gtdt.md section 5).
  Status = PcdSet32S (PcdArmArchTimerSecIntrNum, (UINT32)mTimerSource);
  if (RETURN_ERROR (Status)) goto Error;
  Status = PcdSet32S (PcdArmArchTimerIntrNum, (UINT32)mTimerSource);
  if (RETURN_ERROR (Status)) goto Error;
  Status = PcdSet32S (PcdArmArchTimerVirtIntrNum, (UINT32)mTimerSource);
  if (RETURN_ERROR (Status)) goto Error;
  Status = PcdSet32S (PcdArmArchTimerHypIntrNum, 0);
  if (RETURN_ERROR (Status)) goto Error;

  Status = gBS->CreateEvent (
                  EVT_SIGNAL_EXIT_BOOT_SERVICES,
                  TPL_NOTIFY,
                  AicExitBootServices,
                  NULL,
                  &mExitBootServicesEvent
                  );
  if (EFI_ERROR (Status)) {
    goto Error;
  }
  return EFI_SUCCESS;

Error:
  if (mHandle != NULL) {
    gBS->UninstallProtocolInterface (mHandle, &gHardwareInterruptProtocolGuid, &mAicProtocol);
    mHandle = NULL;
  }
  if (mCpu != NULL) {
    mCpu->RegisterInterruptHandler (mCpu, ARM_ARCH_EXCEPTION_IRQ, NULL);
    if (!mEl2Resident) {
      mCpu->RegisterInterruptHandler (mCpu, EXCEPT_AARCH64_FIQ, NULL);
    }
  }
  FreePool (mHandlers);
  mHandlers = NULL;
  return Status;
}
