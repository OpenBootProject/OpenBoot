/** @file
  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <Library/OpenBootHandoffLib.h>

STATIC CONST OPENBOOT_UEFI_HANDOFF  *mHandoff;

CONST OPENBOOT_UEFI_HANDOFF *
EFIAPI
OpenBootHandoffGet (
  VOID
  )
{
  return mHandoff;
}

VOID
EFIAPI
OpenBootHandoffSet (
  IN CONST OPENBOOT_UEFI_HANDOFF  *Handoff
  )
{
  mHandoff = Handoff;
}
