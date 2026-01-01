/** @file
  GOP over the DCP framebuffer initialized and described by raw EL2 OpenBoot.

  Based on MdeModulePkg/Universal/Console/GraphicsOutputDxe/GraphicsOutput.c from edk2.

  Copyright (c) 2016, Intel Corporation. All rights reserved.<BR>
  Copyright (c) 2026, Sasha Kot

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/FrameBufferBltLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/DevicePath.h>
#include <Protocol/EdidActive.h>
#include <Protocol/EdidDiscovered.h>
#include <Protocol/GraphicsOutput.h>

typedef struct {
  EFI_GRAPHICS_OUTPUT_PROTOCOL          Gop;
  EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE     Mode;
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  Info;
  VOID                                  *Configure;
  UINTN                                 ConfigureSize;
} OPENBOOT_GOP_PRIVATE;

STATIC OPENBOOT_GOP_PRIVATE  mGop;

// The panel's EDID lives in the driver image: a consumer may keep the pointer past this driver's entry and
// across ExitBootServices, so it cannot point into the handoff or pool memory.
STATIC UINT8                          mEdid[128];
STATIC EFI_EDID_DISCOVERED_PROTOCOL   mEdidDiscovered;
STATIC EFI_EDID_ACTIVE_PROTOCOL       mEdidActive;

// VenHw(gOpenBootGopDevicePathGuid)/AcpiAdr(display)/End, as QemuRamfbDxe does:
// a device path is a list of nodes that must end in an End node.
typedef struct {
  VENDOR_DEVICE_PATH        Controller;
  ACPI_ADR_DEVICE_PATH      Display;
  EFI_DEVICE_PATH_PROTOCOL  End;
} OPENBOOT_GOP_DEVICE_PATH;

STATIC CONST OPENBOOT_GOP_DEVICE_PATH  mDevicePath = {
  {
    { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, { sizeof (VENDOR_DEVICE_PATH), 0 } },
    { 0xa34e7fa9, 0x9fae, 0x4910, { 0xae, 0x44, 0x21, 0x06, 0x15, 0x97, 0x2c, 0x31 } }
  },
  {
    { ACPI_DEVICE_PATH, ACPI_ADR_DP, { sizeof (ACPI_ADR_DEVICE_PATH), 0 } },
    ACPI_DISPLAY_ADR (1, 0, 0, 1, 0, ACPI_ADR_DISPLAY_TYPE_VGA, 0, 0)
  },
  { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 } }
};

EFI_STATUS
EFIAPI
OpenBootGopQueryMode (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL           *This,
  IN UINT32                                 ModeNumber,
  OUT UINTN                                 *SizeOfInfo,
  OUT EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  **Info
  )
{
  if ((This == NULL) || (SizeOfInfo == NULL) || (Info == NULL) ||
      (ModeNumber >= This->Mode->MaxMode))
  {
    return EFI_INVALID_PARAMETER;
  }

  *Info = AllocateCopyPool (This->Mode->SizeOfInfo, This->Mode->Info);
  if (*Info == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  *SizeOfInfo = This->Mode->SizeOfInfo;
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
OpenBootGopSetMode (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL  *This,
  IN UINT32                        ModeNumber
  )
{
  OPENBOOT_GOP_PRIVATE           *Private;
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL  Black;
  RETURN_STATUS                  Status;

  if ((This == NULL) || (ModeNumber >= This->Mode->MaxMode)) {
    return EFI_UNSUPPORTED;
  }

  Private = (OPENBOOT_GOP_PRIVATE *)This;
  ZeroMem (&Black, sizeof (Black));
  Status = FrameBufferBlt (
             Private->Configure,
             &Black,
             EfiBltVideoFill,
             0, 0, 0, 0,
             This->Mode->Info->HorizontalResolution,
             This->Mode->Info->VerticalResolution,
             0
             );
  return RETURN_ERROR (Status) ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
OpenBootGopBlt (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL       *This,
  IN EFI_GRAPHICS_OUTPUT_BLT_PIXEL      *BltBuffer OPTIONAL,
  IN EFI_GRAPHICS_OUTPUT_BLT_OPERATION  BltOperation,
  IN UINTN                              SourceX,
  IN UINTN                              SourceY,
  IN UINTN                              DestinationX,
  IN UINTN                              DestinationY,
  IN UINTN                              Width,
  IN UINTN                              Height,
  IN UINTN                              Delta OPTIONAL
  )
{
  OPENBOOT_GOP_PRIVATE  *Private;
  RETURN_STATUS         Status;
  EFI_TPL               OldTpl;

  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  Private = (OPENBOOT_GOP_PRIVATE *)This;
  OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  Status = FrameBufferBlt (
             Private->Configure,
             BltBuffer,
             BltOperation,
             SourceX,
             SourceY,
             DestinationX,
             DestinationY,
             Width,
             Height,
             Delta
             );
  gBS->RestoreTPL (OldTpl);
  return RETURN_ERROR (Status) ? EFI_INVALID_PARAMETER : EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
OpenBootGopInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  CONST OPENBOOT_UEFI_HANDOFF       *Handoff;
  CONST OPENBOOT_DISPLAY_EXTENSION  *Display;
  EFI_HANDLE                        Handle;
  EFI_STATUS                   Status;
  RETURN_STATUS                ReturnStatus;

  Handoff = OpenBootHandoffGet ();
  if ((Handoff == NULL) || ((Handoff->Flags & OPENBOOT_HANDOFF_HAS_FRAME_BUFFER) == 0)) {
    return EFI_NOT_FOUND;
  }

  ZeroMem (&mGop, sizeof (mGop));
  mGop.Gop.QueryMode = OpenBootGopQueryMode;
  mGop.Gop.SetMode = OpenBootGopSetMode;
  mGop.Gop.Blt = OpenBootGopBlt;
  mGop.Gop.Mode = &mGop.Mode;
  mGop.Mode.MaxMode = 1;
  mGop.Mode.Info = &mGop.Info;
  mGop.Mode.SizeOfInfo = sizeof (mGop.Info);
  mGop.Mode.FrameBufferBase = Handoff->FrameBufferBase;
  mGop.Mode.FrameBufferSize = (UINTN)Handoff->FrameBufferSize;
  mGop.Info.HorizontalResolution = Handoff->FrameBufferWidth;
  mGop.Info.VerticalResolution = Handoff->FrameBufferHeight;
  mGop.Info.PixelFormat = (EFI_GRAPHICS_PIXEL_FORMAT)Handoff->PixelFormat;
  mGop.Info.PixelsPerScanLine = Handoff->FrameBufferStride / 4;
  mGop.Info.PixelInformation.RedMask = Handoff->RedMask;
  mGop.Info.PixelInformation.GreenMask = Handoff->GreenMask;
  mGop.Info.PixelInformation.BlueMask = Handoff->BlueMask;
  mGop.Info.PixelInformation.ReservedMask = Handoff->ReservedMask;

  ReturnStatus = FrameBufferBltConfigure (
                   (VOID *)(UINTN)Handoff->FrameBufferBase,
                   &mGop.Info,
                   mGop.Configure,
                   &mGop.ConfigureSize
                   );
  if (ReturnStatus == RETURN_BUFFER_TOO_SMALL) {
    mGop.Configure = AllocatePool (mGop.ConfigureSize);
    if (mGop.Configure != NULL) {
      ReturnStatus = FrameBufferBltConfigure (
                       (VOID *)(UINTN)Handoff->FrameBufferBase,
                       &mGop.Info,
                       mGop.Configure,
                       &mGop.ConfigureSize
                       );
    }
  }
  if (RETURN_ERROR (ReturnStatus)) {
    return (mGop.Configure == NULL) ? EFI_OUT_OF_RESOURCES : EFI_UNSUPPORTED;
  }

  Handle = NULL;
  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Handle,
                  &gEfiGraphicsOutputProtocolGuid,
                  &mGop.Gop,
                  &gEfiDevicePathProtocolGuid,
                  (EFI_DEVICE_PATH_PROTOCOL *)&mDevicePath,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    FreePool (mGop.Configure);
    mGop.Configure = NULL;
    return Status;
  }

  // The EDID is an extra: if it cannot be installed the GOP stays.
  Display = (CONST VOID *)OpenBootHandoffFindExtension (Handoff, OPENBOOT_EXT_DISPLAY);
  if (Display != NULL) {
    CopyMem (mEdid, Display->Edid, sizeof (mEdid));
    mEdidDiscovered.SizeOfEdid = sizeof (mEdid);
    mEdidDiscovered.Edid       = mEdid;
    mEdidActive.SizeOfEdid     = sizeof (mEdid);
    mEdidActive.Edid           = mEdid;
    Status = gBS->InstallMultipleProtocolInterfaces (
                    &Handle,
                    &gEfiEdidDiscoveredProtocolGuid,
                    &mEdidDiscovered,
                    &gEfiEdidActiveProtocolGuid,
                    &mEdidActive,
                    NULL
                    );
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_WARN, "OpenBootGop: EDID install failed %r\n", Status));
    } else {
      DEBUG ((DEBUG_WARN, "OpenBootGop: EDID installed %ux%u mm\n", Display->WidthMm, Display->HeightMm));
    }
  }

  return EFI_SUCCESS;
}
