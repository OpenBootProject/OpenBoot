/** @file
  Based on ArmPlatformPkg/MemoryInitPei/MemoryInitPeiLib.c and
  ArmVirtPkg/Library/ArmVirtMemoryInitPeiLib/ArmVirtMemoryInitPeiLib.c from edk2.

  Copyright (c) 2011-2015, ARM Limited. All rights reserved.
  Copyright (c) 2014, Linaro Limited. All rights reserved.
  Copyright (c) 2026, Sasha Kot

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiPei.h>
#include <Library/ArmMmuLib.h>
#include <Library/ArmPlatformLib.h>
#include <Library/DebugLib.h>
#include <Library/HobLib.h>
#include <Library/OpenBootHandoffLib.h>

VOID
BuildMemoryTypeInformationHob (
  VOID
  );

STATIC
UINTN
RegionCount (
  IN CONST ARM_MEMORY_REGION_DESCRIPTOR  *Table
  )
{
  UINTN  Count;

  for (Count = 0; Table[Count].Length != 0; ++Count) {
  }
  return Count;
}

//
// The AGX record's DRAM regions (entries 0..7; entry 8 is a VA, never reserved) are iBoot gfx-* carve-outs the GPU
// firmware owns. Where one falls inside the system memory this PEIM claims, the descriptor is split around it: the
// carve-out is published as EFI_RESOURCE_MEMORY_RESERVED (EfiReservedMemoryType in the memory map, so Windows never
// allocates it) and only the remainder stays EFI_RESOURCE_SYSTEM_MEMORY. The stage-1 planner (agx_reserve.c) already
// refused a launch whose reservations overlap the firmware's own ranges, so an intersection here can only be a
// system-memory claim, never a real collision; splitting keeps the result independent of GCD merge order.
//
STATIC
VOID
BuildClaimedRange (
  IN EFI_RESOURCE_ATTRIBUTE_TYPE  Attributes,
  IN EFI_PHYSICAL_ADDRESS         Base,
  IN UINT64                       Size,
  IN CONST UINT64                 *ResBase,
  IN CONST UINT64                 *ResSize,
  IN UINTN                        ResCount
  )
{
  UINT64  Cursor;
  UINTN   Index;

  if (Size == 0) {
    return;
  }
  Cursor = Base;
  for (Index = 0; Index < ResCount && Cursor < Base + Size; ++Index) {
    UINT64  REnd;
    UINT64  End = Base + Size;

    if (ResBase[Index] >= End) {
      break;
    }
    REnd = ResBase[Index] + ResSize[Index];
    if (REnd <= Cursor) {
      continue;
    }
    if (ResBase[Index] > Cursor) {
      BuildResourceDescriptorHob (EFI_RESOURCE_SYSTEM_MEMORY, Attributes, Cursor,
                                  ResBase[Index] - Cursor);
    }
    BuildResourceDescriptorHob (EFI_RESOURCE_MEMORY_RESERVED,
                                Attributes & ~EFI_RESOURCE_ATTRIBUTE_TESTED,
                                ResBase[Index], ResSize[Index]);
    Cursor = REnd;
  }
  if (Cursor < Base + Size) {
    BuildResourceDescriptorHob (EFI_RESOURCE_SYSTEM_MEMORY, Attributes, Cursor, Base + Size - Cursor);
  }
}

STATIC
VOID
BuildSystemMemory (
  IN CONST OPENBOOT_UEFI_HANDOFF  *Handoff,
  IN EFI_RESOURCE_ATTRIBUTE_TYPE  Attributes
  )
{
  CONST OPENBOOT_AGX_EXTENSION  *Agx;
  UINT64                        ResBase[OPENBOOT_AGX_REGIONS - 1];
  UINT64                        ResSize[OPENBOOT_AGX_REGIONS - 1];
  UINTN                         ResCount;
  UINTN                         Index;
  UINTN                       Swap;
  UINT64                        Base;
  UINT64                        Top;

  Agx = (CONST VOID *)OpenBootHandoffFindExtension (Handoff, OPENBOOT_EXT_AGX);
  ResCount = 0;
  if (Agx != NULL) {
    for (Index = 0; Index < OPENBOOT_AGX_REGIONS - 1; ++Index) {
      if (Agx->Region[Index][1] != 0) {
        ResBase[ResCount] = Agx->Region[Index][0];
        ResSize[ResCount] = Agx->Region[Index][1];
        ++ResCount;
      }
    }
    // insertion sort by base: BuildClaimedRange walks one cursor
    for (Index = 1; Index < ResCount; ++Index) {
      for (Swap = Index; Swap > 0 && ResBase[Swap - 1] > ResBase[Swap]; --Swap) {
        UINT64  B = ResBase[Swap - 1];
        UINT64  S = ResSize[Swap - 1];

        ResBase[Swap - 1] = ResBase[Swap];
        ResSize[Swap - 1] = ResSize[Swap];
        ResBase[Swap]     = B;
        ResSize[Swap]     = S;
      }
    }
  }

  Base = Handoff->SystemMemoryBase;
  Top  = Handoff->SystemMemoryBase + Handoff->SystemMemorySize;
  if (Handoff->FirmwareBase > Base) {
    BuildClaimedRange (Attributes, Base, Handoff->FirmwareBase - Base, ResBase, ResSize, ResCount);
  }
  BuildClaimedRange (Attributes, Handoff->FirmwareBase, Handoff->FirmwareSize, ResBase, ResSize, ResCount);
  if (Handoff->FirmwareBase + Handoff->FirmwareSize < Top) {
    BuildClaimedRange (Attributes, Handoff->FirmwareBase + Handoff->FirmwareSize,
                       Top - Handoff->FirmwareBase - Handoff->FirmwareSize, ResBase, ResSize, ResCount);
  }
}

EFI_STATUS
EFIAPI
MemoryPeim (
  IN EFI_PHYSICAL_ADDRESS  UefiMemoryBase,
  IN UINT64                UefiMemorySize
  )
{
  CONST OPENBOOT_UEFI_HANDOFF   *Handoff;
  ARM_MEMORY_REGION_DESCRIPTOR  *MemoryTable;
  EFI_RESOURCE_ATTRIBUTE_TYPE   Attributes;
  VOID                          *TranslationTableBase;
  UINTN                         TranslationTableSize;
  EFI_STATUS                    Status;

  Handoff = OpenBootHandoffGet ();
  if ((Handoff == NULL) || (UefiMemoryBase != Handoff->UefiMemoryBase) ||
      (UefiMemorySize != Handoff->UefiMemorySize))
  {
    return EFI_INVALID_PARAMETER;
  }

  Attributes = EFI_RESOURCE_ATTRIBUTE_PRESENT |
               EFI_RESOURCE_ATTRIBUTE_INITIALIZED |
               EFI_RESOURCE_ATTRIBUTE_WRITE_BACK_CACHEABLE |
               EFI_RESOURCE_ATTRIBUTE_TESTED;
  BuildSystemMemory (Handoff, Attributes);

  // The FD remains allocated for the lifetime of the DXE firmware.
  BuildMemoryAllocationHob (Handoff->FirmwareBase, Handoff->FirmwareSize, EfiBootServicesData);
  ArmPlatformGetVirtualMemoryMap (&MemoryTable);
  Status = ArmConfigureMmu (MemoryTable, &TranslationTableBase, &TranslationTableSize);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "OpenBoot: failed to configure MMU: %r\n", Status));
    return Status;
  }
  DEBUG ((DEBUG_INFO, "OpenBoot: MMU on, %u regions\n", (UINT32)RegionCount (MemoryTable)));

  if (FeaturePcdGet (PcdPrePiProduceMemoryTypeInformationHob)) {
    BuildMemoryTypeInformationHob ();
  }

  return EFI_SUCCESS;
}
