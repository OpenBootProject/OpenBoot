/** @file
  Pure helpers for the OpenBoot secure-boot provisioning driver.

  SPDX-License-Identifier: BSD-2-Clause-Patent
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include "SecureBootLogic.h"

//
// The fixed timestamp of compiled-in enrollment updates. Only the monotonic-
// ity rules inside AuthVariableLib ever read it; a constant keeps the FD
// byte-identical between builds of the same trust set.
//
#define OB_SB_ENROLL_YEAR   2026
#define OB_SB_ENROLL_MONTH  11
#define OB_SB_ENROLL_DAY    15

EFI_STATUS
EFIAPI
ObSbSigListValidate (
  IN  CONST UINT8  *Data,
  IN  UINTN        Size,
  OUT UINTN        *TotalEntries   OPTIONAL
  )
{
  UINTN   Offset;
  UINTN   Entries;

  if ((Data == NULL) || (Size == 0)) {
    return EFI_INVALID_PARAMETER;
  }

  Offset  = 0;
  Entries = 0;

  while (Offset < Size) {
    CONST EFI_SIGNATURE_LIST  *List;
    UINTN                     ListSize;
    UINTN                     SigSize;
    UINTN                     SigHeaderSize;
    UINTN                     Remaining;

    if (Size - Offset < sizeof (EFI_SIGNATURE_LIST)) {
      return EFI_INVALID_PARAMETER;
    }

    List          = (CONST EFI_SIGNATURE_LIST *)(Data + Offset);
    ListSize      = List->SignatureListSize;
    SigHeaderSize = List->SignatureHeaderSize;
    SigSize       = List->SignatureSize;

    if ((ListSize < sizeof (EFI_SIGNATURE_LIST)) ||
        (ListSize > Size - Offset))
    {
      return EFI_INVALID_PARAMETER;
    }

    if (SigSize < sizeof (EFI_GUID)) {
      return EFI_INVALID_PARAMETER;
    }

    if (SigHeaderSize > ListSize - sizeof (EFI_SIGNATURE_LIST)) {
      return EFI_INVALID_PARAMETER;
    }

    Remaining = ListSize - sizeof (EFI_SIGNATURE_LIST) - SigHeaderSize;
    if ((Remaining % SigSize) != 0) {
      return EFI_INVALID_PARAMETER;
    }

    Entries += Remaining / SigSize;
    Offset  += ListSize;
  }

  if (TotalEntries != NULL) {
    *TotalEntries = Entries;
  }

  return EFI_SUCCESS;
}

BOOLEAN
EFIAPI
ObSbSigListIsSingleEntry (
  IN CONST UINT8  *Data,
  IN UINTN        Size
  )
{
  EFI_STATUS  Status;
  UINTN       Entries;

  Status = ObSbSigListValidate (Data, Size, &Entries);
  if (EFI_ERROR (Status) || (Entries != 1)) {
    return FALSE;
  }

  // Exactly one list must carry it: a walk ending exactly at Size with
  // a single entry in the first list can still hide a second empty list,
  // which ObSbSigListValidate accepts but a PK must not have.
  if (Size < sizeof (EFI_SIGNATURE_LIST)) {
    return FALSE;
  }

  return ((CONST EFI_SIGNATURE_LIST *)Data)->SignatureListSize == Size;
}

BOOLEAN
EFIAPI
ObSbSecureBootRequested (
  IN CONST OPENBOOT_SECBOOT_EXTENSION  *SecBoot
  )
{
  return (SecBoot != NULL) &&
         (SecBoot->Version == OPENBOOT_SECBOOT_VERSION) &&
         (SecBoot->Request == OPENBOOT_SECBOOT_REQ_ON);
}

EFI_STATUS
EFIAPI
ObSbBuildTimeBasedUpdate (
  IN  CONST UINT8  *Payload,
  IN  UINTN        PayloadSize,
  OUT UINT8        *Buffer,
  IN  UINTN        BufferSize,
  OUT UINTN        *UpdateSize
  )
{
  EFI_VARIABLE_AUTHENTICATION_2  *Update;
  UINTN                          Required;

  if ((Payload == NULL) || (PayloadSize == 0) ||
      (UpdateSize == NULL) || ((Buffer == NULL) && (BufferSize != 0)))
  {
    return EFI_INVALID_PARAMETER;
  }

  Required = OB_SB_AUTH_UPDATE_SIZE (PayloadSize);
  *UpdateSize = Required;

  if ((Buffer == NULL) || (BufferSize < Required)) {
    return EFI_BUFFER_TOO_SMALL;
  }

  Update                    = (EFI_VARIABLE_AUTHENTICATION_2 *)Buffer;
  Update->TimeStamp.Year    = OB_SB_ENROLL_YEAR;
  Update->TimeStamp.Month   = OB_SB_ENROLL_MONTH;
  Update->TimeStamp.Day     = OB_SB_ENROLL_DAY;
  Update->TimeStamp.Hour    = 0;
  Update->TimeStamp.Minute  = 0;
  Update->TimeStamp.Second  = 0;
  Update->TimeStamp.Pad1    = 0;
  Update->TimeStamp.Nanosecond = 0;
  Update->TimeStamp.TimeZone = 0;
  Update->TimeStamp.Daylight = 0;
  Update->TimeStamp.Pad2    = 0;

  Update->AuthInfo.Hdr.dwLength         = OFFSET_OF (WIN_CERTIFICATE_UEFI_GUID, CertData);
  Update->AuthInfo.Hdr.wRevision        = 0x0200;
  Update->AuthInfo.Hdr.wCertificateType = WIN_CERT_TYPE_EFI_GUID;
  CopyGuid (&Update->AuthInfo.CertType, &gEfiCertPkcs7Guid);

  CopyMem (Update->AuthInfo.CertData, Payload, PayloadSize);
  return EFI_SUCCESS;
}

//
// A8 passive bootmgfw trace: pure identity/claim mappings over the SHA-256
// the DXE driver computes with Sha256HashAll (host test drives these without
// any crypto dependency).
//

VOID
EFIAPI
ObSbDigestToLowerHex (
  IN  CONST UINT8  *Digest,
  IN  UINTN        DigestSize,
  OUT CHAR8        *Hex
  )
{
  STATIC CONST CHAR8  Lower[] = "0123456789abcdef";
  UINTN               Index;

  for (Index = 0; Index < DigestSize; Index++) {
    Hex[Index * 2]     = Lower[Digest[Index] >> 4];
    Hex[Index * 2 + 1] = Lower[Digest[Index] & 0x0F];
  }

  Hex[DigestSize * 2] = '\0';
}

BOOLEAN
EFIAPI
ObSbHexIsReviewedBootmgfw (
  IN CONST CHAR8  *Hex
  )
{
  UINTN  Index;

  if (Hex == NULL) {
    return FALSE;
  }

  for (Index = 0; Index < sizeof (OB_SB_BOOTMGFW_SHA256_HEX) - 1; Index++) {
    if (Hex[Index] != OB_SB_BOOTMGFW_SHA256_HEX[Index]) {
      return FALSE;
    }
  }

  return Hex[Index] == '\0';
}

BOOLEAN
EFIAPI
ObSbBootmgfwAccepted (
  IN UINT8        SecureBootMode,
  IN EFI_STATUS   LoadStatus
  )
{
  return (SecureBootMode == 1) && !EFI_ERROR (LoadStatus);
}
