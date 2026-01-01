/** @file
  OpenBoot SEC: validate the stage-1 ABI, construct PI HOBs and enter DXE.

  Based on the PEI-less SEC flow in ArmPlatformPkg
  (ArmPlatformPkg/PeilessSec/PeilessSec.c from edk2).

  Copyright (c) 2011-2017, ARM Limited. All rights reserved.
  Copyright (c) 2026, Sasha Kot

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiPei.h>
#include <AArch64/AArch64.h>
#include <Library/ArmLib.h>
#include <Library/ArmPlatformLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/CpuExceptionHandlerLib.h>
#include <Library/DebugAgentLib.h>
#include <Library/DebugLib.h>
#include <Library/HobLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/PeilessSecMeasureLib.h>
#include <Library/PerformanceLib.h>
#include <Library/PrePiHobListPointerLib.h>
#include <Library/PrePiLib.h>
#include <Library/PrintLib.h>
#include <Library/SerialPortLib.h>
#include <Library/TimerLib.h>
#include <Ppi/SecPerformance.h>

//
// Bring-up: minimal direct-to-framebuffer text (no library dependency).
// 5x7 glyphs (font5x7.h, generated from Source Code Pro, OFL-1.1), 4x scale, packed 10-bit pixels like the stage-1 UI.
//
#include "font5x7.h"

#define PIX10(r, g, b) ((((UINT32)(b) & 0xff) << 2) | (((UINT32)(g) & 0xff) << 12) | (((UINT32)(r) & 0xff) << 22))

static void
FbTextAt (
  IN CONST OPENBOOT_UEFI_HANDOFF  *Handoff,
  IN UINTN                        Column,
  IN UINTN                        Row,
  IN CONST CHAR8                  *Text,
  IN UINT32                       Color
  )
{
  volatile UINT32  *Fb = (volatile UINT32 *)(UINTN)Handoff->FrameBufferBase;
  UINT64           Stride = Handoff->FrameBufferStride / 4;
  UINTN            col = Column;

  while (*Text) {
    UINT8  ch = (UINT8)*Text++;
    UINT32 c, r;
    if ((ch < 0x20) || (ch > 0x7e)) {
      ch = '?';
    }
    for (c = 0; c < 5; c++) {
      UINT8  bits = mFont5x7[ch - 0x20][c];
      for (r = 0; r < 7; r++) {
        if (bits & (1u << r)) {
          UINTN  x = col * 24 + c * 4;
          UINTN  y = Row * 40 + r * 4;
          UINTN  dx, dy;
          for (dy = 0; dy < 4; dy++) {
            for (dx = 0; dx < 4; dx++) {
              Fb[(y + dy) * Stride + x + dx] = Color;
            }
          }
        }
      }
    }
    col++;
  }
}


VOID
ArchInitialize (
  VOID
  );

EFI_STATUS
EFIAPI
MemoryPeim (
  IN EFI_PHYSICAL_ADDRESS  UefiMemoryBase,
  IN UINT64                UefiMemorySize
  );

EFI_STATUS
EFIAPI
PlatformPeim (
  VOID
  );

VOID
BuildMemoryTypeInformationHob (
  VOID
  );

STATIC
VOID
SecMain (
  IN CONST OPENBOOT_UEFI_HANDOFF  *Handoff,
  IN UINTN                        UefiMemoryBase,
  IN UINTN                        StackBase
  )
{
  EFI_HOB_HANDOFF_INFO_TABLE  *HobList;
  EFI_STATUS                  Status;
  UINT64                      StartTimeStamp;

  StartTimeStamp = PerformanceMeasurementEnabled () ? GetPerformanceCounter () : 0;
  HobList = HobConstructor (
              (VOID *)UefiMemoryBase,
              (UINTN)Handoff->UefiMemorySize,
              (VOID *)UefiMemoryBase,
              (VOID *)StackBase
              );
  PrePeiSetHobList (HobList);

  // The handoff is stage-1 memory, outside every region ArmConfigureMmu maps.
  // Copy it into the HOB list while the MMU is still off and use only the copy
  // from here on; DXE reads the same HOB.
  Handoff = BuildGuidDataHob (&gOpenBootHandoffHobGuid, (VOID *)Handoff, Handoff->TotalSize);
  if (Handoff == NULL) {
    CpuDeadLoop ();
  }

  OpenBootHandoffSet (Handoff);

  Status = MemoryPeim (UefiMemoryBase, Handoff->UefiMemorySize);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "OpenBoot: MemoryPeim failed: %r\n", Status));
    CpuDeadLoop ();
  }

  DEBUG ((DEBUG_INFO, "OpenBoot: building hobs\n"));
  BuildStackHob (StackBase, Handoff->StackSize);
  BuildCpuHob (ArmGetPhysicalAddressBits (), PcdGet8 (PcdPrePiCpuIoSize));
  SetBootMode (ArmPlatformGetBootMode ());

  Status = PlatformPeim ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "OpenBoot: PlatformPeim failed: %r\n", Status));
    CpuDeadLoop ();
  }
  DEBUG ((DEBUG_INFO, "OpenBoot: platform peim done\n"));

  PERF_START (NULL, "PEI", NULL, StartTimeStamp);
  ProcessLibraryConstructorList ();
  DEBUG ((DEBUG_INFO, "OpenBoot: ctors done\n"));

  Status = DecompressFirstFv ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "OpenBoot: FV decompression failed: %r\n", Status));
    CpuDeadLoop ();
  }
  DEBUG ((DEBUG_INFO, "OpenBoot: fv ready\n"));

  Status = MeasurePeilessSec ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "OpenBoot: SEC measurement failed: %r\n", Status));
    CpuDeadLoop ();
  }

  Status = LoadDxeCoreFromFv (NULL, 0);
  DEBUG ((DEBUG_ERROR, "OpenBoot: DXE Core returned: %r\n", Status));
  CpuDeadLoop ();
}

VOID

CEntryPoint (
  IN CONST OPENBOOT_UEFI_HANDOFF  *Handoff,
  IN UINTN                        UefiMemoryBase,
  IN UINTN                        StackBase
  )
{
  EFI_STATUS                    Status;
  CONST OPENBOOT_EL2_EXTENSION  *El2;

  OpenBootHandoffSet (Handoff);
  Status = OpenBootHandoffValidate (Handoff);
  if (EFI_ERROR (Status) ||
      (UefiMemoryBase != (UINTN)Handoff->UefiMemoryBase) ||
      (StackBase != (UINTN)Handoff->StackBase) ||
      (Handoff->FirmwareBase != FixedPcdGet64 (PcdFdBaseAddress)) ||
      (Handoff->FirmwareSize != FixedPcdGet32 (PcdFdSize)) ||
      (Handoff->FvBase != FixedPcdGet64 (PcdFvBaseAddress)) ||
      (Handoff->FvSize != FixedPcdGet32 (PcdFvSize)))
  {
    DEBUG ((DEBUG_ERROR, "OpenBoot: invalid handoff %p: %r\n", Handoff, Status));
    {
      CHAR8  vbuf[4][36];
      CONST CHAR8 hexd[] = "0123456789abcdef";
      UINTN  li, lj;
      UINT64 vals[4][2];
      vals[0][0] = (UINT64)UefiMemoryBase; vals[0][1] = Handoff->UefiMemoryBase;
      vals[1][0] = (UINT64)StackBase;      vals[1][1] = Handoff->StackBase;
      vals[2][0] = FixedPcdGet64 (PcdFdBaseAddress); vals[2][1] = Handoff->FirmwareBase;
      vals[3][0] = FixedPcdGet64 (PcdFvBaseAddress); vals[3][1] = Handoff->FvBase;
      for (li = 0; li < 4; li++) {
        UINTN pos = 0;
        UINT64 a = vals[li][0], b = vals[li][1];
        vbuf[li][pos++] = (a == b) ? 'Y' : 'N';
        vbuf[li][pos++] = ' ';
        for (lj = 0; lj < 16; lj++) vbuf[li][pos++] = hexd[(a >> (60 - lj * 4)) & 15];
        vbuf[li][pos++] = ' ';
        for (lj = 0; lj < 16; lj++) vbuf[li][pos++] = hexd[(b >> (60 - lj * 4)) & 15];
        vbuf[li][pos++] = 0;
      }
      FbTextAt (Handoff, 0, 0, "INVALID HANDOFF", PIX10 (255, 255, 255));
      FbTextAt (Handoff, 0, 2, vbuf[0], PIX10 (255, 255, 0));
      FbTextAt (Handoff, 0, 3, vbuf[1], PIX10 (255, 255, 0));
      FbTextAt (Handoff, 0, 4, vbuf[2], PIX10 (255, 255, 0));
      FbTextAt (Handoff, 0, 5, vbuf[3], PIX10 (255, 255, 0));
    }
    CpuDeadLoop ();
  }

  SerialPortInitialize ();
  InitializeCpuExceptionHandlers (NULL);
  {
    // The screen banner. DEBUG_INFO and below reach only the lifeline ring.
    CHAR8  banner[] = "OpenBoot UEFI\r\n";
    SerialPortWrite ((UINT8 *)banner, sizeof (banner) - 1);
  }
  DEBUG ((DEBUG_INFO, "OpenBoot: EDK II SEC at 0x%lx, handoff %p, CurrentEL %u\n",
          Handoff->FirmwareBase, Handoff, (UINT32)(ArmReadCurrentEL () >> 2)));
  El2 = OpenBootHandoffFindExtension (Handoff, OPENBOOT_EXT_EL2);
  if (El2 != NULL) {
    DEBUG ((DEBUG_INFO, "OpenBoot: EL2 resident, flags 0x%x\n", El2->Flags));
  }

  ArmPlatformInitialize (ArmReadMpidr ());
  ArchInitialize ();
  ArmDisableDataCache ();
  ArmInvalidateInstructionCache ();
  ArmEnableInstructionCache ();
  InvalidateDataCacheRange ((VOID *)UefiMemoryBase, (UINTN)Handoff->UefiMemorySize);
  InitializeDebugAgent (DEBUG_AGENT_INIT_POSTMEM_SEC, NULL, NULL);
  SaveAndSetDebugTimerInterrupt (TRUE);

  SecMain (Handoff, UefiMemoryBase, StackBase);
}
