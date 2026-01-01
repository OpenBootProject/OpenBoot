/** @file
  Persistent QSPI FVB with a runtime shadow of the firmware volume.

  VariableRuntimeDxe directly dereferences FV headers, so the cache is required.
  Cache writes are published only after the corresponding flash operation wins.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiDxe.h>
#include <Guid/EventGroup.h>
#include <Guid/NvVarStoreFormatted.h>
#include <Guid/SystemNvDataGuid.h>
#include <Guid/VariableFormat.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/OpenBootQspiLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeLib.h>
#include <Protocol/FirmwareVolumeBlock.h>

typedef struct {
  EFI_FIRMWARE_VOLUME_BLOCK_PROTOCOL  Fvb;
  OPENBOOT_NVSTORE_EXTENSION          *Nv;
  UINT8                               *Cache;
  UINTN                               TotalSize;
  EFI_FVB_ATTRIBUTES_2                Attributes;
} OPENBOOT_NVSTORE_PRIVATE;

STATIC OPENBOOT_NVSTORE_PRIVATE  mNvStore;
STATIC EFI_EVENT                 mNvStoreVirtualEvent;
STATIC EFI_HANDLE                mNvStoreHandle;

STATIC
EFI_STATUS
NvStoreRange (
  IN EFI_LBA  Lba,
  IN UINTN    Offset,
  IN OUT UINTN *NumBytes,
  OUT EFI_STATUS *RangeStatus
  )
{
  UINTN  BlockSize;

  *RangeStatus = EFI_SUCCESS;
  BlockSize = mNvStore.Nv->EraseSize;
  if ((NumBytes == NULL) || (Lba >= mNvStore.TotalSize / BlockSize) ||
      (Offset >= BlockSize))
  {
    return EFI_INVALID_PARAMETER;
  }
  if (*NumBytes > BlockSize - Offset) {
    *NumBytes = BlockSize - Offset;
    *RangeStatus = EFI_BAD_BUFFER_SIZE;
  }
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
OpenBootFvbGetAttributes (
  IN CONST EFI_FIRMWARE_VOLUME_BLOCK_PROTOCOL  *This,
  OUT EFI_FVB_ATTRIBUTES_2                     *Attributes
  )
{
  if (Attributes == NULL) return EFI_INVALID_PARAMETER;
  *Attributes = mNvStore.Attributes;
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
OpenBootFvbSetAttributes (
  IN CONST EFI_FIRMWARE_VOLUME_BLOCK_PROTOCOL  *This,
  IN OUT EFI_FVB_ATTRIBUTES_2                  *Attributes
  )
{
  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
OpenBootFvbGetPhysicalAddress (
  IN CONST EFI_FIRMWARE_VOLUME_BLOCK_PROTOCOL  *This,
  OUT EFI_PHYSICAL_ADDRESS                     *Address
  )
{
  if (Address == NULL) return EFI_INVALID_PARAMETER;
  *Address = (EFI_PHYSICAL_ADDRESS)(UINTN)mNvStore.Cache;
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
OpenBootFvbGetBlockSize (
  IN CONST EFI_FIRMWARE_VOLUME_BLOCK_PROTOCOL  *This,
  IN EFI_LBA                                   Lba,
  OUT UINTN                                    *BlockSize,
  OUT UINTN                                    *NumberOfBlocks
  )
{
  UINTN  Blocks;

  Blocks = mNvStore.TotalSize / mNvStore.Nv->EraseSize;
  if ((BlockSize == NULL) || (NumberOfBlocks == NULL) || (Lba >= Blocks)) {
    return EFI_INVALID_PARAMETER;
  }
  *BlockSize = mNvStore.Nv->EraseSize;
  *NumberOfBlocks = Blocks - (UINTN)Lba;
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
OpenBootFvbRead (
  IN CONST EFI_FIRMWARE_VOLUME_BLOCK_PROTOCOL  *This,
  IN EFI_LBA                                   Lba,
  IN UINTN                                     Offset,
  IN OUT UINTN                                 *NumBytes,
  IN OUT UINT8                                 *Buffer
  )
{
  EFI_STATUS  Status;
  EFI_STATUS  RangeStatus;
  UINTN       Linear;

  if ((Buffer == NULL) && (NumBytes != NULL) && (*NumBytes != 0)) {
    return EFI_INVALID_PARAMETER;
  }
  Status = NvStoreRange (Lba, Offset, NumBytes, &RangeStatus);
  if (EFI_ERROR (Status)) return Status;
  if ((mNvStore.Attributes & EFI_FVB2_READ_STATUS) == 0) return EFI_ACCESS_DENIED;
  Linear = (UINTN)Lba * mNvStore.Nv->EraseSize + Offset;
  CopyMem (Buffer, mNvStore.Cache + Linear, *NumBytes);
  return RangeStatus;
}

EFI_STATUS
EFIAPI
OpenBootFvbWrite (
  IN CONST EFI_FIRMWARE_VOLUME_BLOCK_PROTOCOL  *This,
  IN EFI_LBA                                   Lba,
  IN UINTN                                     Offset,
  IN OUT UINTN                                 *NumBytes,
  IN UINT8                                     *Buffer
  )
{
  EFI_STATUS  Status;
  EFI_STATUS  RangeStatus;
  UINTN       Linear;

  if ((Buffer == NULL) && (NumBytes != NULL) && (*NumBytes != 0)) {
    return EFI_INVALID_PARAMETER;
  }
  Status = NvStoreRange (Lba, Offset, NumBytes, &RangeStatus);
  if (EFI_ERROR (Status)) return Status;
  if (!OPENBOOT_NVSTORE_WRITE_ALLOWED (mNvStore.Nv->Flags)) {
    return EFI_WRITE_PROTECTED;
  }
  Linear = (UINTN)Lba * mNvStore.Nv->EraseSize + Offset;
  Status = OpenBootQspiWrite (mNvStore.Nv, mNvStore.Nv->VariableBase + (UINT32)Linear,
                              Buffer, *NumBytes);
  if (EFI_ERROR (Status)) return Status;
  CopyMem (mNvStore.Cache + Linear, Buffer, *NumBytes);
  return RangeStatus;
}

EFI_STATUS
EFIAPI
OpenBootFvbEraseBlocks (
  IN CONST EFI_FIRMWARE_VOLUME_BLOCK_PROTOCOL  *This,
  ...
  )
{
  VA_LIST     Args;
  EFI_LBA     Lba;
  UINTN       Count;
  UINTN       Index;
  UINTN       Blocks;
  EFI_STATUS  Status;

  if (!OPENBOOT_NVSTORE_WRITE_ALLOWED (mNvStore.Nv->Flags)) {
    return EFI_WRITE_PROTECTED;
  }
  Blocks = mNvStore.TotalSize / mNvStore.Nv->EraseSize;
  VA_START (Args, This);
  for (;;) {
    Lba = VA_ARG (Args, EFI_LBA);
    if (Lba == EFI_LBA_LIST_TERMINATOR) break;
    Count = VA_ARG (Args, UINTN);
    if ((Lba >= Blocks) || (Count > Blocks - (UINTN)Lba)) {
      VA_END (Args);
      return EFI_INVALID_PARAMETER;
    }
  }
  VA_END (Args);

  VA_START (Args, This);
  for (;;) {
    Lba = VA_ARG (Args, EFI_LBA);
    if (Lba == EFI_LBA_LIST_TERMINATOR) break;
    Count = VA_ARG (Args, UINTN);
    for (Index = 0; Index < Count; ++Index) {
      Status = OpenBootQspiErase (mNvStore.Nv,
                 mNvStore.Nv->VariableBase + ((UINT32)Lba + Index) * mNvStore.Nv->EraseSize);
      if (EFI_ERROR (Status)) {
        VA_END (Args);
        return Status;
      }
      SetMem (mNvStore.Cache + ((UINTN)Lba + Index) * mNvStore.Nv->EraseSize,
              mNvStore.Nv->EraseSize, 0xFF);
    }
  }
  VA_END (Args);
  return EFI_SUCCESS;
}

STATIC
BOOLEAN
NvStoreHeaderValid (
  VOID
  )
{
  EFI_FIRMWARE_VOLUME_HEADER  *Header;

  Header = (EFI_FIRMWARE_VOLUME_HEADER *)mNvStore.Cache;
  return (Header->Signature == EFI_FVH_SIGNATURE) &&
         (Header->Revision == EFI_FVH_REVISION) &&
         (Header->FvLength == mNvStore.TotalSize) &&
         (Header->HeaderLength == sizeof (*Header) + sizeof (EFI_FV_BLOCK_MAP_ENTRY)) &&
         (Header->HeaderLength < mNvStore.Nv->VariableSize) &&
         CompareGuid (&Header->FileSystemGuid, &gEfiSystemNvDataFvGuid) &&
         (CalculateSum16 ((UINT16 *)Header, Header->HeaderLength) == 0);
}

STATIC
EFI_STATUS
NvStoreFormat (
  VOID
  )
{
  UINT8                     Headers[sizeof (EFI_FIRMWARE_VOLUME_HEADER) +
                                    sizeof (EFI_FV_BLOCK_MAP_ENTRY) +
                                    sizeof (VARIABLE_STORE_HEADER)];
  EFI_FIRMWARE_VOLUME_HEADER  *Header;
  VARIABLE_STORE_HEADER       *Store;
  EFI_STATUS                Status;
  UINTN                     Index;

  for (Index = 0; Index < mNvStore.Nv->VariableSize; ++Index) {
    if (mNvStore.Cache[Index] != 0xFF) return EFI_VOLUME_CORRUPTED;
  }
  if (!OPENBOOT_NVSTORE_WRITE_ALLOWED (mNvStore.Nv->Flags)) {
    return EFI_SUCCESS;
  }

  ZeroMem (Headers, sizeof (Headers));
  Header = (EFI_FIRMWARE_VOLUME_HEADER *)Headers;
  CopyGuid (&Header->FileSystemGuid, &gEfiSystemNvDataFvGuid);
  Header->FvLength = mNvStore.TotalSize;
  Header->Signature = EFI_FVH_SIGNATURE;
  Header->Attributes = mNvStore.Attributes;
  Header->HeaderLength = sizeof (*Header) + sizeof (EFI_FV_BLOCK_MAP_ENTRY);
  Header->Revision = EFI_FVH_REVISION;
  Header->BlockMap[0].NumBlocks = mNvStore.TotalSize / mNvStore.Nv->EraseSize;
  Header->BlockMap[0].Length = mNvStore.Nv->EraseSize;
  Header->Checksum = CalculateCheckSum16 ((UINT16 *)Header, Header->HeaderLength);
  Store = (VARIABLE_STORE_HEADER *)(Headers + Header->HeaderLength);
  CopyGuid (&Store->Signature, &gEfiAuthenticatedVariableGuid);
  Store->Size = mNvStore.Nv->VariableSize - Header->HeaderLength;
  Store->Format = VARIABLE_STORE_FORMATTED;
  Store->State = VARIABLE_STORE_HEALTHY;

  Status = OpenBootQspiWrite (mNvStore.Nv, mNvStore.Nv->VariableBase,
                              Headers, sizeof (Headers));
  if (EFI_ERROR (Status)) return Status;
  CopyMem (mNvStore.Cache, Headers, sizeof (Headers));
  return EFI_SUCCESS;
}

STATIC
VOID
EFIAPI
NvStoreVirtualAddressChange (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EfiConvertPointer (0, (VOID **)&mNvStore.Nv);
  EfiConvertPointer (0, (VOID **)&mNvStore.Cache);
  EfiConvertPointer (0, (VOID **)&mNvStore.Fvb.GetAttributes);
  EfiConvertPointer (0, (VOID **)&mNvStore.Fvb.SetAttributes);
  EfiConvertPointer (0, (VOID **)&mNvStore.Fvb.GetPhysicalAddress);
  EfiConvertPointer (0, (VOID **)&mNvStore.Fvb.GetBlockSize);
  EfiConvertPointer (0, (VOID **)&mNvStore.Fvb.Read);
  EfiConvertPointer (0, (VOID **)&mNvStore.Fvb.Write);
  EfiConvertPointer (0, (VOID **)&mNvStore.Fvb.EraseBlocks);
}

EFI_STATUS
EFIAPI
OpenBootNvStoreInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  CONST OPENBOOT_EXTENSION_HEADER  *Extension;
  EFI_STATUS                      Status;
  UINTN                           Pages;

  ZeroMem (&mNvStore, sizeof (mNvStore));
  Extension = OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_NVSTORE);
  if (Extension == NULL) return EFI_UNSUPPORTED;
  mNvStore.Nv = AllocateRuntimeCopyPool (sizeof (*mNvStore.Nv), Extension);
  if (mNvStore.Nv == NULL) return EFI_OUT_OF_RESOURCES;
  if ((mNvStore.Nv->VariableBase + mNvStore.Nv->VariableSize != mNvStore.Nv->FtwWorkingBase) ||
      (mNvStore.Nv->FtwWorkingBase + mNvStore.Nv->FtwWorkingSize != mNvStore.Nv->FtwSpareBase) ||
      (mNvStore.Nv->FtwSpareBase + mNvStore.Nv->FtwSpareSize >
       (UINT64)mNvStore.Nv->SectorCount * mNvStore.Nv->EraseSize))
  {
    return EFI_INVALID_PARAMETER;
  }
  mNvStore.TotalSize = mNvStore.Nv->VariableSize + mNvStore.Nv->FtwWorkingSize +
                       mNvStore.Nv->FtwSpareSize;
  if ((mNvStore.TotalSize == 0) ||
      (mNvStore.Nv->VariableSize != PcdGet32 (PcdVariableStoreSize)) ||
      ((mNvStore.TotalSize % mNvStore.Nv->EraseSize) != 0))
  {
    return EFI_INVALID_PARAMETER;
  }

  Status = OpenBootQspiInitialize (mNvStore.Nv);
  if (EFI_ERROR (Status)) return Status;
  Pages = EFI_SIZE_TO_PAGES (mNvStore.TotalSize);
  mNvStore.Cache = AllocateRuntimePages (Pages);
  if (mNvStore.Cache == NULL) return EFI_OUT_OF_RESOURCES;
  Status = OpenBootQspiRead (mNvStore.Nv, mNvStore.Nv->VariableBase,
                             mNvStore.Cache, mNvStore.TotalSize);
  if (EFI_ERROR (Status)) return Status;

  mNvStore.Attributes = EFI_FVB2_READ_ENABLED_CAP | EFI_FVB2_READ_STATUS |
                        EFI_FVB2_STICKY_WRITE | EFI_FVB2_MEMORY_MAPPED |
                        EFI_FVB2_ERASE_POLARITY | EFI_FVB2_WRITE_ENABLED_CAP |
                        EFI_FVB2_WRITE_STATUS | EFI_FVB2_WRITE_LOCK_CAP;
  if (!OPENBOOT_NVSTORE_WRITE_ALLOWED (mNvStore.Nv->Flags)) {
    mNvStore.Attributes |= EFI_FVB2_WRITE_LOCK_STATUS;
  }
  mNvStore.Fvb.GetAttributes = OpenBootFvbGetAttributes;
  mNvStore.Fvb.SetAttributes = OpenBootFvbSetAttributes;
  mNvStore.Fvb.GetPhysicalAddress = OpenBootFvbGetPhysicalAddress;
  mNvStore.Fvb.GetBlockSize = OpenBootFvbGetBlockSize;
  mNvStore.Fvb.Read = OpenBootFvbRead;
  mNvStore.Fvb.Write = OpenBootFvbWrite;
  mNvStore.Fvb.EraseBlocks = OpenBootFvbEraseBlocks;
  mNvStore.Fvb.ParentHandle = NULL;

  if (!NvStoreHeaderValid ()) {
    Status = NvStoreFormat ();
    if (EFI_ERROR (Status)) return Status;
  }
  PcdSet64S (PcdNvStoreCacheBase, (UINT64)(UINTN)mNvStore.Cache);

  mNvStoreHandle = NULL;
  Status = gBS->InstallMultipleProtocolInterfaces (
                  &mNvStoreHandle,
                  &gEfiFirmwareVolumeBlockProtocolGuid,
                  &mNvStore.Fvb,
                  NULL
                  );
  if (EFI_ERROR (Status)) return Status;
  return gBS->CreateEventEx (
                EVT_NOTIFY_SIGNAL,
                TPL_NOTIFY,
                NvStoreVirtualAddressChange,
                NULL,
                &gEfiEventVirtualAddressChangeGuid,
                &mNvStoreVirtualEvent
                );
}
