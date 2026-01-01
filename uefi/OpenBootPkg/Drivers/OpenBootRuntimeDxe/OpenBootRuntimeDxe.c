/** @file
  Materialize stage-1 runtime descriptors in the real DXE/UEFI memory map.

  SetVirtualAddressMap itself remains the unmodified EDK II RuntimeDxe service.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiDxe.h>
#include <Guid/EventGroup.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/UefiBootServicesTableLib.h>

STATIC BOOLEAN  mRuntimeMapSealed;

STATIC
VOID
EFIAPI
RuntimeExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  mRuntimeMapSealed = TRUE;
}

STATIC
EFI_STATUS
RuntimeAddDescriptor (
  IN CONST OPENBOOT_RUNTIME_DESCRIPTOR  *Descriptor
  )
{
  EFI_PHYSICAL_ADDRESS  Base;
  UINT64                Length;
  EFI_STATUS            Status;

  Base = Descriptor->PhysicalStart;
  Length = Descriptor->NumberOfPages * SIZE_4KB;
  if (Descriptor->Type == EfiMemoryMappedIO) {
    return gDS->AddMemorySpace (EfiGcdMemoryTypeMemoryMappedIo, Base, Length,
                                Descriptor->Attribute);
  }

  Status = gBS->AllocatePages (AllocateAddress, (EFI_MEMORY_TYPE)Descriptor->Type,
                               (UINTN)Descriptor->NumberOfPages, &Base);
  if (EFI_ERROR (Status)) return Status;
  return gDS->SetMemorySpaceAttributes (Base, Length, Descriptor->Attribute);
}

EFI_STATUS
EFIAPI
OpenBootRuntimeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  CONST OPENBOOT_RUNTIME_EXTENSION  *Runtime;
  CONST OPENBOOT_RUNTIME_DESCRIPTOR *Descriptor;
  EFI_EVENT                         Event;
  EFI_STATUS                        Status;
  UINTN                             Index;

  if (mRuntimeMapSealed) return EFI_ACCESS_DENIED;
  Runtime = (CONST VOID *)OpenBootHandoffFindExtension (
                             OpenBootHandoffGet (), OPENBOOT_EXT_RUNTIME);
  if (Runtime == NULL) return EFI_SUCCESS;
  for (Index = 0; Index < Runtime->DescriptorCount; ++Index) {
    Descriptor = (CONST VOID *)((CONST UINT8 *)(Runtime + 1) +
                                Index * sizeof (*Descriptor));
    Status = RuntimeAddDescriptor (Descriptor);
    if (EFI_ERROR (Status)) return Status;
  }
  return gBS->CreateEventEx (
                EVT_SIGNAL_EXIT_BOOT_SERVICES,
                TPL_CALLBACK,
                RuntimeExitBootServices,
                NULL,
                &gEfiEventExitBootServicesGuid,
                &Event
                );
}
