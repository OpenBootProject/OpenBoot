/** @file
  Access and validation for the raw EL2 OpenBoot handoff.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#ifndef OPENBOOT_HANDOFF_LIB_H_
#define OPENBOOT_HANDOFF_LIB_H_

#include <OpenBootHandoff.h>

CONST OPENBOOT_UEFI_HANDOFF *
EFIAPI
OpenBootHandoffGet (
  VOID
  );

VOID
EFIAPI
OpenBootHandoffSet (
  IN CONST OPENBOOT_UEFI_HANDOFF  *Handoff
  );

EFI_STATUS
EFIAPI
OpenBootHandoffValidate (
  IN CONST OPENBOOT_UEFI_HANDOFF  *Handoff
  );

CONST VOID *
EFIAPI
OpenBootHandoffFindExtension (
  IN CONST OPENBOOT_UEFI_HANDOFF  *Handoff,
  IN UINT32                       Type
  );

//
// The next record of Type after Previous, in handoff order. Previous == NULL
// returns the first, like OpenBootHandoffFindExtension.
//
CONST OPENBOOT_EXTENSION_HEADER *
EFIAPI
OpenBootHandoffFindNextExtension (
  IN CONST OPENBOOT_UEFI_HANDOFF       *Handoff,
  IN UINT32                            Type,
  IN CONST OPENBOOT_EXTENSION_HEADER   *Previous
  );

#endif
