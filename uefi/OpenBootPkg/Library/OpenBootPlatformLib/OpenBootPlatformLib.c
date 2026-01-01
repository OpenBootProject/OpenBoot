/** @file
  The ArmPlatformGetBootMode, ArmPlatformInitialize and ArmPlatformGetPlatformPpiList
  stubs are based on ArmPlatformPkg/Library/ArmPlatformLibNull from edk2.

  Copyright (c) 2011-2012, ARM Limited. All rights reserved.
  Copyright (c) 2026, Sasha Kot

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Library/ArmLib.h>
#include <Library/ArmPlatformLib.h>
#include <Library/OpenBootAnsStartLib.h>
#include <Library/OpenBootDmaLib.h>
#include <Library/OpenBootHandoffLib.h>

// SystemMemory, AIC, FB, log, NVMe, SART, ASC, RVBAR,
// two windows per XHCI record, and the terminator.
#define OPENBOOT_MAX_XHCI_RECORDS  8
#define OPENBOOT_MEMORY_MAP_SIZE   (9 + 2 * OPENBOOT_MAX_XHCI_RECORDS)

STATIC ARM_MEMORY_REGION_DESCRIPTOR  mMemoryMap[OPENBOOT_MEMORY_MAP_SIZE];

STATIC
BOOLEAN
RangesOverlap (
  IN UINT64  Base1,
  IN UINT64  Size1,
  IN UINT64  Base2,
  IN UINT64  Size2
  )
{
  return (Base1 < Base2 + Size2) && (Base2 < Base1 + Size1);
}

// The debug core's windows stay hidden from UEFI (EXT_DEBUG, DC-18).
STATIC
BOOLEAN
OverlapsDebug (
  IN CONST OPENBOOT_DEBUG_EXTENSION  *Debug,
  IN UINT64                          Base,
  IN UINT64                          Size
  )
{
  UINTN  Range;

  if (Debug == NULL) {
    return FALSE;
  }
  if (RangesOverlap (Base, Size, Debug->ControllerBase & ~(UINT64)EFI_PAGE_MASK, EFI_PAGE_SIZE) ||
      RangesOverlap (Base, Size, Debug->DartBase & ~(UINT64)EFI_PAGE_MASK, EFI_PAGE_SIZE))
  {
    return TRUE;
  }
  for (Range = 0; Range < Debug->RangeCount && Range < OPENBOOT_DEBUG_MAX_RANGES; ++Range) {
    if (RangesOverlap (Base, Size, Debug->Ranges[Range].Base, Debug->Ranges[Range].Size)) {
      return TRUE;
    }
  }
  return FALSE;
}

// Map a register window that one of our DXE drivers touches as device memory,
// page-rounded. Windows already inside an earlier region are not added twice.
STATIC
VOID
AddDeviceWindow (
  IN OUT UINTN                           *Index,
  IN     CONST OPENBOOT_DEBUG_EXTENSION  *Debug,
  IN     UINT64                          Base,
  IN     UINT64                          Size
  )
{
  UINT64  Start;
  UINT64  End;
  UINTN   Prior;

  if ((Base == 0) || (Size == 0) || (Size > MAX_UINT64 - EFI_PAGE_MASK) ||
      (Base > MAX_UINT64 - EFI_PAGE_MASK - Size))
  {
    return;
  }
  Start = Base & ~(UINT64)EFI_PAGE_MASK;
  End   = (Base + Size + EFI_PAGE_MASK) & ~(UINT64)EFI_PAGE_MASK;
  if ((*Index >= OPENBOOT_MEMORY_MAP_SIZE - 1) || OverlapsDebug (Debug, Start, End - Start)) {
    return;
  }
  for (Prior = 0; Prior < *Index; ++Prior) {
    if (!RangesOverlap (Start, End - Start, mMemoryMap[Prior].PhysicalBase, mMemoryMap[Prior].Length)) {
      continue;
    }
    // Never turn DRAM, the frame buffer or the log into device memory.
    if ((mMemoryMap[Prior].Attributes != ARM_MEMORY_REGION_ATTRIBUTE_DEVICE) ||
        ((Start >= mMemoryMap[Prior].PhysicalBase) &&
         (End <= mMemoryMap[Prior].PhysicalBase + mMemoryMap[Prior].Length)))
    {
      return;
    }
  }
  mMemoryMap[*Index].PhysicalBase = Start;
  mMemoryMap[*Index].VirtualBase  = Start;
  mMemoryMap[*Index].Length       = End - Start;
  mMemoryMap[*Index].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_DEVICE;
  ++*Index;
}

STATIC
VOID
AddDriverMmio (
  IN     CONST OPENBOOT_UEFI_HANDOFF  *Handoff,
  IN OUT UINTN                        *Index
  )
{
  CONST OPENBOOT_DEBUG_EXTENSION      *Debug;
  CONST OPENBOOT_NVME_EXTENSION       *Nvme;
  CONST OPENBOOT_ANS_START_EXTENSION  *AnsStart;
  CONST OPENBOOT_EXTENSION_HEADER     *Header;
  CONST OPENBOOT_XHCI_EXTENSION       *Xhci;
  CONST OPENBOOT_VANS_EXTENSION       *Vans;

  Debug = OpenBootHandoffFindExtension (Handoff, OPENBOOT_EXT_DEBUG);

  // The QSPI (NVSTORE record) is not mapped: UEFI must not touch the SPI NOR,
  // so any access faults instead of reaching the macOS NVRAM.

  Nvme = OpenBootHandoffFindExtension (Handoff, OPENBOOT_EXT_NVME);
  // A NATIVE record (the guest owns the ANS): OpenBootAnsDxe drives the controller, with the window sizes of the ACPI node, and reads EL2's info page.
  if ((Nvme != NULL) && ((Nvme->Flags & OPENBOOT_NVME_F_NATIVE) != 0)) {
    AddDeviceWindow (Index, Debug, Nvme->NvmeBase, OPENBOOT_NVME_NATIVE_BAR_SIZE);
    AddDeviceWindow (Index, Debug, Nvme->SartBase, OPENBOOT_NVME_NATIVE_SART_SIZE);
    AddDeviceWindow (Index, Debug, Nvme->AscBase, OPENBOOT_NVME_NATIVE_ASC_SIZE);
    AddDeviceWindow (Index, Debug, OPENBOOT_NVME_NATIVE_INFO_BASE, OPENBOOT_NVME_NATIVE_INFO_SIZE);
  } else if (Nvme != NULL) {
    // The ADT reg sizes can be smaller than the register range our drivers
    // use (m2a-t7h: NvmeBase + 0x24908), so map at least our own windows.
    AddDeviceWindow (Index, Debug, Nvme->NvmeBase, MAX (Nvme->NvmeSize, OPENBOOT_NVME_WINDOW_SIZE));
    AddDeviceWindow (Index, Debug, Nvme->SartBase, MAX (Nvme->SartSize, OPENBOOT_SART_WINDOW_SIZE));
    AddDeviceWindow (Index, Debug, Nvme->AscBase, MAX (Nvme->AscSize, OPENBOOT_ASC_WINDOW_SIZE));
  }

  // vANS: the window EL2 emulates in place of the real ANS (include/vans_regs.h); the only NVMe registers OpenBootNvmeDxe sees.
  Vans = OpenBootHandoffFindExtension (Handoff, OPENBOOT_EXT_VANS);
  if (Vans != NULL) {
    AddDeviceWindow (Index, Debug, Vans->Base, Vans->Size);
  }

  AnsStart = OpenBootHandoffFindExtension (Handoff, OPENBOOT_EXT_ANS_START);
  if (AnsStart != NULL) {
    AddDeviceWindow (Index, Debug, AnsStart->RvbarBase, AnsStart->RvbarSize);
  }

  for (Header = NULL;
       (Header = OpenBootHandoffFindNextExtension (Handoff, OPENBOOT_EXT_XHCI, Header)) != NULL;)
  {
    Xhci = (CONST VOID *)Header;
    AddDeviceWindow (Index, Debug, Xhci->ControllerBase, Xhci->ControllerSize);
    AddDeviceWindow (Index, Debug, Xhci->DartBase, OPENBOOT_DART_WINDOW_SIZE);
  }
}

EFI_BOOT_MODE
ArmPlatformGetBootMode (
  VOID
  )
{
  return BOOT_WITH_FULL_CONFIGURATION;
}

RETURN_STATUS
ArmPlatformInitialize (
  IN UINTN  MpId
  )
{
  return RETURN_SUCCESS;
}

VOID
ArmPlatformGetVirtualMemoryMap (
  OUT ARM_MEMORY_REGION_DESCRIPTOR  **VirtualMemoryMap
  )
{
  CONST OPENBOOT_UEFI_HANDOFF  *Handoff;
  UINTN                        Index;

  Handoff = OpenBootHandoffGet ();
  Index = 0;
  mMemoryMap[Index].PhysicalBase = Handoff->SystemMemoryBase;
  mMemoryMap[Index].VirtualBase = Handoff->SystemMemoryBase;
  mMemoryMap[Index].Length = Handoff->SystemMemorySize;
  mMemoryMap[Index].Attributes = ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK;
  ++Index;

  if ((Handoff->Flags & OPENBOOT_HANDOFF_HAS_AIC) != 0) {
    mMemoryMap[Index].PhysicalBase = Handoff->AicBase;
    mMemoryMap[Index].VirtualBase = Handoff->AicBase;
    mMemoryMap[Index].Length = Handoff->AicSize;
    mMemoryMap[Index].Attributes = ARM_MEMORY_REGION_ATTRIBUTE_DEVICE;
    ++Index;
  }

  if ((Handoff->Flags & OPENBOOT_HANDOFF_HAS_FRAME_BUFFER) != 0) {
    mMemoryMap[Index].PhysicalBase = Handoff->FrameBufferBase;
    mMemoryMap[Index].VirtualBase = Handoff->FrameBufferBase;
    mMemoryMap[Index].Length = Handoff->FrameBufferSize;
    mMemoryMap[Index].Attributes = ARM_MEMORY_REGION_ATTRIBUTE_WRITE_THROUGH;
    ++Index;
  }

  /* Stage-1 persistent debug-log carveout (ring + read bounce).  Identity
   * mapped, write-through: pre-MMU and post-MMU writes must both land, and
   * the ring must stay coherent for the next boot.  Without this region the
   * first DEBUG print after the MMU comes up faults and resets the box. */
  if ((Handoff->HeaderSize >= 320) && (Handoff->LogCarveoutBase != 0) &&
      (Handoff->LogCarveoutSize != 0))
  {
    mMemoryMap[Index].PhysicalBase = Handoff->LogCarveoutBase;
    mMemoryMap[Index].VirtualBase  = Handoff->LogCarveoutBase;
    mMemoryMap[Index].Length       = Handoff->LogCarveoutSize;
    mMemoryMap[Index].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_WRITE_THROUGH;
    ++Index;
  }

  AddDriverMmio (Handoff, &Index);

  mMemoryMap[Index].PhysicalBase = 0;
  mMemoryMap[Index].VirtualBase = 0;
  mMemoryMap[Index].Length = 0;
  mMemoryMap[Index].Attributes = 0;
  *VirtualMemoryMap = mMemoryMap;
}

VOID
ArmPlatformGetPlatformPpiList (
  OUT UINTN                   *PpiListSize,
  OUT EFI_PEI_PPI_DESCRIPTOR  **PpiList
  )
{
  *PpiListSize = 0;
  *PpiList = NULL;
}
