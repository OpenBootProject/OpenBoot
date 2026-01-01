/** @file
  OpenBoot secure-boot provisioning driver (capability-gated, PHASE-A-PLAN 1.3/1.4).

  Compiled into the FD only when the platform builds with SECURE_BOOT_ENABLE.
  On every boot it reads the one-shot volatile request from the handoff
  (OPENBOOT_EXT_SECBOOT):

  OFF (no record or REQ_OFF): publish read-only DeployedMode=0/AuditMode=0
  and lock the whole trust and mode state (PK/KEK/db/dbx/dbt,
  SecureBoot/SetupMode/SecureBootEnable/CustomMode, DeployedMode/AuditMode)
  with LOCK_NOW policies before BDS. PK stays absent, AuthVariableLib leaves
  the platform in setup mode, SecureBoot=0, and DxeImageVerificationLib
  skips verification: the stock boot path. The lock is what makes "OFF"
  trustworthy in a capability-enabled FD: without it, the setup-mode
  unauthenticated write path would accept a caller-selected PK and trust set
  without the maintainer's one-shot gate.

  ON (REQ_ON, this boot only): enroll the compiled-in reviewed trust set
  (db, dbx, KEK, then SecureBootEnable=1, PK last - the plan's order) through
  the setup-mode variable path, verify the resulting mode state
  (SecureBoot=1, SetupMode=0), publish DeployedMode=1/AuditMode=0, and lock
  the trust and mode variables with the EDK II variable policy engine before
  BDS. Any failure is fail-closed: the failure is logged and the firmware
  parks; there is no fallback to an insecure boot after an ON request.

  Provisioning authority is the maintainer-approved FD plus this explicit one-shot
  request; no private key ever takes part (SecureBootLogic.c builds the
  empty-PKCS7 AUTHINFO2 wrapper the setup path accepts).

  SPDX-License-Identifier: BSD-2-Clause-Patent
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiDxe.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Protocol/VariablePolicy.h>
#include <Guid/GlobalVariable.h>
#include <Guid/ImageAuthentication.h>
#include <Guid/AuthenticatedVariableFormat.h>

#include "SecureBootLogic.h"
#include "SecureBootPolicy.h"
#include "SecureBootTrace.h"
#include "SecureBootCerts.inc"

#define OB_SB_ENROLL_ATTRIBUTES  (EFI_VARIABLE_NON_VOLATILE | \
                                  EFI_VARIABLE_BOOTSERVICE_ACCESS | \
                                  EFI_VARIABLE_RUNTIME_ACCESS | \
                                  EFI_VARIABLE_TIME_BASED_AUTHENTICATED_WRITE_ACCESS)

#define OB_SB_MODE_ATTRIBUTES  (EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS)

//
// Logging and the fail-closed park. The plan's rule: an ON provisioning or
// verification failure must not start Windows and must never degrade into an
// insecure boot.
//
STATIC
VOID
EFIAPI
ObSbFailClosed (
  IN CONST CHAR16  *What,
  IN EFI_STATUS    Status
  )
{
  DEBUG ((DEBUG_ERROR, "ob-secure-boot: %s failed: %r - parking, Windows is not started\n", What, Status));
  CpuDeadLoop ();
}

//
// Read a UINT8 mode variable; EFI_NOT_FOUND maps to the caller's default so
// an absent variable never reads as a secure state.
//
STATIC
EFI_STATUS
ObSbReadMode8 (
  IN  CHAR16    *Name,
  IN  EFI_GUID  *Guid,
  OUT UINT8     *Value
  )
{
  UINTN  Size;

  *Value = 0;
  Size   = sizeof (*Value);
  return gRT->GetVariable (Name, Guid, NULL, &Size, Value);
}

STATIC
EFI_STATUS
ObSbPublishModes (
  IN UINT32  DeployedMode,
  IN UINT32  AuditMode
  )
{
  EFI_STATUS  Status;

  Status = gRT->SetVariable (
                  L"DeployedMode",
                  &gEfiGlobalVariableGuid,
                  OB_SB_MODE_ATTRIBUTES,
                  sizeof (DeployedMode),
                  &DeployedMode
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gRT->SetVariable (
                  L"AuditMode",
                  &gEfiGlobalVariableGuid,
                  OB_SB_MODE_ATTRIBUTES,
                  sizeof (AuditMode),
                  &AuditMode
                  );
  return Status;
}

//
// The variable-policy locking of the trust and mode state lives in
// SecureBootPolicy.c, shared with the host integration test that proves the
// locks against the real AuthVariableLib and VariablePolicyLib.
//
//
// Enroll one compiled-in signature list through the setup-mode authenticated
// path (SecureBootLogic.c builds the AUTHINFO2 wrapper).
//
STATIC
EFI_STATUS
ObSbEnroll (
  IN CHAR16         *Name,
  IN EFI_GUID       *Guid,
  IN CONST UINT8    *SigList,
  IN UINTN          SigListSize
  )
{
  EFI_STATUS  Status;
  UINTN       UpdateSize;
  UINT8       *Update;

  UpdateSize = 0;
  Status     = ObSbBuildTimeBasedUpdate (SigList, SigListSize, NULL, 0, &UpdateSize);
  if (Status != EFI_BUFFER_TOO_SMALL) {
    return EFI_ABORTED;
  }

  Update = AllocatePool (UpdateSize);
  if (Update == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = ObSbBuildTimeBasedUpdate (SigList, SigListSize, Update, UpdateSize, &UpdateSize);
  if (EFI_ERROR (Status)) {
    FreePool (Update);
    return Status;
  }

  Status = gRT->SetVariable (Name, Guid, OB_SB_ENROLL_ATTRIBUTES, UpdateSize, Update);
  FreePool (Update);
  return Status;
}

STATIC
VOID
ObSbProvisionOn (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       SecureBoot;
  UINT8       SetupMode;
  UINT8       SecureBootEnable;
  UINT8       Enable;

  DEBUG ((DEBUG_INFO, "ob-secure-boot: one-shot ON, provisioning the compiled-in trust set\n"));

  //
  // The plan's order: db, dbx, KEK, then the enable, PK last. The platform is
  // in setup mode here (PK absent at AuthVariableLib init), so these writes
  // are accepted unauthenticated; every step is checked and any error parks
  // the boot (fail-closed).
  //
  Status = ObSbEnroll (L"db", &gEfiImageSecurityDatabaseGuid, mOpenBootDbSigList, mOpenBootDbSigListSize);
  if (EFI_ERROR (Status)) {
    ObSbFailClosed (L"enroll db", Status);
  }

  Status = ObSbEnroll (L"dbx", &gEfiImageSecurityDatabaseGuid, mOpenBootDbxSigList, mOpenBootDbxSigListSize);
  if (EFI_ERROR (Status)) {
    ObSbFailClosed (L"enroll dbx", Status);
  }

  Status = ObSbEnroll (L"KEK", &gEfiGlobalVariableGuid, mOpenBootKekSigList, mOpenBootKekSigListSize);
  if (EFI_ERROR (Status)) {
    ObSbFailClosed (L"enroll KEK", Status);
  }

  Enable = 1;
  Status = gRT->SetVariable (
                  EFI_SECURE_BOOT_ENABLE_NAME,
                  &gEfiSecureBootEnableDisableGuid,
                  EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS,
                  sizeof (Enable),
                  &Enable
                  );
  if (EFI_ERROR (Status)) {
    ObSbFailClosed (L"set SecureBootEnable", Status);
  }

  Status = ObSbEnroll (L"PK", &gEfiGlobalVariableGuid, mOpenBootPkSigList, mOpenBootPkSigListSize);
  if (EFI_ERROR (Status)) {
    ObSbFailClosed (L"enroll PK", Status);
  }

  //
  // Verify the resulting mode state before claiming it; readback, never
  // assumption (the AuthVariableLib default-on trap is about PK at init, not
  // this post-init provisioning path).
  //
  if (EFI_ERROR (ObSbReadMode8 (EFI_SECURE_BOOT_MODE_NAME, &gEfiGlobalVariableGuid, &SecureBoot)) ||
      (SecureBoot != 1))
  {
    ObSbFailClosed (L"verify SecureBoot==1", EFI_SECURITY_VIOLATION);
  }

  if (EFI_ERROR (ObSbReadMode8 (EFI_SETUP_MODE_NAME, &gEfiGlobalVariableGuid, &SetupMode)) ||
      (SetupMode != 0))
  {
    ObSbFailClosed (L"verify SetupMode==0", EFI_SECURITY_VIOLATION);
  }

  if (EFI_ERROR (ObSbReadMode8 (EFI_SECURE_BOOT_ENABLE_NAME, &gEfiSecureBootEnableDisableGuid, &SecureBootEnable)) ||
      (SecureBootEnable != 1))
  {
    ObSbFailClosed (L"verify SecureBootEnable==1", EFI_SECURITY_VIOLATION);
  }

  //
  // This tree has no deployed/audit-mode producer (recon-phase-a-uefi.md 5):
  // publish both with the plan's ON semantics, then lock them with the rest.
  //
  Status = ObSbPublishModes (1, 0);
  if (EFI_ERROR (Status)) {
    ObSbFailClosed (L"publish DeployedMode/AuditMode", Status);
  }

  Status = ObSbLockTrustState ();
  if (EFI_ERROR (Status)) {
    ObSbFailClosed (L"lock the trust state", Status);
  }

  DEBUG ((
    DEBUG_INFO,
    "ob-secure-boot: ON  SecureBoot=%d SetupMode=%d SecureBootEnable=%d DeployedMode=1 AuditMode=0 "
    "(db=%d entries incl. owner+MS, dbx=%d SHA-256 revocations, KEK=owner+MS 2011+2023, PK=one owner X.509)\n",
    SecureBoot,
    SetupMode,
    SecureBootEnable,
    3,
    22
    ));
}

STATIC
VOID
ObSbProvisionOff (
  VOID
  )
{
  EFI_STATUS  Status;

  //
  // Stock boot behavior: PK stays absent, setup mode, SecureBoot=0, image
  // verification skipped. Publish the read-only mode pair with the plan's
  // OFF values, then lock the WHOLE trust and mode state (PK/KEK/db/dbx/dbt,
  // SecureBoot/SetupMode/SecureBootEnable/CustomMode, DeployedMode/AuditMode)
  // before BDS. Without this lock the capability-enabled OFF boot would sit
  // in setup mode with unauthenticated PK/KEK/db/dbx writes open to any
  // caller, and a caller-selected PK would flip the platform into user mode
  // with attacker-chosen trust (review finding; the host integration test
  // uefi/tests/test_secure_boot_authvar.c proves the refusal through the
  // real AuthVariableLib). A lock failure means the trust state cannot be
  // guaranteed, so the boot parks, never boots unsecured.
  //
  Status = ObSbPublishModes (0, 0);
  if (EFI_ERROR (Status)) {
    ObSbFailClosed (L"publish OFF DeployedMode/AuditMode", Status);
  }

  Status = ObSbLockTrustState ();
  if (EFI_ERROR (Status)) {
    ObSbFailClosed (L"lock the trust state on the OFF boot", Status);
  }

  DEBUG ((DEBUG_INFO, "ob-secure-boot: OFF (stock boot, SecureBoot=0 SetupMode=1, trust state locked)\n"));
}

/**
  Entry point: read the one-shot request and provision accordingly.

  @param[in]  ImageHandle   The firmware-allocated handle for this image.
  @param[in]  SystemTable   A pointer to the EFI system table.

  @retval EFI_SUCCESS  The provisioning decision was applied (ON provisioning
                       failures never return; they park the CPU fail-closed).
**/
EFI_STATUS
EFIAPI
OpenBootSecureBootDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  CONST OPENBOOT_UEFI_HANDOFF        *Handoff;
  CONST OPENBOOT_SECBOOT_EXTENSION   *SecBoot;
  BOOLEAN                            Requested;
  EFI_STATUS                         Status;

  Handoff = OpenBootHandoffGet ();
  SecBoot = (Handoff == NULL) ? NULL :
            OpenBootHandoffFindExtension (Handoff, OPENBOOT_EXT_SECBOOT);
  Requested = ObSbSecureBootRequested (SecBoot);

  //
  // Sanity-check the compiled-in trust set on every boot (bounds; PK shape).
  // Corrupt blobs with an ON request are fail-closed; with OFF they are
  // unused, logged and the stock path runs untouched.
  //
  Status = ObSbSigListValidate (mOpenBootKekSigList, mOpenBootKekSigListSize, NULL);
  if (!EFI_ERROR (Status)) {
    Status = ObSbSigListValidate (mOpenBootDbSigList, mOpenBootDbSigListSize, NULL);
  }
  if (!EFI_ERROR (Status)) {
    Status = ObSbSigListValidate (mOpenBootDbxSigList, mOpenBootDbxSigListSize, NULL);
  }
  if (!EFI_ERROR (Status) && !ObSbSigListIsSingleEntry (mOpenBootPkSigList, mOpenBootPkSigListSize)) {
    Status = EFI_SECURITY_VIOLATION;
  }

  if (EFI_ERROR (Status)) {
    if (Requested) {
      ObSbFailClosed (L"validate the compiled-in trust set", Status);
    }

    DEBUG ((DEBUG_ERROR, "ob-secure-boot: compiled-in trust set malformed (%r), unused on the OFF path\n", Status));
  }

  if (Requested) {
    ObSbProvisionOn ();
  } else {
    ObSbProvisionOff ();
  }

  //
  // A8 (PHASE-A-PLAN 6): passive, read-only bootmgfw trace for the hardware
  // gate. Wraps gBS->LoadImage/StartImage (original services always called,
  // original status returned); hashes only the file buffer BDS hands to
  // LoadImage and prints identity/verification/handoff lines. The SecureBoot
  // mode for the acceptance claim is read back here, after provisioning and
  // locking, not assumed.
  //
  UINT8 SecureBootMode;

  if (EFI_ERROR (ObSbReadMode8 (EFI_SECURE_BOOT_MODE_NAME, &gEfiGlobalVariableGuid, &SecureBootMode))) {
    SecureBootMode = 0;
  }

  ObSbBootmgfwTraceInstall (SecureBootMode);

  return EFI_SUCCESS;
}
