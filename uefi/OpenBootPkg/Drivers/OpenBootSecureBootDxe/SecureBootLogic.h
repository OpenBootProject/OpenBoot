/** @file
  Pure helpers for the OpenBoot secure-boot provisioning driver.

  No DXE dependencies: only Base.h types and the handoff record, so the host
  test (uefi/tests/test_secure_boot.c) compiles this file directly.

  SPDX-License-Identifier: BSD-2-Clause-Patent
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#ifndef OPENBOOT_SECURE_BOOT_LOGIC_H_
#define OPENBOOT_SECURE_BOOT_LOGIC_H_

#include <Uefi/UefiBaseType.h>
#include <Uefi/UefiMultiPhase.h>
#include <Guid/ImageAuthentication.h>
#include <Guid/WinCertificate.h>
#include <OpenBootHandoff.h>

//
// Bounds-checked walk over one or more EFI_SIGNATURE_LIST structures.
// Counts signatures across all lists. Returns EFI_SUCCESS only when the
// buffer is exactly a sequence of well-formed lists (no trailing bytes,
// no size field ever exceeds the remaining buffer).
//
EFI_STATUS
EFIAPI
ObSbSigListValidate (
  IN  CONST UINT8  *Data,
  IN  UINTN        Size,
  OUT UINTN        *TotalEntries   OPTIONAL
  );

//
// TRUE when Data/Size is exactly one EFI_SIGNATURE_LIST with exactly one
// signature: the shape the PK variable must have (winload's CKS gate and
// the plan both require a single-entry PK).
//
BOOLEAN
EFIAPI
ObSbSigListIsSingleEntry (
  IN CONST UINT8  *Data,
  IN UINTN        Size
  );

//
// The one-shot decision: TRUE only for a well-formed record explicitly
// requesting ON. A NULL, unknown-version or non-ON record means OFF, which
// is always the safe direction.
//
BOOLEAN
EFIAPI
ObSbSecureBootRequested (
  IN CONST OPENBOOT_SECBOOT_EXTENSION  *SecBoot
  );

//
// Builds an EFI_VARIABLE_AUTHENTICATION_2 update for SetVariable: a fixed
// timestamp and a WIN_CERTIFICATE_UEFI_GUID with CertType gEfiCertPkcs7Guid
// and an empty certificate. AuthVariableLib accepts this shape without a
// signature in setup/custom mode (its AUTHINFO2_SIZE only reads TimeStamp
// and dwLength), which is how the compiled-in trust set enrolls without any
// private key. Buffer/BufferSize on input, total update size on output.
//
EFI_STATUS
EFIAPI
ObSbBuildTimeBasedUpdate (
  IN  CONST UINT8  *Payload,
  IN  UINTN        PayloadSize,
  OUT UINT8        *Buffer,
  IN  UINTN        BufferSize,
  OUT UINTN        *UpdateSize
  );

//
// The byte size ObSbBuildTimeBasedUpdate needs for PayloadSize payload bytes.
//
#define OB_SB_AUTH_UPDATE_SIZE(PayloadSize) \
  ((UINTN)OFFSET_OF (EFI_VARIABLE_AUTHENTICATION_2, AuthInfo) + \
   (UINTN)OFFSET_OF (WIN_CERTIFICATE_UEFI_GUID, CertData) + (UINTN)(PayloadSize))

//
// A8 passive bootmgfw trace (PHASE-A-PLAN 6 evidence lines). The DXE driver
// hashes the LoadImage file buffer with Sha256HashAll and runs these pure
// mappings over the result; keeping them here lets the host test drive the
// exact identity/claim rules without any crypto.
//

//
// The reviewed stock bootmgfw.efi SHA-256 as lowercase hex: the canonical
// input ./scratch/inputs/boot-26100/Boot/EFI/bootmgfw.efi
// (recon-bootmgfw.md 1.1, REPORT.md 4). A different on-disk hash is not
// identified as the reviewed bootmgfw; a newly reviewed hash replaces this
// constant only through review.
//
#define OB_SB_BOOTMGFW_SHA256_HEX \
  "fae47d78487e781aa06466775cb461adeb7ff7f887fe2c15295bb2eb4f4954e1"

//
// Lowercase-hex encode Digest[0..DigestSize) into Hex as 2*DigestSize
// characters plus a terminating NUL. Hex must hold 2*DigestSize+1 bytes.
//
VOID
EFIAPI
ObSbDigestToLowerHex (
  IN  CONST UINT8  *Digest,
  IN  UINTN        DigestSize,
  OUT CHAR8        *Hex
  );

//
// TRUE only when Hex is exactly OB_SB_BOOTMGFW_SHA256_HEX (case-sensitive):
// the identity claim behind the "bootmgfw.sha256=" line.
//
BOOLEAN
EFIAPI
ObSbHexIsReviewedBootmgfw (
  IN CONST CHAR8  *Hex
  );

//
// The "(db/dbx verification accepted)" suffix may be printed only when
// Secure Boot is ON (SecureBoot==1) and LoadImage returned success. Every
// other combination - OFF boot, EFI_ACCESS_DENIED, EFI_SECURITY_VIOLATION -
// must be logged differently and never claim acceptance.
//
BOOLEAN
EFIAPI
ObSbBootmgfwAccepted (
  IN UINT8        SecureBootMode,
  IN EFI_STATUS   LoadStatus
  );

#endif
