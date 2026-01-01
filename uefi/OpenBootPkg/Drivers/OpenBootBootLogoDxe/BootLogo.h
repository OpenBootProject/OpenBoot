/** @file
  Boot logo: BMP validation, selection, placement, BMP-to-Blt conversion and the BGRT builder.

  SPDX-License-Identifier: BSD-2-Clause-Patent
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#ifndef OPENBOOT_BOOT_LOGO_H_
#define OPENBOOT_BOOT_LOGO_H_

#include <PiDxe.h>
#include <IndustryStandard/Acpi65.h>
#include <Protocol/GraphicsOutput.h>

typedef struct {
  UINT32       Width;
  UINT32       Height;
  CONST UINT8  *Bmp;
  UINTN        BmpSize;
} BOOT_LOGO_ENTRY;

extern CONST BOOT_LOGO_ENTRY  gBootLogos[];   // BootLogoData.c, ascending by width
extern CONST UINTN            gBootLogoCount;

#define BOOT_LOGO_MAX_WIDTH_NUM   2U    // logo width  <= screen width * 2 / 9 (the lockup is wide)
#define BOOT_LOGO_MAX_WIDTH_DEN   9U
#define BOOT_LOGO_MAX_HEIGHT_DIV  6U    // logo height <= screen height / 6
#define BOOT_LOGO_CENTER_Y_PCT    45U   // vertical centre of the logo, percent of the screen height

/**
  Accept only the BMP flavour Windows takes from BGRT: "BM", 40-byte info header, 1 plane, 24 bpp, BI_RGB,
  positive (bottom-up) height, ImageOffset 54, rows padded to 4 bytes, the file size equal to the header's Size and
  at least as large as the pixel data.

  @retval EFI_SUCCESS            Width and Height filled.
  @retval EFI_INVALID_PARAMETER  anything else.
**/
EFI_STATUS
EFIAPI
BootLogoBmpValidate (
  IN CONST VOID  *Bmp,
  IN UINTN       Size,
  OUT UINT32     *Width,
  OUT UINT32     *Height
  );

/** Index of the largest logo that fits the rule above, or MAX_UINTN when none fits (or the table is empty). **/
UINTN
EFIAPI
BootLogoSelect (
  IN CONST BOOT_LOGO_ENTRY  *Logos,
  IN UINTN                  Count,
  IN UINT32                 ScreenW,
  IN UINT32                 ScreenH
  );

/** Horizontally centred, vertical centre at BOOT_LOGO_CENTER_Y_PCT. EFI_INVALID_PARAMETER when the logo does not fit the screen. **/
EFI_STATUS
EFIAPI
BootLogoLayout (
  IN UINT32   ScreenW,
  IN UINT32   ScreenH,
  IN UINT32   LogoW,
  IN UINT32   LogoH,
  OUT UINT32  *X,
  OUT UINT32  *Y
  );

/** Top-down BGRA (EFI_GRAPHICS_OUTPUT_BLT_PIXEL) from a validated BMP. Out must hold Width*Height pixels. **/
EFI_STATUS
EFIAPI
BootLogoBmpToBlt (
  IN CONST VOID                        *Bmp,
  IN UINTN                             Size,
  OUT EFI_GRAPHICS_OUTPUT_BLT_PIXEL    *Out,
  IN UINTN                             OutPixels
  );

/** Fills one 56-byte BGRT with a valid checksum (revision 1, version 1, ImageType BMP, orientation 0). **/
EFI_STATUS
EFIAPI
BootLogoBgrtBuild (
  OUT EFI_ACPI_6_5_BOOT_GRAPHICS_RESOURCE_TABLE  *Table,
  IN UINT64                                      ImageAddress,
  IN UINT32                                      X,
  IN UINT32                                      Y,
  IN BOOLEAN                                     Displayed
  );

#endif
