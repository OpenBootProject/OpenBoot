/** @file
  OpenBoot physical-presence answer for AuthVariableLib.

  Provisioning authority is the maintainer-approved FD plus the explicit one-shot
  boot request (PHASE-A-PLAN 1.1): physical presence is TRUE exactly when the
  handoff of this boot carries OPENBOOT_EXT_SECBOOT with REQ_ON. The OVMF
  UserPhysicalPresent()=TRUE dummy is deliberately not reused. On any other
  boot the authenticated-variable service keeps its normal posture (setup
  mode unauthenticated writes work; SecureBootEnable/CustomMode writes and
  user-mode key replacement require presence this library denies).

  Linked into VariableRuntimeDxe through AuthVariableLib; reads the handoff
  read-only.

  SPDX-License-Identifier: BSD-2-Clause-Patent
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <Library/PlatformSecureLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/DebugLib.h>

/* Compiled in as one translation unit: the provisioning driver is a separate
 * module, so the pure helpers can be shared this way without a new library
 * instance or INF-relative source paths. */
#include "../../Drivers/OpenBootSecureBootDxe/SecureBootLogic.c"

BOOLEAN
EFIAPI
UserPhysicalPresent (
  VOID
  )
{
  CONST OPENBOOT_UEFI_HANDOFF       *Handoff;
  CONST OPENBOOT_SECBOOT_EXTENSION  *SecBoot;

  Handoff = OpenBootHandoffGet ();
  if (Handoff == NULL) {
    return FALSE;
  }

  SecBoot = OpenBootHandoffFindExtension (Handoff, OPENBOOT_EXT_SECBOOT);
  return ObSbSecureBootRequested (SecBoot);
}
