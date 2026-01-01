/** @file
  Passive, read-only bootmgfw trace for the A8 hardware gate
  (PHASE-A-PLAN 6 mandatory firmware evidence).

  The BDS boot path loads bootmgfw.efi from a file buffer it read itself
  (MdeModulePkg UefiBootManagerLib BmBoot.c: LoadImage(TRUE, ..., FilePath,
  FileBuffer, FileSize, &ImageHandle)), so wrapping gBS->LoadImage sees the
  exact original file bytes before any verification. The wrapper:

  - always calls the original LoadImage first and returns its status
    untouched (any failure, including EFI_ACCESS_DENIED from
    DxeImageVerificationLib's db/dbx check, is preserved and only logged);
  - hashes the original SourceBuffer with Sha256HashAll (read-only);
  - when the digest is the reviewed stock bootmgfw hash, prints
    "ob-secure-boot: bootmgfw.sha256=<hex>" as the identity line, on ON and
    OFF boots alike;
  - on success prints "... LoadImage -> %r (db/dbx verification accepted)"
    ONLY when Secure Boot is ON (ObSbBootmgfwAccepted); an OFF success says
    so explicitly, a failure (EFI_ACCESS_DENIED, EFI_SECURITY_VIOLATION, ...)
    is logged as refused and the image is never claimed accepted;
  - remembers the image handle so the StartImage wrapper can print the
    LoadedImage base/size handoff line and then call the original
    StartImage.

  No image/disk/NVRAM writes anywhere: the wrappers only read and print.

  SPDX-License-Identifier: BSD-2-Clause-Patent
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiDxe.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/DebugLib.h>
#include <Library/BaseCryptLib.h>
#include <Protocol/LoadedImage.h>

#include "SecureBootLogic.h"
#include "SecureBootTrace.h"

STATIC EFI_IMAGE_LOAD    mObOriginalLoadImage;
STATIC EFI_IMAGE_START   mObOriginalStartImage;
STATIC EFI_HANDLE        mObBootmgfwImageHandle;
STATIC UINT8             mObSecureBootMode;

/**
  gBS->LoadImage wrapper. Original service is called first, always; the
  result and *ImageHandle are exactly what the original returned.
**/
STATIC
EFI_STATUS
EFIAPI
ObSbTraceLoadImage (
  IN  BOOLEAN                   BootPolicy,
  IN  EFI_HANDLE                ParentImageHandle,
  IN  EFI_DEVICE_PATH_PROTOCOL  *DevicePath   OPTIONAL,
  IN  VOID                      *SourceBuffer OPTIONAL,
  IN  UINTN                     SourceSize,
  OUT EFI_HANDLE                *ImageHandle
  )
{
  EFI_STATUS  Status;
  UINT8       Digest[SHA256_DIGEST_SIZE];
  CHAR8       Hex[2 * SHA256_DIGEST_SIZE + 1];

  Status = mObOriginalLoadImage (
             BootPolicy,
             ParentImageHandle,
             DevicePath,
             SourceBuffer,
             SourceSize,
             ImageHandle
             );

  //
  // Only buffer loads can be hashed here; that is exactly how BDS loads
  // bootmgfw. Any hashing problem leaves the original result untouched and
  // silent (never claim an identity we could not compute).
  //
  if ((SourceBuffer == NULL) || (SourceSize == 0)) {
    return Status;
  }

  if (!Sha256HashAll (SourceBuffer, SourceSize, Digest)) {
    return Status;
  }

  ObSbDigestToLowerHex (Digest, sizeof (Digest), Hex);
  if (!ObSbHexIsReviewedBootmgfw (Hex)) {
    return Status;
  }

  //
  // The reviewed stock bootmgfw. Identity line first, independent of the
  // verification outcome, so a refusal still names what was refused.
  //
  DEBUG ((DEBUG_INFO, "ob-secure-boot: bootmgfw.sha256=%a\n", Hex));

  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_ERROR,
      "ob-secure-boot: bootmgfw LoadImage -> %r (db/dbx verification refused, image not started)\n",
      Status
      ));
    return Status;
  }

  if (ObSbBootmgfwAccepted (mObSecureBootMode, Status)) {
    DEBUG ((
      DEBUG_INFO,
      "ob-secure-boot: bootmgfw LoadImage -> %r (db/dbx verification accepted)\n",
      Status
      ));
  } else {
    DEBUG ((
      DEBUG_INFO,
      "ob-secure-boot: bootmgfw LoadImage -> %r (Secure Boot OFF, no db/dbx verification)\n",
      Status
      ));
  }

  mObBootmgfwImageHandle = *ImageHandle;
  return Status;
}

/**
  gBS->StartImage wrapper. For the traced bootmgfw handle, prints the
  LoadedImage base/size handoff evidence, then always calls the original
  StartImage and returns its status untouched.
**/
STATIC
EFI_STATUS
EFIAPI
ObSbTraceStartImage (
  IN  EFI_HANDLE  ImageHandle,
  OUT UINTN       *ExitDataSize,
  OUT CHAR16      **ExitData  OPTIONAL
  )
{
  if (ImageHandle == mObBootmgfwImageHandle) {
    EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage;

    if (!EFI_ERROR (gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&LoadedImage))) {
      DEBUG ((
        DEBUG_INFO,
        "ob-secure-boot: bootmgfw StartImage base=%p size=0x%lx\n",
        LoadedImage->ImageBase,
        (UINT64)LoadedImage->ImageSize
        ));
    }
  }

  return mObOriginalStartImage (ImageHandle, ExitDataSize, ExitData);
}

VOID
EFIAPI
ObSbBootmgfwTraceInstall (
  IN UINT8  SecureBootMode
  )
{
  mObSecureBootMode      = SecureBootMode;
  mObBootmgfwImageHandle = NULL;

  mObOriginalLoadImage  = gBS->LoadImage;
  mObOriginalStartImage = gBS->StartImage;
  gBS->LoadImage        = ObSbTraceLoadImage;
  gBS->StartImage       = ObSbTraceStartImage;

  DEBUG ((
    DEBUG_INFO,
    "ob-secure-boot: passive bootmgfw trace active (read-only, original services kept, SecureBoot=%d)\n",
    mObSecureBootMode
    ));
}
