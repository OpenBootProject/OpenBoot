// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// SEC MMU map: every register window an OpenBoot DXE driver touches is device
// memory, while the debug core's windows and the QSPI stay unmapped.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <Library/ArmPlatformLib.h>
#include <Library/OpenBootAnsStartLib.h>
#include <Library/OpenBootDmaLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/OpenBootQspiLib.h>

// Test data only, not the M5 address map.
#define SYSMEM_BASE  0x10000000000ULL
#define QSPI_P       0x505110000ULL
#define QSPI_C       0x505118800ULL
#define DBG_CTRL     0x702280000ULL
#define DBG_DART     0x702f80000ULL
#define DBG_RANGE    0x703000000ULL

STATIC UINT8  mBuffer[4096] __attribute__ ((aligned (8)));
STATIC UINTN  mUsed;

STATIC VOID *
Append (UINT32 Type, UINT32 Size)
{
  OPENBOOT_EXTENSION_HEADER  *Header = (VOID *)(mBuffer + mUsed);

  assert (Size % 8 == 0 && mUsed + Size <= sizeof (mBuffer));
  Header->Type = Type;
  Header->Size = Size;
  mUsed += Size;
  return Header;
}

STATIC ARM_MEMORY_REGION_DESCRIPTOR  *mMap;

STATIC int
DeviceCovers (UINT64 Base, UINT64 Size)
{
  for (UINTN i = 0; mMap[i].Length != 0; ++i) {
    if ((mMap[i].Attributes == ARM_MEMORY_REGION_ATTRIBUTE_DEVICE) &&
        (Base >= mMap[i].PhysicalBase) && (Base + Size <= mMap[i].PhysicalBase + mMap[i].Length))
    {
      return 1;
    }
  }
  return 0;
}

STATIC int
AnyRegionTouches (UINT64 Base, UINT64 Size)
{
  for (UINTN i = 0; mMap[i].Length != 0; ++i) {
    if ((Base < mMap[i].PhysicalBase + mMap[i].Length) && (mMap[i].PhysicalBase < Base + Size)) {
      return 1;
    }
  }
  return 0;
}

int
main (void)
{
  OPENBOOT_UEFI_HANDOFF         *Handoff = (VOID *)mBuffer;
  OPENBOOT_NVSTORE_EXTENSION    *NvStore;
  OPENBOOT_NVME_EXTENSION       *Nvme;
  OPENBOOT_ANS_START_EXTENSION  *Ans;
  OPENBOOT_VANS_EXTENSION       *Vans;
  OPENBOOT_XHCI_EXTENSION       *Xhci[3];
  OPENBOOT_DEBUG_EXTENSION      *Debug;

  mUsed = sizeof (*Handoff);
  Handoff->HeaderSize       = sizeof (*Handoff);
  Handoff->Flags            = OPENBOOT_HANDOFF_HAS_AIC | OPENBOOT_HANDOFF_HAS_FRAME_BUFFER;
  Handoff->SystemMemoryBase = SYSMEM_BASE;
  Handoff->SystemMemorySize = 0x100000000ULL;
  Handoff->AicBase          = 0x2a0000000ULL;
  Handoff->AicSize          = 0x184000ULL;
  Handoff->FrameBufferBase  = 0x20000000000ULL;
  Handoff->FrameBufferSize  = 0x2000000ULL;
  Handoff->LogCarveoutBase  = 0x20100000000ULL;
  Handoff->LogCarveoutSize  = 0x100000ULL;

  NvStore = Append (OPENBOOT_EXT_NVSTORE, sizeof (*NvStore));
  NvStore->ControllerPBase = QSPI_P;
  NvStore->ControllerCBase = QSPI_C;

  Nvme = Append (OPENBOOT_EXT_NVME, sizeof (*Nvme));
  // ADT-style sizes smaller than the registers the drivers use (m2a-t7h).
  Nvme->NvmeBase = 0x45dcc0000ULL;
  Nvme->NvmeSize = 0x4000ULL;
  Nvme->SartBase = 0x393c50000ULL;
  Nvme->SartSize = 0x40ULL;
  Nvme->AscBase  = 0x393400000ULL;
  Nvme->AscSize  = 0x4000ULL;

  Ans = Append (OPENBOOT_EXT_ANS_START, sizeof (*Ans));
  Ans->RvbarBase = 0x393d00000ULL;
  Ans->RvbarSize = 0x10000ULL;

  Vans = Append (OPENBOOT_EXT_VANS, sizeof (*Vans));
  Vans->Base = 0x1F001100000ULL;
  Vans->Size = OPENBOOT_VANS_SIZE;
  Vans->Intid = 97;

  for (UINTN i = 0; i < 3; ++i) {
    Xhci[i] = Append (OPENBOOT_EXT_XHCI, sizeof (*Xhci[i]));
    Xhci[i]->ControllerBase = 0x7c2280000ULL + i * 0x4000000ULL;
    Xhci[i]->ControllerSize = 0x100000ULL;
    Xhci[i]->DartBase       = 0x7c2f80000ULL + i * 0x4000000ULL;
    Xhci[i]->DartSid        = 1;
  }
  // A record whose DART lies inside a debug range must not be mapped.
  Xhci[2]->DartBase = DBG_RANGE + 0x8000;

  Debug = Append (OPENBOOT_EXT_DEBUG, sizeof (*Debug));
  Debug->ControllerBase  = DBG_CTRL;
  Debug->DartBase        = DBG_DART;
  Debug->RangeCount      = 1;
  Debug->Ranges[0].Base  = DBG_RANGE;
  Debug->Ranges[0].Size  = 0x100000ULL;

  Handoff->TotalSize = (UINT32)mUsed;
  OpenBootHandoffSet (Handoff);
  ArmPlatformGetVirtualMemoryMap (&mMap);

  assert (DeviceCovers (Handoff->AicBase, Handoff->AicSize));
  // UEFI keeps off the SPI NOR: the QSPI stays unmapped.
  assert (!AnyRegionTouches (QSPI_P, OPENBOOT_QSPI_P_WINDOW_SIZE));
  assert (!AnyRegionTouches (QSPI_C, OPENBOOT_QSPI_C_WINDOW_SIZE));
  assert (DeviceCovers (Nvme->NvmeBase, OPENBOOT_NVME_WINDOW_SIZE));
  assert (DeviceCovers (Nvme->NvmeBase + 0x24908, 4));  // the m2a-t7h fault
  assert (DeviceCovers (Nvme->SartBase, OPENBOOT_SART_WINDOW_SIZE));
  assert (DeviceCovers (Nvme->AscBase, OPENBOOT_ASC_WINDOW_SIZE));
  assert (DeviceCovers (Ans->RvbarBase, Ans->RvbarSize));
  assert (DeviceCovers (Vans->Base, Vans->Size));
  for (UINTN i = 0; i < 2; ++i) {
    assert (DeviceCovers (Xhci[i]->ControllerBase, Xhci[i]->ControllerSize));
    assert (DeviceCovers (Xhci[i]->DartBase, OPENBOOT_DART_WINDOW_SIZE));
  }
  assert (DeviceCovers (Xhci[2]->ControllerBase, Xhci[2]->ControllerSize));
  assert (!AnyRegionTouches (DBG_CTRL, EFI_PAGE_SIZE));
  assert (!AnyRegionTouches (DBG_DART, EFI_PAGE_SIZE));
  assert (!AnyRegionTouches (DBG_RANGE, Debug->Ranges[0].Size));
  // DRAM stays write-back: no device window inside it.
  for (UINTN i = 1; mMap[i].Length != 0; ++i) {
    assert ((mMap[i].Attributes != ARM_MEMORY_REGION_ATTRIBUTE_DEVICE) ||
            (mMap[i].PhysicalBase >= SYSMEM_BASE + Handoff->SystemMemorySize) ||
            (mMap[i].PhysicalBase + mMap[i].Length <= SYSMEM_BASE));
  }

  // A NATIVE NVME record (the guest owns the ANS): OpenBootAnsDxe drives it, so the windows of the ACPI node and EL2's info page are mapped.
  Nvme->Flags = OPENBOOT_NVME_F_NATIVE;
  OpenBootHandoffSet (Handoff);
  ArmPlatformGetVirtualMemoryMap (&mMap);
  assert (DeviceCovers (Nvme->NvmeBase, OPENBOOT_NVME_NATIVE_BAR_SIZE));
  assert (DeviceCovers (Nvme->SartBase, OPENBOOT_NVME_NATIVE_SART_SIZE));
  assert (DeviceCovers (Nvme->AscBase, OPENBOOT_NVME_NATIVE_ASC_SIZE));
  assert (DeviceCovers (OPENBOOT_NVME_NATIVE_INFO_BASE, OPENBOOT_NVME_NATIVE_INFO_SIZE));
  assert (DeviceCovers (Vans->Base, Vans->Size));   // the other windows are as before
  assert (DeviceCovers (Ans->RvbarBase, Ans->RvbarSize));

  puts ("OpenBoot SEC MMIO map tests OK");
  return 0;
}
