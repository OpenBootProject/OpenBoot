/** @file
  ResetSystem binding to a runtime-safe raw EL2 OpenBoot reset callback.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiDxe.h>
#include <Guid/EventGroup.h>
#include <IndustryStandard/ArmStdSmc.h>
#include <Library/ArmHvcLib.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/ResetSystemLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeLib.h>

STATIC BOOLEAN                 mEl2Resident;
STATIC OPENBOOT_RESET_HANDLER  mResetHandler;
STATIC VOID                    *mResetContext;
STATIC EFI_EVENT               mResetVirtualEvent;

STATIC
VOID
EFIAPI
ResetVirtualAddressChange (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EfiConvertPointer (0, &mResetContext);
  EfiConvertPointer (0, (VOID **)&mResetHandler);
}

RETURN_STATUS
EFIAPI
OpenBootResetSystemLibConstructor (
  VOID
  )
{
  CONST OPENBOOT_UEFI_HANDOFF  *Handoff;

  Handoff = OpenBootHandoffGet ();
  mEl2Resident = (OpenBootHandoffFindExtension (Handoff, OPENBOOT_EXT_EL2) != NULL);
  if ((Handoff != NULL) && ((Handoff->Flags & OPENBOOT_HANDOFF_HAS_RESET) != 0)) {
    mResetContext = (VOID *)(UINTN)Handoff->ResetContext;
    mResetHandler = (OPENBOOT_RESET_HANDLER)(UINTN)Handoff->ResetHandler;
  }
  if (mResetHandler != NULL) {
    return gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  ResetVirtualAddressChange,
                  NULL,
                  &gEfiEventVirtualAddressChangeGuid,
                  &mResetVirtualEvent
                  );
  }
  return RETURN_SUCCESS;
}

STATIC
VOID
InvokeReset (
  IN UINT32  ResetType
  )
{
  INT32  Result;

  // Under OpenBoot's EL2 a reset is PSCI over hvc, which involves no pointer and so also works after
  // SetVirtualAddressMap. Shutdown is type 2; cold, warm and platform-specific all reset.
  if (mEl2Resident) {
    ARM_HVC_ARGS  Args = {
      .Arg0 = (ResetType == 2) ? ARM_SMC_ID_PSCI_SYSTEM_OFF : ARM_SMC_ID_PSCI_SYSTEM_RESET
    };

    ArmCallHvc (&Args);
    DEBUG ((DEBUG_ERROR, "OpenBoot: reset type %u returned from hvc\n", ResetType));
    CpuDeadLoop ();
  }
  if (mResetHandler == NULL) {
    DEBUG ((DEBUG_ERROR, "OpenBoot: reset type %u is not available\n", ResetType));
    CpuDeadLoop ();
  }
  Result = mResetHandler (mResetContext, ResetType);
  DEBUG ((DEBUG_ERROR, "OpenBoot: reset type %u returned %d unexpectedly\n", ResetType, Result));
  CpuDeadLoop ();
}

VOID
EFIAPI
ResetCold (
  VOID
  )
{
  InvokeReset (0);
}

VOID
EFIAPI
ResetWarm (
  VOID
  )
{
  InvokeReset (1);
}

VOID
EFIAPI
ResetShutdown (
  VOID
  )
{
  InvokeReset (2);
}

VOID
EFIAPI
ResetPlatformSpecific (
  IN UINTN  DataSize,
  IN VOID   *ResetData
  )
{
  InvokeReset (3);
}

VOID
EFIAPI
ResetSystem (
  IN EFI_RESET_TYPE  ResetType,
  IN EFI_STATUS      ResetStatus,
  IN UINTN           DataSize,
  IN VOID            *ResetData OPTIONAL
  )
{
  switch (ResetType) {
    case EfiResetCold:
      ResetCold ();
      break;
    case EfiResetWarm:
      ResetWarm ();
      break;
    case EfiResetShutdown:
      ResetShutdown ();
      break;
    case EfiResetPlatformSpecific:
      ResetPlatformSpecific (DataSize, ResetData);
      break;
    default:
      DEBUG ((DEBUG_ERROR, "OpenBoot: invalid reset type %u\n", ResetType));
      CpuDeadLoop ();
  }
}
