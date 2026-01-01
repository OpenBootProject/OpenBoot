/** @file
  Bounded BlockIo binding to the raw EL2 OpenBoot storage driver.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiDxe.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>

#define STORAGE_PRIVATE_SIGNATURE  SIGNATURE_32 ('O', 'B', 'S', 'T')

typedef struct {
  UINT32                 Signature;
  EFI_BLOCK_IO_PROTOCOL  BlockIo;
  EFI_BLOCK_IO_MEDIA     Media;
  OPENBOOT_STORAGE_READ  Read;
  VOID                   *Context;
  UINT32                 MaxTransferBlocks;
} STORAGE_PRIVATE;

#define STORAGE_PRIVATE_FROM_BLOCK_IO(a)  CR (a, STORAGE_PRIVATE, BlockIo, STORAGE_PRIVATE_SIGNATURE)

typedef struct {
  VENDOR_DEVICE_PATH       Storage;
  EFI_DEVICE_PATH_PROTOCOL  End;
} OPENBOOT_STORAGE_DEVICE_PATH;

STATIC OPENBOOT_STORAGE_DEVICE_PATH  mDevicePath = {
  {
    { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, { sizeof (VENDOR_DEVICE_PATH), 0 } },
    { 0xb9023f74, 0x9e5d, 0x4a6c, { 0xbc, 0xb1, 0xf1, 0x69, 0x41, 0x5c, 0xa5, 0xbb } }
  },
  { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 } }
};

STATIC STORAGE_PRIVATE  mStorage;

STATIC
EFI_STATUS
StorageCallbackStatus (
  IN INT32  Result
  )
{
  switch (Result) {
    case OPENBOOT_STORAGE_SUCCESS:
      return EFI_SUCCESS;
    case OPENBOOT_STORAGE_NO_MEDIA:
      mStorage.Media.MediaPresent = FALSE;
      return EFI_NO_MEDIA;
    case OPENBOOT_STORAGE_MEDIA_CHANGED:
      return EFI_MEDIA_CHANGED;
    case OPENBOOT_STORAGE_UNSUPPORTED:
      return EFI_UNSUPPORTED;
    case OPENBOOT_STORAGE_BAD_ARGUMENT:
      return EFI_INVALID_PARAMETER;
    default:
      return EFI_DEVICE_ERROR;
  }
}

EFI_STATUS
EFIAPI
OpenBootStorageReset (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN BOOLEAN                ExtendedVerification
  )
{
  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
OpenBootStorageReadBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  OUT VOID                  *Buffer
  )
{
  STORAGE_PRIVATE  *Private;
  UINTN            Blocks;
  UINTN            Chunk;
  UINT8            *Output;
  INT32            Result;

  Private = STORAGE_PRIVATE_FROM_BLOCK_IO (This);
  if (MediaId != Private->Media.MediaId) {
    return EFI_MEDIA_CHANGED;
  }
  if (!Private->Media.MediaPresent) {
    return EFI_NO_MEDIA;
  }
  if (BufferSize == 0) {
    return EFI_SUCCESS;
  }
  if ((Buffer == NULL) || ((BufferSize % Private->Media.BlockSize) != 0)) {
    return (Buffer == NULL) ? EFI_INVALID_PARAMETER : EFI_BAD_BUFFER_SIZE;
  }

  Blocks = BufferSize / Private->Media.BlockSize;
  if ((Lba > Private->Media.LastBlock) ||
      (Blocks - 1 > Private->Media.LastBlock - Lba))
  {
    return EFI_INVALID_PARAMETER;
  }

  Output = Buffer;
  while (Blocks != 0) {
    Chunk = MIN (Blocks, (UINTN)Private->MaxTransferBlocks);
    Result = Private->Read (Private->Context, Lba, Chunk, Output);
    if (Result != OPENBOOT_STORAGE_SUCCESS) {
      return StorageCallbackStatus (Result);
    }
    Lba += Chunk;
    Blocks -= Chunk;
    Output += Chunk * Private->Media.BlockSize;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
OpenBootStorageWriteBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  IN VOID                   *Buffer
  )
{
  STORAGE_PRIVATE  *Private;

  Private = STORAGE_PRIVATE_FROM_BLOCK_IO (This);
  if (MediaId != Private->Media.MediaId) {
    return EFI_MEDIA_CHANGED;
  }
  if (!Private->Media.MediaPresent) {
    return EFI_NO_MEDIA;
  }
  if (Private->Media.ReadOnly) {
    return EFI_WRITE_PROTECTED;
  }

  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
OpenBootStorageFlushBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This
  )
{
  STORAGE_PRIVATE  *Private;

  Private = STORAGE_PRIVATE_FROM_BLOCK_IO (This);
  return Private->Media.MediaPresent ? EFI_SUCCESS : EFI_NO_MEDIA;
}

EFI_STATUS
EFIAPI
OpenBootStorageInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  CONST OPENBOOT_UEFI_HANDOFF  *Handoff;
  EFI_HANDLE                   Handle;
  EFI_STATUS                   Status;

  Handoff = OpenBootHandoffGet ();
  if ((Handoff == NULL) || ((Handoff->Flags & OPENBOOT_HANDOFF_HAS_STORAGE) == 0)) {
    return EFI_NOT_FOUND;
  }

  ZeroMem (&mStorage, sizeof (mStorage));
  mStorage.Signature = STORAGE_PRIVATE_SIGNATURE;
  mStorage.Context = (VOID *)(UINTN)Handoff->StorageContext;
  mStorage.Read = (OPENBOOT_STORAGE_READ)(UINTN)Handoff->StorageRead;
  mStorage.MaxTransferBlocks = Handoff->StorageMaxTransferBlocks;
  mStorage.BlockIo.Revision = EFI_BLOCK_IO_PROTOCOL_REVISION;
  mStorage.BlockIo.Media = &mStorage.Media;
  mStorage.BlockIo.Reset = OpenBootStorageReset;
  mStorage.BlockIo.ReadBlocks = OpenBootStorageReadBlocks;
  mStorage.BlockIo.WriteBlocks = OpenBootStorageWriteBlocks;
  mStorage.BlockIo.FlushBlocks = OpenBootStorageFlushBlocks;
  mStorage.Media.MediaId = Handoff->StorageMediaId;
  mStorage.Media.RemovableMedia = (Handoff->StorageFlags & OPENBOOT_STORAGE_REMOVABLE) != 0;
  mStorage.Media.MediaPresent = TRUE;
  mStorage.Media.LogicalPartition = FALSE;
  mStorage.Media.ReadOnly = (Handoff->StorageFlags & OPENBOOT_STORAGE_READ_ONLY) != 0;
  mStorage.Media.WriteCaching = FALSE;
  mStorage.Media.BlockSize = Handoff->StorageBlockSize;
  mStorage.Media.IoAlign = 0;
  mStorage.Media.LastBlock = Handoff->StorageBlockCount - 1;

  Handle = NULL;
  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Handle,
                  &gEfiBlockIoProtocolGuid,
                  &mStorage.BlockIo,
                  &gEfiDevicePathProtocolGuid,
                  &mDevicePath,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    ZeroMem (&mStorage, sizeof (mStorage));
  }

  return Status;
}
