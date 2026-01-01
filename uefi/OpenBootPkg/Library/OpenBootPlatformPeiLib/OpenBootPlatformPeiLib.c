/** @file
  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiPei.h>
#include <Library/HobLib.h>
#include <Library/OpenBootHandoffLib.h>

EFI_STATUS
EFIAPI
PlatformPeim (
  VOID
  )
{
  CONST OPENBOOT_UEFI_HANDOFF  *Handoff;

  Handoff = OpenBootHandoffGet ();
  if (Handoff == NULL) {
    return EFI_NOT_FOUND;
  }

  BuildFvHob (Handoff->FvBase, Handoff->FvSize);
  return EFI_SUCCESS;
}
