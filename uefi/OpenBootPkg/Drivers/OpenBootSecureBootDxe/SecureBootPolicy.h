/** @file
  Declarations shared by the provisioning driver and the host integration
  test for the variable-policy locking of the trust state.

  SPDX-License-Identifier: BSD-2-Clause-Patent
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#ifndef OPENBOOT_SECURE_BOOT_POLICY_H_
#define OPENBOOT_SECURE_BOOT_POLICY_H_

#include <Uefi/UefiBaseType.h>
#include <Protocol/VariablePolicy.h>

EFI_STATUS
EFIAPI
ObSbLockTrustStateWithProtocol (
  IN EDKII_VARIABLE_POLICY_PROTOCOL  *Policy
  );

EFI_STATUS
EFIAPI
ObSbLockTrustState (
  VOID
  );

#endif
