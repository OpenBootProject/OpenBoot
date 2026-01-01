/** @file
  Variable/FTW addresses in the persistent FVB runtime shadow.
  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <Uefi.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/PcdLib.h>
#include <Library/VariableFlashInfoLib.h>

STATIC
EFI_STATUS
NvStoreInfo (
  OUT EFI_PHYSICAL_ADDRESS  *BaseAddress,
  OUT UINT64                *Length,
  IN UINTN                  Offset,
  IN UINT64                 Size
  )
{
  UINT64  CacheBase;

  if ((BaseAddress == NULL) || (Length == NULL)) return EFI_INVALID_PARAMETER;
  CacheBase = PcdGet64 (PcdNvStoreCacheBase);
  if (CacheBase == 0) return EFI_NOT_FOUND;
  *BaseAddress = CacheBase + Offset;
  *Length = Size;
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
GetVariableFlashNvStorageInfo (
  OUT EFI_PHYSICAL_ADDRESS  *BaseAddress,
  OUT UINT64                *Length
  )
{
  CONST OPENBOOT_NVSTORE_EXTENSION  *Nv;

  Nv = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_NVSTORE);
  if (Nv == NULL) return EFI_NOT_FOUND;
  return NvStoreInfo (BaseAddress, Length, 0, Nv->VariableSize);
}

EFI_STATUS
EFIAPI
GetVariableFlashFtwWorkingInfo (
  OUT EFI_PHYSICAL_ADDRESS  *BaseAddress,
  OUT UINT64                *Length
  )
{
  CONST OPENBOOT_NVSTORE_EXTENSION  *Nv;

  Nv = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_NVSTORE);
  if (Nv == NULL) return EFI_NOT_FOUND;
  return NvStoreInfo (BaseAddress, Length, Nv->VariableSize, Nv->FtwWorkingSize);
}

EFI_STATUS
EFIAPI
GetVariableFlashFtwSpareInfo (
  OUT EFI_PHYSICAL_ADDRESS  *BaseAddress,
  OUT UINT64                *Length
  )
{
  CONST OPENBOOT_NVSTORE_EXTENSION  *Nv;

  Nv = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_NVSTORE);
  if (Nv == NULL) return EFI_NOT_FOUND;
  return NvStoreInfo (BaseAddress, Length,
                      Nv->VariableSize + Nv->FtwWorkingSize, Nv->FtwSpareSize);
}
