/** @file
  Draws the OpenBoot logo on the GOP and publishes it as the ACPI BGRT, so Windows shows it as the boot logo.
  See docs/boot-logo.md. Never fatal: without a GOP, a fitting logo or memory the boot continues without a logo.

  SPDX-License-Identifier: BSD-2-Clause-Patent
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiDxe.h>
#include <Protocol/AcpiTable.h>
#include <Protocol/GraphicsOutput.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include "BootLogo.h"

EFI_STATUS
EFIAPI
OpenBootBootLogoInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                            Status;
  EFI_STATUS                            BltStatus;
  EFI_GRAPHICS_OUTPUT_PROTOCOL          *Gop;
  EFI_ACPI_TABLE_PROTOCOL               *Acpi;
  EFI_ACPI_6_5_BOOT_GRAPHICS_RESOURCE_TABLE  Bgrt;
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL         *Pixels;
  EFI_PHYSICAL_ADDRESS                  Image;
  UINTN                                 Index;
  UINTN                                 Key;
  UINT32                                W;
  UINT32                                H;
  UINT32                                X;
  UINT32                                Y;

  Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&Gop);
  if (EFI_ERROR (Status)) return EFI_SUCCESS;
  Status = gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&Acpi);
  if (EFI_ERROR (Status)) return EFI_SUCCESS;

  Index = BootLogoSelect (gBootLogos, gBootLogoCount,
                          Gop->Mode->Info->HorizontalResolution, Gop->Mode->Info->VerticalResolution);
  if (Index == MAX_UINTN) {
    DEBUG ((DEBUG_WARN, "OpenBootBootLogo: no logo fits %ux%u\n",
            Gop->Mode->Info->HorizontalResolution, Gop->Mode->Info->VerticalResolution));
    return EFI_SUCCESS;
  }
  if (EFI_ERROR (BootLogoBmpValidate (gBootLogos[Index].Bmp, gBootLogos[Index].BmpSize, &W, &H)) ||
      EFI_ERROR (BootLogoLayout (Gop->Mode->Info->HorizontalResolution, Gop->Mode->Info->VerticalResolution, W, H, &X, &Y)))
  {
    DEBUG ((DEBUG_ERROR, "OpenBootBootLogo: embedded logo %lu invalid\n", (UINT64)Index));
    return EFI_SUCCESS;
  }

  //
  // The Blt buffer is only needed for the draw; the BGRT copy must outlive the firmware, hence ACPI reclaim memory.
  //
  BltStatus = EFI_OUT_OF_RESOURCES;
  Pixels    = AllocatePool ((UINTN)W * H * sizeof (*Pixels));
  if (Pixels != NULL) {
    BltStatus = BootLogoBmpToBlt (gBootLogos[Index].Bmp, gBootLogos[Index].BmpSize, Pixels, (UINTN)W * H);
    if (!EFI_ERROR (BltStatus)) {
      BltStatus = Gop->Blt (Gop, Pixels, EfiBltBufferToVideo, 0, 0, X, Y, W, H, 0);
    }
    FreePool (Pixels);
  }

  Status = gBS->AllocatePages (AllocateAnyPages, EfiACPIReclaimMemory,
                               EFI_SIZE_TO_PAGES (gBootLogos[Index].BmpSize), &Image);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "OpenBootBootLogo: no reclaim memory: %r\n", Status));
    return EFI_SUCCESS;
  }
  CopyMem ((VOID *)(UINTN)Image, gBootLogos[Index].Bmp, gBootLogos[Index].BmpSize);
  BootLogoBgrtBuild (&Bgrt, Image, X, Y, FALSE);  // Status = not displayed: bootmgr then draws the BGRT image itself (hardware gate G3, 2026-12-02)
  Key    = 0;
  Status = Acpi->InstallAcpiTable (Acpi, &Bgrt, sizeof (Bgrt), &Key);
  DEBUG ((DEBUG_INFO, "OpenBootBootLogo: gop %ux%u logo %u offset %u,%u blt %r bgrt %r status %u\n",
          Gop->Mode->Info->HorizontalResolution, Gop->Mode->Info->VerticalResolution, W, X, Y, BltStatus, Status, (UINT32)Bgrt.Status));
  if (EFI_ERROR (Status)) {
    gBS->FreePages (Image, EFI_SIZE_TO_PAGES (gBootLogos[Index].BmpSize));
  }
  return EFI_SUCCESS;
}
