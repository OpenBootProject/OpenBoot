/** @file
  Variable-policy locking of the secure-boot trust and mode state.

  Shared by the provisioning driver (UEFI build) and the host integration
  test (uefi/tests/test_secure_boot_authvar.c), which links this file against
  the real edk2 VariablePolicyLib and AuthVariableLib. The entry point takes
  the EDK II variable policy protocol; no global state, no gBS.

  Every variable that determines the trust posture is locked with LOCK_NOW:
  PK/KEK/db/dbx/dbt (the trust set), SecureBoot/SetupMode/SecureBootEnable/
  CustomMode (the mode state) and DeployedMode/AuditMode (the deployed/
  audit reporting). Servicing stays possible only through a later
  maintainer-approved FD update, the Phase-A model; runtime replacement, with or
  without authentication, is refused.

  SPDX-License-Identifier: BSD-2-Clause-Patent
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiDxe.h>
#include <Library/BaseLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/BaseMemoryLib.h>
#include <Protocol/VariablePolicy.h>
#include <Guid/GlobalVariable.h>
#include <Guid/AuthenticatedVariableFormat.h>
#include <Guid/ImageAuthentication.h>

/* gBS comes from UefiBootServicesTableLib in the DXE build and from the
 * host harness; the declaration is identical in both. */
extern EFI_BOOT_SERVICES  *gBS;

//
// One LOCK_NOW policy. MinSize/MaxSize open, no attribute mask: a pure lock
// of the current value against runtime replacement.
//
STATIC
EFI_STATUS
ObSbLockOneVariable (
  IN EDKII_VARIABLE_POLICY_PROTOCOL  *Policy,
  IN EFI_GUID                        *Namespace,
  IN CHAR16                          *Name
  )
{
  EFI_STATUS             Status;
  VARIABLE_POLICY_ENTRY  *Entry;
  UINTN                  NameSize;
  UINTN                  EntrySize;

  NameSize  = StrSize (Name);
  EntrySize = sizeof (VARIABLE_POLICY_ENTRY) + NameSize;
  Entry     = AllocateZeroPool (EntrySize);
  if (Entry == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Entry->Version            = VARIABLE_POLICY_ENTRY_REVISION;
  Entry->Size               = (UINT16)EntrySize;
  Entry->OffsetToName       = sizeof (VARIABLE_POLICY_ENTRY);
  Entry->Namespace          = *Namespace;
  Entry->MinSize            = VARIABLE_POLICY_NO_MIN_SIZE;
  Entry->MaxSize            = VARIABLE_POLICY_NO_MAX_SIZE;
  Entry->AttributesMustHave = VARIABLE_POLICY_NO_MUST_ATTR;
  Entry->AttributesCantHave = VARIABLE_POLICY_NO_CANT_ATTR;
  Entry->LockPolicyType     = VARIABLE_POLICY_TYPE_LOCK_NOW;
  CopyMem ((UINT8 *)Entry + Entry->OffsetToName, Name, NameSize);

  Status = Policy->RegisterVariablePolicy (Entry);
  FreePool (Entry);
  return Status;
}

/**
  Lock the full trust and mode state with LOCK_NOW policies.

  The policy engine refuses these writes even for variables that do not
  exist yet (e.g. PK on an OFF boot), so the setup-mode unauthenticated write
  path in AuthVariableLib cannot install a caller-selected trust set behind
  the maintainer's back: that is the material gate this lock exists for.

  Called both after ON provisioning (driver ON path) and immediately on an
  OFF boot (driver OFF path), always before BDS hands control to a loader.

  @param[in] Policy  The EDK II variable policy protocol.

  @retval EFI_SUCCESS  Every policy registered.
  @return              The first registration error; the caller decides
                      whether to park (the driver parks, both paths).
**/
EFI_STATUS
EFIAPI
ObSbLockTrustStateWithProtocol (
  IN EDKII_VARIABLE_POLICY_PROTOCOL  *Policy
  )
{
  EFI_STATUS  Status;

  Status = ObSbLockOneVariable (Policy, &gEfiGlobalVariableGuid, EFI_PLATFORM_KEY_NAME);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = ObSbLockOneVariable (Policy, &gEfiGlobalVariableGuid, EFI_KEY_EXCHANGE_KEY_NAME);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = ObSbLockOneVariable (Policy, &gEfiImageSecurityDatabaseGuid, EFI_IMAGE_SECURITY_DATABASE);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = ObSbLockOneVariable (Policy, &gEfiImageSecurityDatabaseGuid, EFI_IMAGE_SECURITY_DATABASE1);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = ObSbLockOneVariable (Policy, &gEfiImageSecurityDatabaseGuid, EFI_IMAGE_SECURITY_DATABASE2);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = ObSbLockOneVariable (Policy, &gEfiGlobalVariableGuid, EFI_SECURE_BOOT_MODE_NAME);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = ObSbLockOneVariable (Policy, &gEfiGlobalVariableGuid, EFI_SETUP_MODE_NAME);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = ObSbLockOneVariable (Policy, &gEfiSecureBootEnableDisableGuid, EFI_SECURE_BOOT_ENABLE_NAME);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = ObSbLockOneVariable (Policy, &gEfiCustomModeEnableGuid, EFI_CUSTOM_MODE_NAME);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = ObSbLockOneVariable (Policy, &gEfiGlobalVariableGuid, L"DeployedMode");
  if (EFI_ERROR (Status)) {
    return Status;
  }

  return ObSbLockOneVariable (Policy, &gEfiGlobalVariableGuid, L"AuditMode");
}

/**
  Locate the policy protocol and lock the trust state. Convenience wrapper
  for the DXE driver; the host test uses ObSbLockTrustStateWithProtocol.
**/
EFI_STATUS
EFIAPI
ObSbLockTrustState (
  VOID
  )
{
  EDKII_VARIABLE_POLICY_PROTOCOL  *Policy;
  EFI_STATUS                      Status;

  Status = gBS->LocateProtocol (&gEdkiiVariablePolicyProtocolGuid, NULL, (VOID **)&Policy);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  return ObSbLockTrustStateWithProtocol (Policy);
}
