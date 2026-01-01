/** @file
  Pure boot logo helpers (see BootLogo.h). No protocol or memory-map access, so the host tests link it.

  SPDX-License-Identifier: BSD-2-Clause-Patent
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiDxe.h>
#include <IndustryStandard/Bmp.h>
#include <Library/BaseMemoryLib.h>
#include "BootLogo.h"

#define BOOT_LOGO_BMP_HEADER_SIZE  54U

EFI_STATUS
EFIAPI
BootLogoBmpValidate (
  IN CONST VOID  *Bmp,
  IN UINTN       Size,
  OUT UINT32     *Width,
  OUT UINT32     *Height
  )
{
  CONST BMP_IMAGE_HEADER  *H;
  UINT64                  Row;
  UINT64                  Pixels;

  if ((Bmp == NULL) || (Width == NULL) || (Height == NULL) || (Size < BOOT_LOGO_BMP_HEADER_SIZE)) {
    return EFI_INVALID_PARAMETER;
  }
  H = Bmp;
  if ((H->CharB != 'B') || (H->CharM != 'M') || (H->HeaderSize != 40) || (H->Planes != 1) ||
      (H->BitPerPixel != 24) || (H->CompressionType != 0) || (H->ImageOffset != BOOT_LOGO_BMP_HEADER_SIZE) ||
      (H->PixelWidth == 0) || (H->PixelHeight == 0) || ((INT32)H->PixelHeight < 0) || ((INT32)H->PixelWidth < 0) ||
      (H->PixelWidth > 0xFFFF) || (H->PixelHeight > 0xFFFF) || (H->Size != Size))
  {
    return EFI_INVALID_PARAMETER;
  }
  Row    = ((UINT64)H->PixelWidth * 3 + 3) & ~3ULL;
  Pixels = Row * H->PixelHeight;
  if (BOOT_LOGO_BMP_HEADER_SIZE + Pixels > Size) {
    return EFI_INVALID_PARAMETER;
  }
  *Width  = H->PixelWidth;
  *Height = H->PixelHeight;
  return EFI_SUCCESS;
}

UINTN
EFIAPI
BootLogoSelect (
  IN CONST BOOT_LOGO_ENTRY  *Logos,
  IN UINTN                  Count,
  IN UINT32                 ScreenW,
  IN UINT32                 ScreenH
  )
{
  UINTN  Index;
  UINTN  Best;

  Best = MAX_UINTN;
  for (Index = 0; Logos != NULL && Index < Count; ++Index) {
    if (((UINT64)Logos[Index].Width * BOOT_LOGO_MAX_WIDTH_DEN <= (UINT64)ScreenW * BOOT_LOGO_MAX_WIDTH_NUM) &&
        (Logos[Index].Height <= ScreenH / BOOT_LOGO_MAX_HEIGHT_DIV) &&
        ((Best == MAX_UINTN) || (Logos[Index].Width > Logos[Best].Width)))
    {
      Best = Index;
    }
  }
  return Best;
}

EFI_STATUS
EFIAPI
BootLogoLayout (
  IN UINT32   ScreenW,
  IN UINT32   ScreenH,
  IN UINT32   LogoW,
  IN UINT32   LogoH,
  OUT UINT32  *X,
  OUT UINT32  *Y
  )
{
  UINT64  CenterY;

  if ((X == NULL) || (Y == NULL) || (LogoW == 0) || (LogoH == 0) || (LogoW > ScreenW) || (LogoH > ScreenH)) {
    return EFI_INVALID_PARAMETER;
  }
  CenterY = (UINT64)ScreenH * BOOT_LOGO_CENTER_Y_PCT / 100;
  *X      = (ScreenW - LogoW) / 2;
  //
  // The centre is above the middle, so a logo that fits the screen only needs clamping at the top.
  //
  *Y = (CenterY < LogoH / 2) ? 0 : (UINT32)(CenterY - LogoH / 2);
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
BootLogoBmpToBlt (
  IN CONST VOID                        *Bmp,
  IN UINTN                             Size,
  OUT EFI_GRAPHICS_OUTPUT_BLT_PIXEL    *Out,
  IN UINTN                             OutPixels
  )
{
  EFI_STATUS    Status;
  UINT32        W;
  UINT32        H;
  UINT32        X;
  UINT32        Y;
  UINTN         Row;
  CONST UINT8   *Src;

  Status = BootLogoBmpValidate (Bmp, Size, &W, &H);
  if (EFI_ERROR (Status) || (Out == NULL) || (OutPixels < (UINTN)W * H)) {
    return EFI_INVALID_PARAMETER;
  }
  Row = ((UINTN)W * 3 + 3) & ~(UINTN)3;
  for (Y = 0; Y < H; ++Y) {
    // Bottom-up: file row 0 is the bottom scanline.
    Src = (CONST UINT8 *)Bmp + BOOT_LOGO_BMP_HEADER_SIZE + (UINTN)(H - 1 - Y) * Row;
    for (X = 0; X < W; ++X) {
      Out[(UINTN)Y * W + X].Blue     = Src[X * 3];
      Out[(UINTN)Y * W + X].Green    = Src[X * 3 + 1];
      Out[(UINTN)Y * W + X].Red      = Src[X * 3 + 2];
      Out[(UINTN)Y * W + X].Reserved = 0;
    }
  }
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
BootLogoBgrtBuild (
  OUT EFI_ACPI_6_5_BOOT_GRAPHICS_RESOURCE_TABLE  *Table,
  IN UINT64                                      ImageAddress,
  IN UINT32                                      X,
  IN UINT32                                      Y,
  IN BOOLEAN                                     Displayed
  )
{
  CONST UINT8  *B;
  UINT8        Sum;
  UINTN        Index;

  if ((Table == NULL) || (ImageAddress == 0)) {
    return EFI_INVALID_PARAMETER;
  }
  ZeroMem (Table, sizeof (*Table));
  Table->Header.Signature = EFI_ACPI_6_5_BOOT_GRAPHICS_RESOURCE_TABLE_SIGNATURE;
  Table->Header.Length    = sizeof (*Table);
  Table->Header.Revision  = EFI_ACPI_6_5_BOOT_GRAPHICS_RESOURCE_TABLE_REVISION;
  CopyMem (Table->Header.OemId, "OPENBT", 6);
  CopyMem (&Table->Header.OemTableId, "M5BGRT  ", 8);
  Table->Header.OemRevision    = 1;
  Table->Header.CreatorId      = SIGNATURE_32 ('O', 'B', 'U', 'E');
  Table->Header.CreatorRevision = 1;
  Table->Version      = EFI_ACPI_6_5_BGRT_VERSION;
  Table->Status       = Displayed ? EFI_ACPI_6_5_BGRT_STATUS_DISPLAYED : EFI_ACPI_6_5_BGRT_STATUS_NOT_DISPLAYED;
  Table->ImageType    = EFI_ACPI_6_5_BGRT_IMAGE_TYPE_BMP;
  Table->ImageAddress = ImageAddress;
  Table->ImageOffsetX = X;
  Table->ImageOffsetY = Y;

  B   = (CONST UINT8 *)Table;
  Sum = 0;
  for (Index = 0; Index < sizeof (*Table); ++Index) {
    Sum = (UINT8)(Sum + B[Index]);
  }
  Table->Header.Checksum = (UINT8)(0U - Sum);
  return EFI_SUCCESS;
}
