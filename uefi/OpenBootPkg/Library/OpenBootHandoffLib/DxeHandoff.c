/** @file
  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiDxe.h>
#include <Library/ArmHvcLib.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/HobLib.h>
#include <Library/OpenBootHandoffLib.h>

// The handoff HOB is validated in full here, once per driver image, before any driver reads a field. SEC's validator
// (OPENBOOT_HANDOFF_SEC_LITE) checks only the core header, the CRC, the record framing and the EL2 record: every other
// record's content check and the cross-record rules are left to this full validation.
// A HOB that fails is NULL for every consumer, as if there were no handoff.
STATIC CONST OPENBOOT_UEFI_HANDOFF  *mChecked;
STATIC CONST OPENBOOT_UEFI_HANDOFF  *mRefused;

// A missing or refused HOB leaves every consumer without a clock (AicDxe, GopDxe) and DXE dies before BDS: the machine would hang with EL2 never told.
// The first refusal reports to EL2 (HVC BOOT_FAIL, code "nothing started"; EL2 restarts and counts it, and the third in a row stops in the menu) and
// parks if EL2 does not take the machine.
STATIC BOOLEAN  mReported;

STATIC
VOID
ReportRefusedHandoff (
  VOID
  )
{
  ARM_HVC_ARGS  Args;

  if (mReported) {
    return;
  }

  mReported = TRUE;
  Args.Arg0 = OPENBOOT_HVC_FID_BOOT_FAIL;
  Args.Arg1 = OPENBOOT_BOOT_FAIL_NOTHING_STARTED;
  ArmCallHvc (&Args);
  CpuDeadLoop ();
}

CONST OPENBOOT_UEFI_HANDOFF *
EFIAPI
OpenBootHandoffGet (
  VOID
  )
{
  VOID                         *Hob;
  CONST OPENBOOT_UEFI_HANDOFF  *Handoff;
  EFI_STATUS                   Status;

  Hob = GetFirstGuidHob (&gOpenBootHandoffHobGuid);
  if ((Hob == NULL) || (GET_GUID_HOB_DATA_SIZE (Hob) < sizeof (OPENBOOT_UEFI_HANDOFF))) {
    ReportRefusedHandoff ();
    return NULL;
  }

  Handoff = (CONST OPENBOOT_UEFI_HANDOFF *)GET_GUID_HOB_DATA (Hob);
  if (Handoff == mChecked) {
    return Handoff;
  }

  if (Handoff == mRefused) {
    return NULL;
  }

  // The declared size is checked against the HOB before the validator reads TotalSize bytes of it.
  if (Handoff->TotalSize > GET_GUID_HOB_DATA_SIZE (Hob)) {
    Status = EFI_BAD_BUFFER_SIZE;
  } else {
    Status = OpenBootHandoffValidate (Handoff);
  }

  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "OpenBoot: the handoff HOB is invalid: %r\n", Status));
    mRefused = Handoff;
    ReportRefusedHandoff ();
    return NULL;
  }

  mChecked = Handoff;
  return Handoff;
}

VOID
EFIAPI
OpenBootHandoffSet (
  IN CONST OPENBOOT_UEFI_HANDOFF  *Handoff
  )
{
  // The DXE view is immutable and owned by the HOB list.
}
