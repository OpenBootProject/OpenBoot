/** @file
  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiPei.h>
#include <Uefi/UefiSpec.h>
#include <Library/OpenBootHandoffLib.h>
#include <Protocol/GraphicsOutput.h>

//
// OPENBOOT_HANDOFF_SEC_LITE (set by OpenBootHandoffSecLib.inf): the SEC image has a fixed budget (its .text must stay below the next 2 KiB step of the
// PE image, tests/check_sec_headroom.sh) and SEC reads only the core header and the EL2 record. SEC therefore checks the core header, the CRC and the
// framing of every record (size, alignment, type, the size each type must have), plus the EL2 record's fields, and leaves every other record's
// field-by-field content check (XHCI, NVME, RTC, DEBUG, VXHCI, VANS, USBPT, BOOTPOLICY, CPUSPEED, CPUPERF, DISPLAY, ANS_START, NVSTORE, SMP, AIC,
// SERIAL, RUNTIME and the cross-record rules) to the DXE: those records have no consumer before the DXE, and a handoff that only fails them still
// boots SEC but is refused by OpenBootHandoffGet (DxeHandoff.c) before any driver reads it, exactly as for BOOTPOLICY/CPUSPEED before. The DXE copy
// of this file has every check.
//

STATIC
UINT32
HandoffCrc32Update (
  IN UINT32       Crc,
  IN CONST UINT8  *Data,
  IN UINTN        Size
  )
{
  UINTN  Index;
  UINTN  Bit;


  for (Index = 0; Index < Size; ++Index) {
    Crc ^= Data[Index];
    for (Bit = 0; Bit < 8; ++Bit) {
      Crc = (Crc >> 1) ^ (0xEDB88320U & (0U - (Crc & 1U)));
    }
  }

  return ~Crc;
}

STATIC
BOOLEAN
HandoffRangeValid (
  IN UINT64  Base,
  IN UINT64  Size,
  IN UINT64  Alignment
  )
{
  if ((Size == 0) || (Alignment == 0) || ((Base & (Alignment - 1)) != 0) ||
      ((Size & (Alignment - 1)) != 0) || (Base > MAX_UINT64 - Size))
  {
    return FALSE;
  }

  return TRUE;
}

STATIC
BOOLEAN
HandoffRangeInside (
  IN UINT64  InnerBase,
  IN UINT64  InnerSize,
  IN UINT64  OuterBase,
  IN UINT64  OuterSize
  )
{
  return (InnerBase >= OuterBase) &&
         (InnerBase - OuterBase <= OuterSize) &&
         (InnerSize <= OuterSize - (InnerBase - OuterBase));
}

STATIC
BOOLEAN
HandoffAicRegisterInside (
  IN CONST OPENBOOT_UEFI_HANDOFF  *Handoff,
  IN UINT64                       Offset,
  IN UINT32                       Stride
  )
{
  UINT64  Last;

  if ((Offset > MAX_UINT64 - ((UINT64)Stride * (Handoff->AicDieCount - 1))) ||
      (Handoff->AicIrqsPerDie == 0))
  {
    return FALSE;
  }
  Last = Offset + (UINT64)Stride * (Handoff->AicDieCount - 1) +
         ((Handoff->AicIrqsPerDie - 1) / 32) * sizeof (UINT32);
  return (Last <= MAX_UINT64 - sizeof (UINT32)) &&
         (Last + sizeof (UINT32) <= Handoff->AicSize);
}

STATIC
BOOLEAN
HandoffBlockSizeValid (
  IN UINT32  BlockSize
  )
{
  return (BlockSize == 512) || (BlockSize == 1024) ||
         (BlockSize == 2048) || (BlockSize == 4096);
}

CONST OPENBOOT_EXTENSION_HEADER *
EFIAPI
OpenBootHandoffFindNextExtension (
  IN CONST OPENBOOT_UEFI_HANDOFF       *Handoff,
  IN UINT32                            Type,
  IN CONST OPENBOOT_EXTENSION_HEADER   *Previous
  )
{
  CONST OPENBOOT_EXTENSION_HEADER  *Extension;
  UINTN                           Offset;
  BOOLEAN                         Skipping;

  if ((Handoff == NULL) || (Handoff->TotalSize < sizeof (*Handoff)) ||
      (Handoff->TotalSize > OPENBOOT_HANDOFF_MAX_TOTAL_SIZE))
  {
    return NULL;
  }
  Offset   = sizeof (*Handoff);
  Skipping = (Previous != NULL);
  while (Offset + sizeof (OPENBOOT_EXTENSION_HEADER) <= Handoff->TotalSize) {
    Extension = (CONST OPENBOOT_EXTENSION_HEADER *)((CONST UINT8 *)Handoff + Offset);
    if ((Extension->Size < sizeof (*Extension)) || ((Extension->Size & 7) != 0) ||
        (Extension->Size > Handoff->TotalSize - Offset) || (Extension->Reserved != 0))
    {
      return NULL;
    }
    if (!Skipping && (Extension->Type == Type)) {
      return Extension;
    }
    if (Extension == Previous) {
      Skipping = FALSE;
    }
    Offset += Extension->Size;
  }
  return NULL;
}

CONST VOID *
EFIAPI
OpenBootHandoffFindExtension (
  IN CONST OPENBOOT_UEFI_HANDOFF  *Handoff,
  IN UINT32                       Type
  )
{
  return OpenBootHandoffFindNextExtension (Handoff, Type, NULL);
}

//
// An informational record this validator cannot read is skipped, not refused: OPENBOOT_EXT_CPUSPEED (the SMBIOS speed and name; the
// guest runs the same without it) of another Version, or of the size that is not this Version's. Its consumer applies the same test.
//
STATIC
BOOLEAN
OpenBootExtensionIsSkipped (
  IN CONST OPENBOOT_EXTENSION_HEADER  *Extension
  )
{
  return (Extension->Type == OPENBOOT_EXT_CPUSPEED) &&
         ((Extension->Size != sizeof (OPENBOOT_CPUSPEED_EXTENSION)) ||
          (((CONST OPENBOOT_CPUSPEED_EXTENSION *)Extension)->Version != OPENBOOT_CPUSPEED_VERSION));
}

//
// SEC has no room for this (its firmware volume holds the image with 8 bytes to spare, commit 266b4e6; the rules cost about 250 bytes
// at -Oz): OpenBootHandoffSecLib.inf defines OPENBOOT_SEC_NO_MTP_RULES, so the SEC build treats a Kind 1 record like a Kind from 2 up
// (size and framing checked, fields not). Every other build (host tests, the producer's consistency test) applies the rules.
//
// One Kind 1 (MTP) USBPT record, and the pair rule: Port 0 (the mailbox window) and Port 1 (the DockChannel window) each present
// exactly once in the handoff, so a device is both windows or none. Port 0 carries Intid (0 or 32..1019) and the MTP flag bits 0..2;
// Port 1 carries neither. The window is 4 KiB aligned, nonzero and ends at or below 2^40.
//
#ifndef OPENBOOT_SEC_NO_MTP_RULES
#define OPENBOOT_USBPT_MTP_END_MAX  0x10000000000ULL

STATIC
BOOLEAN
HandoffMtpRecordValid (
  IN CONST OPENBOOT_UEFI_HANDOFF    *Handoff,
  IN CONST OPENBOOT_USBPT_EXTENSION  *Pt
  )
{
  CONST OPENBOOT_EXTENSION_HEADER  *Next;
  UINT32                           Same;
  UINT32                           Other;

  if ((Pt->Version != OPENBOOT_USBPT_VERSION) || (Pt->Port > 1) || (Pt->Hid != OPENBOOT_USBPT_HID_OBHD0001) ||
      (Pt->Cca != 0) || (Pt->Reserved != 0) ||
      (Pt->Base == 0) || (Pt->Size == 0) || (((Pt->Base | Pt->Size) & (SIZE_4KB - 1)) != 0) ||
      (Pt->Size > OPENBOOT_USBPT_MTP_END_MAX) || (Pt->Base > OPENBOOT_USBPT_MTP_END_MAX - Pt->Size))
  {
    return FALSE;
  }
  if (Pt->Port == 0) {
    if (((Pt->Intid != 0) && ((Pt->Intid < 32) || (Pt->Intid > 1019))) ||
        ((Pt->Flags & ~(OPENBOOT_USBPT_MTP_KBD_READY | OPENBOOT_USBPT_MTP_TP_LOADED | OPENBOOT_USBPT_MTP_DEBUG_LINK)) != 0))
    {
      return FALSE;
    }
  } else if ((Pt->Intid | Pt->Flags) != 0) {
    return FALSE;
  }

  Same  = 0;
  Other = 0;
  for (Next = NULL; (Next = OpenBootHandoffFindNextExtension (Handoff, OPENBOOT_EXT_USBPT, Next)) != NULL;) {
    CONST OPENBOOT_USBPT_EXTENSION  *Rec = (CONST VOID *)Next;

    if (Rec->Kind == OPENBOOT_USBPT_KIND_MTP) {
      Same  += (Rec->Port == Pt->Port);
      Other += (Rec->Port == (Pt->Port ^ 1));
    }
  }
  return (Same == 1) && (Other == 1);
}
#endif

#ifndef OPENBOOT_HANDOFF_SEC_LITE
STATIC
BOOLEAN
HandoffCpuPerfValid (
  IN CONST OPENBOOT_CPUPERF_EXTENSION  *Perf
  )
{
  UINTN  Index;
  UINTN  State;

  if ((Perf->Version != OPENBOOT_CPUPERF_VERSION) ||
      ((Perf->Flags & ~OPENBOOT_CPUPERF_CPPC_VALID) != 0) ||
      (((Perf->Flags & OPENBOOT_CPUPERF_CPPC_VALID) != 0) != ((Perf->CppcBase != 0) && (Perf->CppcSize != 0))) ||
      (((Perf->Flags & OPENBOOT_CPUPERF_CPPC_VALID) == 0) && ((Perf->CppcBase != 0) || (Perf->CppcSize != 0))) ||
      (Perf->ClusterCount == 0) || (Perf->ClusterCount > OPENBOOT_CPUPERF_MAX_CLUSTERS) ||
      (Perf->CpuCount == 0) || (Perf->CpuCount > 18) ||
      (Perf->Header.Reserved != 0))
  {
    return FALSE;
  }
  for (Index = 0; Index < sizeof (Perf->Reserved8); ++Index) {
    if (Perf->Reserved8[Index] != 0) {
      return FALSE;
    }
  }
  for (Index = 0; Index < sizeof (Perf->CpuCluster); ++Index) {
    if (Index < Perf->CpuCount) {
      if (Perf->CpuCluster[Index] >= Perf->ClusterCount) {
        return FALSE;
      }
    } else if (Perf->CpuCluster[Index] != 0) {
      return FALSE;
    }
  }
  for (Index = 0; Index < OPENBOOT_CPUPERF_MAX_CLUSTERS; ++Index) {
    CONST OPENBOOT_CPUPERF_CLUSTER  *Cl = &Perf->Clusters[Index];

    if (Index >= Perf->ClusterCount) {
      CONST UINT8  *Byte = (CONST UINT8 *)Cl;
      UINTN        Offset;

      for (Offset = 0; Offset < sizeof (*Cl); ++Offset) {
        if (Byte[Offset] != 0) {
          return FALSE;
        }
      }
      continue;
    }
    if (((Cl->Flags & ~OPENBOOT_CPUPERF_CL_P) != 0) ||
        (Cl->StateCount == 0) || (Cl->StateCount > OPENBOOT_CPUPERF_MAX_STATES) ||
        (Cl->CeilingIndex >= Cl->StateCount) || (Cl->Reserved != 0))
    {
      return FALSE;
    }
    for (State = 0; State < OPENBOOT_CPUPERF_MAX_STATES; ++State) {
      if (State >= Cl->StateCount) {
        if (Cl->StateKhz[State] != 0) {
          return FALSE;
        }
      } else if ((Cl->StateKhz[State] == 0) || ((State > 0) && (Cl->StateKhz[State] <= Cl->StateKhz[State - 1]))) {
        return FALSE;
      }
    }
  }
  return TRUE;
}
#endif

STATIC
BOOLEAN
OpenBootHandoffExtensionsValid (
  IN CONST OPENBOOT_UEFI_HANDOFF  *Handoff
  )
{
  CONST OPENBOOT_EXTENSION_HEADER  *Extension;
  UINTN                           Offset;
  UINT32                          Expected;

  Offset = sizeof (*Handoff);
  while (Offset < Handoff->TotalSize) {
    if (Handoff->TotalSize - Offset < sizeof (*Extension)) {
      return FALSE;
    }
    Extension = (CONST OPENBOOT_EXTENSION_HEADER *)((CONST UINT8 *)Handoff + Offset);
    if ((Extension->Size < sizeof (*Extension)) || ((Extension->Size & 7) != 0) ||
        (Extension->Size > Handoff->TotalSize - Offset) || (Extension->Reserved != 0))
    {
      return FALSE;
    }

    if (OpenBootExtensionIsSkipped (Extension)) {
      Offset += Extension->Size;
      continue;
    }

    switch (Extension->Type) {
      case OPENBOOT_EXT_XHCI:
        Expected = sizeof (OPENBOOT_XHCI_EXTENSION);
        break;
      case OPENBOOT_EXT_NVME:
        Expected = sizeof (OPENBOOT_NVME_EXTENSION);
        break;
      case OPENBOOT_EXT_RTC:
        Expected = sizeof (OPENBOOT_RTC_EXTENSION);
        break;
      case OPENBOOT_EXT_NVSTORE:
        Expected = sizeof (OPENBOOT_NVSTORE_EXTENSION);
        break;
      case OPENBOOT_EXT_SMP:
        Expected = sizeof (OPENBOOT_SMP_EXTENSION);
        break;
      case OPENBOOT_EXT_AIC:
        Expected = sizeof (OPENBOOT_AIC_EXTENSION);
        break;
      case OPENBOOT_EXT_SERIAL:
        Expected = sizeof (OPENBOOT_SERIAL_EXTENSION);
        break;
      case OPENBOOT_EXT_RUNTIME:
        Expected = 0;
        break;
      case OPENBOOT_EXT_ANS_START:
        Expected = sizeof (OPENBOOT_ANS_START_EXTENSION);
        break;
      case OPENBOOT_EXT_DEBUG:
        Expected = sizeof (OPENBOOT_DEBUG_EXTENSION);
        break;
      case OPENBOOT_EXT_EL2:
        Expected = sizeof (OPENBOOT_EL2_EXTENSION);
        break;
      case OPENBOOT_EXT_DISPLAY:
        Expected = sizeof (OPENBOOT_DISPLAY_EXTENSION);
        break;
      case OPENBOOT_EXT_VXHCI:
        Expected = sizeof (OPENBOOT_VXHCI_EXTENSION);
        break;
      case OPENBOOT_EXT_VANS:
        Expected = sizeof (OPENBOOT_VANS_EXTENSION);
        break;
      case OPENBOOT_EXT_USBPT:
        Expected = sizeof (OPENBOOT_USBPT_EXTENSION);
        break;
      case OPENBOOT_EXT_BOOTPOLICY:
        Expected = sizeof (OPENBOOT_BOOTPOLICY_EXTENSION);
        break;
      case OPENBOOT_EXT_CPUSPEED:
        Expected = 0;      // the size was checked by OpenBootExtensionIsSkipped
        break;
      case OPENBOOT_EXT_CPUPERF:
        Expected = sizeof (OPENBOOT_CPUPERF_EXTENSION);
        break;
      case OPENBOOT_EXT_WLAN:      // its consumer (OpenBootAcpiDxe, WlanPt.c) checks the version and the windows
        Expected = sizeof (OPENBOOT_WLAN_EXTENSION);
        break;
      case OPENBOOT_EXT_SECBOOT:
        Expected = sizeof (OPENBOOT_SECBOOT_EXTENSION);
        break;
      case OPENBOOT_EXT_AGX:
        Expected = sizeof (OPENBOOT_AGX_EXTENSION);
        break;
      case OPENBOOT_EXT_AGX_GUEST:
        Expected = sizeof (OPENBOOT_AGX_GUEST_EXTENSION);
        break;
      case OPENBOOT_EXT_SMCTELEM:  // its consumer (OpenBootAcpiDxe, SmcTelemSsdt.c) checks the version, the window and the overlap with the system memory
        Expected = sizeof (OPENBOOT_SMCTELEM_EXTENSION);
        break;
      case OPENBOOT_EXT_THUNDERBOLT:  // its consumer (OpenBootTbAcpiDxe, TbAcpiPatch.c) checks the version, the port count and every port's block
        Expected = sizeof (OPENBOOT_TB_EXTENSION);
        break;
      default:
        return FALSE;
    }
    if ((Expected != 0) && (Extension->Size != Expected)) {
      return FALSE;
    }

#ifndef OPENBOOT_HANDOFF_SEC_LITE
    if (Extension->Type == OPENBOOT_EXT_XHCI) {
      CONST OPENBOOT_XHCI_EXTENSION  *Xhci = (CONST VOID *)Extension;
      if ((Xhci->ControllerBase == 0) || (Xhci->ControllerSize == 0) ||
          (Xhci->DartBase == 0) || (Xhci->DartVmBase == 0) ||
          ((Xhci->DartVmBase & (SIZE_16KB - 1)) != 0) || (Xhci->DartSid >= 256) ||
          ((Xhci->Flags & ~OPENBOOT_XHCI_EL2_DART) != 0))
      {
        return FALSE;
      }
    }
#endif

#ifndef OPENBOOT_HANDOFF_SEC_LITE
    if (Extension->Type == OPENBOOT_EXT_NVME) {
      CONST OPENBOOT_NVME_EXTENSION  *Nvme = (CONST VOID *)Extension;
      if ((Nvme->NvmeBase == 0) || (Nvme->NvmeSize == 0) ||
          (Nvme->SartBase == 0) || (Nvme->SartSize == 0) ||
          (Nvme->AscBase == 0) || (Nvme->AscSize == 0) ||
          (Nvme->SartVersion != 4) ||
          (Nvme->SartEntries == 0) || (Nvme->SartEntries > 24) ||
          (Nvme->QueueEntries < 2) || (Nvme->QueueEntries > 64) ||
          ((Nvme->QueueEntries & (Nvme->QueueEntries - 1)) != 0) ||
          (Nvme->FirmwarePairCount > 3) || (Nvme->Reserved != 0))
      {
        return FALSE;
      }
#ifndef OPENBOOT_HANDOFF_SEC_LITE
      // Flags: only the defined bits; CCA and an INTID belong to a NATIVE launch (the guest-owned ANS, EL2 under HVC, no vANS next to it).
      if ((Nvme->Flags & ~OPENBOOT_NVME_F_KNOWN) != 0) {
        return FALSE;
      }
      if ((Nvme->Flags & OPENBOOT_NVME_F_NATIVE) == 0) {
        if ((Nvme->Flags & (OPENBOOT_NVME_F_CCA | 0xFFFF0000U)) != 0) {
          return FALSE;
        }
      } else {
        UINT32  NativeIntid = Nvme->Flags >> OPENBOOT_NVME_F_INTID_SHIFT;
        if (((NativeIntid != 0) && ((NativeIntid < 32) || (NativeIntid > 1019))) ||
            (Handoff->PsciConduit != OPENBOOT_PSCI_CONDUIT_HVC) ||
            (OpenBootHandoffFindExtension (Handoff, OPENBOOT_EXT_VANS) != NULL) ||
            ((OPENBOOT_NVME_NATIVE_INFO_BASE < Handoff->SystemMemoryBase + Handoff->SystemMemorySize) &&
             (Handoff->SystemMemoryBase < OPENBOOT_NVME_NATIVE_INFO_BASE + OPENBOOT_NVME_NATIVE_INFO_SIZE)))
        {
          return FALSE;
        }
      }
#endif
      for (UINTN Pair = 0; Pair < Nvme->FirmwarePairCount; ++Pair) {
        if ((Nvme->FirmwarePairs[Pair].Address == 0) ||
            (Nvme->FirmwarePairs[Pair].Size == 0) ||
            ((Nvme->FirmwarePairs[Pair].Size & 15) != 0))
        {
          return FALSE;
        }
      }
    }
#endif

#ifndef OPENBOOT_HANDOFF_SEC_LITE
    if (Extension->Type == OPENBOOT_EXT_RTC) {
      CONST OPENBOOT_RTC_EXTENSION  *Rtc = (CONST VOID *)Extension;
      if ((Rtc->CounterFrequency == 0) || (Rtc->Reserved0 != 0) ||
          ((Rtc->Flags & ~OPENBOOT_RTC_EPOCH_VALID) != 0) ||
          (((Rtc->Flags & OPENBOOT_RTC_EPOCH_VALID) != 0) && (Rtc->EpochSeconds == 0)) ||
          (((Rtc->Flags & OPENBOOT_RTC_EPOCH_VALID) == 0) && (Rtc->EpochSeconds != 0)))
      {
        return FALSE;
      }
    }
#endif

#ifndef OPENBOOT_HANDOFF_SEC_LITE
    if (Extension->Type == OPENBOOT_EXT_DEBUG) {
      CONST OPENBOOT_DEBUG_EXTENSION  *Debug = (CONST VOID *)Extension;
      if ((Debug->ControllerBase == 0) || (Debug->DartBase == 0) || (Debug->Flags != 0) ||
          (Debug->RangeCount == 0) || (Debug->RangeCount > OPENBOOT_DEBUG_MAX_RANGES))
      {
        return FALSE;
      }
      for (UINTN Range = 0; Range < Debug->RangeCount; ++Range) {
        UINT64  Base = Debug->Ranges[Range].Base;
        UINT64  Size = Debug->Ranges[Range].Size;
        if ((Size == 0) || (Base > MAX_UINT64 - Size) ||
            ((Base < Handoff->SystemMemoryBase + Handoff->SystemMemorySize) &&
             (Handoff->SystemMemoryBase < Base + Size)))
        {
          return FALSE;
        }
      }
    }
#endif

    if (Extension->Type == OPENBOOT_EXT_EL2) {
      CONST OPENBOOT_EL2_EXTENSION  *El2 = (CONST VOID *)Extension;
      if ((El2->Version != OPENBOOT_EL2_VERSION) || (El2->Reserved != 0) ||
          ((El2->Flags & ~(OPENBOOT_EL2_PMU_TRAP | OPENBOOT_EL2_GUEST_CNTP_FIQ |
                           OPENBOOT_EL2_PC_SAMPLER)) != 0) ||
          (Handoff->PsciConduit != OPENBOOT_PSCI_CONDUIT_HVC))
      {
        return FALSE;
      }
    }

#ifndef OPENBOOT_HANDOFF_SEC_LITE
    if (Extension->Type == OPENBOOT_EXT_VXHCI) {
      CONST OPENBOOT_VXHCI_EXTENSION  *Vx = (CONST VOID *)Extension;
      if ((Vx->Version != OPENBOOT_VXHCI_VERSION) || (Vx->Size != 0x10000) ||
          (Vx->Base == 0) || ((Vx->Base & 0xFFFF) != 0) ||
          (Vx->Base > MAX_UINT64 - Vx->Size) ||
          ((Vx->Base < Handoff->SystemMemoryBase + Handoff->SystemMemorySize) &&
           (Handoff->SystemMemoryBase < Vx->Base + Vx->Size)) ||
          (Vx->Intid < 32) || (Vx->Intid > 1019) ||
          (Handoff->PsciConduit != OPENBOOT_PSCI_CONDUIT_HVC))
      {
        return FALSE;
      }
    }
#endif

#ifndef OPENBOOT_HANDOFF_SEC_LITE
    if (Extension->Type == OPENBOOT_EXT_VANS) {
      CONST OPENBOOT_VANS_EXTENSION  *Vans = (CONST VOID *)Extension;
      if ((Vans->Size != OPENBOOT_VANS_SIZE) || (Vans->Base == 0) || ((Vans->Base & (SIZE_4KB - 1)) != 0) ||
          (Vans->Base > MAX_UINT64 - Vans->Size) ||
          ((Vans->Base < Handoff->SystemMemoryBase + Handoff->SystemMemorySize) &&
           (Handoff->SystemMemoryBase < Vans->Base + Vans->Size)) ||
          (Vans->Intid < 32) || (Vans->Intid > 1019) || (Vans->Cca > 1) || (Vans->Reserved != 0) ||
          (Handoff->PsciConduit != OPENBOOT_PSCI_CONDUIT_HVC))
      {
        return FALSE;
      }
    }
#endif

#ifndef OPENBOOT_HANDOFF_SEC_LITE
    if (Extension->Type == OPENBOOT_EXT_USBPT) {
      CONST OPENBOOT_USBPT_EXTENSION   *Pt = (CONST VOID *)Extension;
      CONST OPENBOOT_EXTENSION_HEADER  *Next;
      BOOLEAN                          HasXhci = FALSE;

      for (Next = NULL; (Next = OpenBootHandoffFindNextExtension (Handoff, OPENBOOT_EXT_XHCI, Next)) != NULL;) {
        CONST OPENBOOT_XHCI_EXTENSION  *Xhci = (CONST VOID *)Next;
        if ((Xhci->ControllerBase == Pt->Base) && (Xhci->ControllerSize == Pt->Size)) {
          HasXhci = TRUE;
        }
      }
      // Kind 1 is the MTP pair (HandoffMtpRecordValid). A Kind from 2 up is for another controller: consumers filter on Kind and
      // nothing else is checked.
#ifndef OPENBOOT_SEC_NO_MTP_RULES
      if ((Pt->Kind == OPENBOOT_USBPT_KIND_MTP) && !HandoffMtpRecordValid (Handoff, Pt)) {
        return FALSE;
      }
#endif
      if ((Pt->Kind == OPENBOOT_USBPT_KIND_XHCI) &&
          ((Pt->Version != OPENBOOT_USBPT_VERSION) || (Pt->Port > 7) ||
           (Pt->Base == 0) || (Pt->Size == 0) || (Pt->Base > MAX_UINT64 - Pt->Size) ||
           (Pt->Intid < 32) || (Pt->Intid > 1019) || (Pt->Cca > 1) || (Pt->Hid > 1) ||
           ((Pt->Flags & ~OPENBOOT_USBPT_F_UNINIT) != 0) || (Pt->Reserved != 0) || !HasXhci ||
           (Handoff->PsciConduit != OPENBOOT_PSCI_CONDUIT_HVC)))
      {
        return FALSE;
      }
    }
#endif

#ifndef OPENBOOT_HANDOFF_SEC_LITE
    if (Extension->Type == OPENBOOT_EXT_BOOTPOLICY) {
      CONST OPENBOOT_BOOTPOLICY_EXTENSION  *Policy = (CONST VOID *)Extension;
      CONST UINT8                          *Guid   = (CONST UINT8 *)&Policy->EspGuid;
      BOOLEAN                              NoGuid  = TRUE;
      UINTN                                Byte;

      for (Byte = 0; Byte < sizeof (EFI_GUID); ++Byte) {
        if (Guid[Byte] != 0) {
          NoGuid = FALSE;
        }
      }
      if ((Policy->Version != OPENBOOT_BOOTPOLICY_VERSION) || (Policy->Target > OPENBOOT_BOOT_TARGET_MENU) ||
          ((Policy->Flags & ~OPENBOOT_BOOTPOLICY_F_LOADER) != 0) || (Policy->Reserved != 0) ||
          ((Policy->Target == OPENBOOT_BOOT_TARGET_INTERNAL) && NoGuid) ||
          (OpenBootHandoffFindNextExtension (Handoff, OPENBOOT_EXT_BOOTPOLICY, &Policy->Header) != NULL))
      {
        return FALSE;
      }
    }
#endif

#ifndef OPENBOOT_HANDOFF_SEC_LITE
    if (Extension->Type == OPENBOOT_EXT_CPUSPEED) {
      CONST OPENBOOT_CPUSPEED_EXTENSION  *Speed = (CONST VOID *)Extension;
      UINT32                             Total  = 0;
      UINTN                              Index;
      BOOLEAN                            Nul    = FALSE;

      if ((Speed->Flags != 0) ||
          (Speed->ClusterCount == 0) || (Speed->ClusterCount > OPENBOOT_CPUSPEED_MAX_CLUSTERS) ||
          (Speed->CpuCount == 0) || (Speed->CpuCount > sizeof (Speed->CpuCluster)))
      {
        return FALSE;
      }
      for (Index = 0; Index < sizeof (Speed->Reserved8); ++Index) {
        if (Speed->Reserved8[Index] != 0) {
          return FALSE;
        }
      }
      for (Index = 0; Index < sizeof (Speed->Name); ++Index) {
        if (Speed->Name[Index] == 0) {
          Nul = TRUE;
        } else if (Nul || (Speed->Name[Index] < 0x20) || (Speed->Name[Index] > 0x7E)) {
          return FALSE;       // printable ASCII, then NULs only
        }
      }
      if (!Nul) {
        return FALSE;
      }
      for (Index = 0; Index < Speed->CpuCount; ++Index) {
        if (Speed->CpuCluster[Index] >= Speed->ClusterCount) {
          return FALSE;
        }
      }
      for (Index = 0; Index < Speed->ClusterCount; ++Index) {
        CONST OPENBOOT_CPUSPEED_CLUSTER  *Cl = &Speed->Clusters[Index];
        UINT32                           Seen = 0;
        UINTN                            Cpu;

        for (Cpu = 0; Cpu < Speed->CpuCount; ++Cpu) {
          if (Speed->CpuCluster[Cpu] == Index) {
            Seen++;
          }
        }
        Total += Cl->CpuCount;
        if ((Cl->CpuCount != Seen) || (Cl->CpuCount == 0) ||
            (((Cl->Flags & ~(OPENBOOT_CPUSPEED_CL_P | OPENBOOT_CPUSPEED_CL_BOOT | OPENBOOT_CPUSPEED_CL_TABLE)) | Cl->Reserved) != 0) ||
            (Cl->MaxMhz > OPENBOOT_CPUSPEED_MAX_MHZ) ||
            (((Cl->Flags & OPENBOOT_CPUSPEED_CL_TABLE) == 0) != (Cl->MaxMhz == 0)))
        {
          return FALSE;
        }
        if ((Cl->Flags & OPENBOOT_CPUSPEED_CL_BOOT) != 0) {
          // A known boot speed has a table (MaxMhz is its top, no lower than the boot speed) and an index below the table size.
          if (((Cl->Flags & OPENBOOT_CPUSPEED_CL_TABLE) == 0) || (Cl->BootMhz == 0) ||
              (Cl->MaxMhz < Cl->BootMhz) ||
              (Cl->PstateIndex == OPENBOOT_CPUSPEED_NO_INDEX) || (Cl->PstateIndex >= 30))
          {
            return FALSE;
          }
        } else if ((Cl->BootMhz != 0) || (Cl->PstateIndex != OPENBOOT_CPUSPEED_NO_INDEX)) {
          return FALSE;       // unknown is 0 / no index, never a guess
        }
      }
      if (Total != Speed->CpuCount) {
        return FALSE;
      }
    }
#endif

#ifndef OPENBOOT_HANDOFF_SEC_LITE
    if (Extension->Type == OPENBOOT_EXT_CPUPERF) {
      if (!HandoffCpuPerfValid ((CONST VOID *)Extension)) {
        return FALSE;
      }
    }
#endif

#ifndef OPENBOOT_HANDOFF_SEC_LITE
    if (Extension->Type == OPENBOOT_EXT_DISPLAY) {
      CONST OPENBOOT_DISPLAY_EXTENSION  *Display = (CONST VOID *)Extension;
      UINT32                            Sum      = 0;
      UINTN                             Byte;

      for (Byte = 0; Byte < sizeof (Display->Edid); ++Byte) {
        Sum += Display->Edid[Byte];
      }
      if ((Display->Version != OPENBOOT_DISPLAY_VERSION) ||
          ((Display->Flags & ~OPENBOOT_DISPLAY_PPI_FROM_ADT) != 0) ||
          ((Handoff->Flags & OPENBOOT_HANDOFF_HAS_FRAME_BUFFER) == 0) ||
          (Display->MilliPpi == 0) ||
          (Display->Edid[0] != 0x00) || (Display->Edid[1] != 0xFF) || (Display->Edid[2] != 0xFF) ||
          (Display->Edid[3] != 0xFF) || (Display->Edid[4] != 0xFF) || (Display->Edid[5] != 0xFF) ||
          (Display->Edid[6] != 0xFF) || (Display->Edid[7] != 0x00) ||
          ((Sum & 0xFF) != 0))
      {
        return FALSE;
      }
    } else if (Extension->Type == OPENBOOT_EXT_SECBOOT) {
      // SEC checks the framing (above) and leaves the content to the DXE, like the records only the
      // DXE consumes: an unknown Request the SEC cannot read must still boot; the DXE provisioning
      // and UserPhysicalPresent re-validate the record before acting on it.
#ifndef OPENBOOT_HANDOFF_SEC_LITE
      CONST OPENBOOT_SECBOOT_EXTENSION  *SecBoot = (CONST VOID *)Extension;

      if ((SecBoot->Version != OPENBOOT_SECBOOT_VERSION) ||
          (SecBoot->Request > OPENBOOT_SECBOOT_REQ_ON) ||
          (SecBoot->Reserved != 0) || (SecBoot->Reserved2 != 0))
      {
        return FALSE;
      }
#endif
    } else if (Extension->Type == OPENBOOT_EXT_ANS_START) {
      CONST OPENBOOT_ANS_START_EXTENSION  *Ans = (CONST VOID *)Extension;
      if ((Ans->RvbarBase == 0) || (Ans->RvbarSize == 0) ||
          (Ans->RvbarOffset == 0) ||
          ((UINT64)Ans->RvbarOffset + 8 > Ans->RvbarSize) ||
          (Ans->NvmeEndpoint == OPENBOOT_ANS_ENDPOINT_UNKNOWN) ||
          (Ans->FirmwareEntry == 0) || (Ans->Reserved != 0))
      {
        return FALSE;
      }
    }
#endif

#ifndef OPENBOOT_HANDOFF_SEC_LITE
    if (Extension->Type == OPENBOOT_EXT_NVSTORE) {
      CONST OPENBOOT_NVSTORE_EXTENSION  *Nv = (CONST VOID *)Extension;
      if ((Nv->ControllerPBase == 0) || (Nv->ControllerCBase == 0) ||
          ((Nv->Flags & ~(OPENBOOT_NVSTORE_WRITE_ENABLE |
                          OPENBOOT_NVSTORE_CLOCK_CONFIGURED)) != 0) ||
          (Nv->ClockReserved != 0) ||
          (((Nv->Flags & OPENBOOT_NVSTORE_CLOCK_CONFIGURED) != 0) &&
           !OpenBootNvStoreClocksValid (Nv->NclkHz, Nv->SpiClockPeriodNs,
                                        Nv->SpiClockHz)) ||
          (((Nv->Flags & OPENBOOT_NVSTORE_CLOCK_CONFIGURED) == 0) &&
           ((Nv->NclkHz != 0) || (Nv->SpiClockPeriodNs != 0) ||
            (Nv->SpiClockHz != 0))) ||
          (Nv->JedecId != 0xC88317) || (Nv->PageSize != 256) ||
          (Nv->SectorCount != 2048) || (Nv->EraseSize != SIZE_4KB) ||
          (Nv->BlockEraseSize != SIZE_64KB) ||
          !HandoffRangeValid (Nv->VariableBase, Nv->VariableSize, Nv->EraseSize) ||
          !HandoffRangeValid (Nv->FtwWorkingBase, Nv->FtwWorkingSize, Nv->EraseSize) ||
          !HandoffRangeValid (Nv->FtwSpareBase, Nv->FtwSpareSize, Nv->EraseSize) ||
          (Nv->VariableSize < 2 * Nv->EraseSize) ||
          (Nv->VariableBase + Nv->VariableSize != Nv->FtwWorkingBase) ||
          (Nv->FtwWorkingBase + Nv->FtwWorkingSize != Nv->FtwSpareBase) ||
          (Nv->FtwSpareBase + Nv->FtwSpareSize > (UINT64)Nv->SectorCount * Nv->EraseSize))
      {
        return FALSE;
      }
    }
#endif

#ifndef OPENBOOT_HANDOFF_SEC_LITE
    if (Extension->Type == OPENBOOT_EXT_SMP) {
      CONST OPENBOOT_SMP_EXTENSION  *Smp = (CONST VOID *)Extension;
      if ((Smp->CpuCount == 0) || (Smp->CpuCount > 18) || (Smp->BootCpuIndex >= Smp->CpuCount)) {
        return FALSE;
      }
      for (UINTN Cpu = 0; Cpu < Smp->CpuCount; ++Cpu) {
        if ((Smp->Cpus[Cpu].ImplReg == 0) ||
            ((Cpu != Smp->BootCpuIndex) &&
             ((Smp->Cpus[Cpu].ReleaseAddress == 0) ||
              ((Smp->Cpus[Cpu].ReleaseAddress & 7) != 0))))
        {
          return FALSE;
        }
        for (UINTN Other = Cpu + 1; Other < Smp->CpuCount; ++Other) {
          if (Smp->Cpus[Cpu].Mpidr == Smp->Cpus[Other].Mpidr) return FALSE;
        }
      }
    }
#endif

#ifndef OPENBOOT_HANDOFF_SEC_LITE
    if (Extension->Type == OPENBOOT_EXT_AIC) {
      CONST OPENBOOT_AIC_EXTENSION  *Aic = (CONST VOID *)Extension;
      // Self-consistency, not the M5 Pro literals (3 clusters, 18 vectors, rev 0xB, the 69+32c+3k vectors): the producer takes
      // all of these from the ADT, so the checks are the shape any SoC's values must have. The cluster/CPU cross-check against
      // the SMP record is below.
      if ((Aic->Revision == 0) || (Aic->ClusterCount == 0) || (Aic->ClusterCount > 4) ||
          (Aic->DieOffsetStride == 0) || (Aic->SocOffsetStride == 0) ||
          (Aic->VectorCount == 0) || (Aic->VectorCount > ARRAY_SIZE (Aic->Vectors)) || (Aic->Reserved != 0) ||
          (Aic->IrqCount == 0) || (Aic->IrqCount != (Aic->Cap0 & 0xFFFF)) ||
          ((Aic->MaxNumIrq & 0xFFFF) == 0) || (Aic->Reserved1 != 0) ||
          ((Aic->TimerFlags & ~(OPENBOOT_AIC_TIMER_VALID | OPENBOOT_AIC_TIMER_EDGE)) != 0) ||
          (((Aic->TimerFlags & OPENBOOT_AIC_TIMER_VALID) != 0) && (Aic->TimerVector == 0)) ||
          (((Aic->TimerFlags & OPENBOOT_AIC_TIMER_VALID) == 0) && (Aic->TimerVector != 0)))
      {
        return FALSE;
      }
      // One distinct, strictly increasing nonzero interrupt per CPU (the ADT lists cpu0..cpuN in order).
      for (UINTN Cpu = 0; Cpu < Aic->VectorCount; ++Cpu) {
        if ((Aic->Vectors[Cpu] == 0) || ((Cpu != 0) && (Aic->Vectors[Cpu] <= Aic->Vectors[Cpu - 1]))) return FALSE;
      }
    }
#endif

#ifndef OPENBOOT_HANDOFF_SEC_LITE
    if (Extension->Type == OPENBOOT_EXT_SERIAL) {
      CONST OPENBOOT_SERIAL_EXTENSION  *Serial = (CONST VOID *)Extension;
      if ((Serial->UartBase == 0) ||
          ((Serial->Flags != OPENBOOT_SERIAL_SAMSUNG) &&
           (Serial->Flags != OPENBOOT_SERIAL_DOCKCHANNEL) &&
           (Serial->Flags != OPENBOOT_SERIAL_VUART_PL011) &&
           (Serial->Flags != OPENBOOT_SERIAL_VUART_SBSA)))
      {
        return FALSE;
      }
    }
#endif

#ifndef OPENBOOT_HANDOFF_SEC_LITE
    if (Extension->Type == OPENBOOT_EXT_RUNTIME) {
      CONST OPENBOOT_RUNTIME_EXTENSION  *Runtime = (CONST VOID *)Extension;
      UINTN  Bytes = sizeof (*Runtime) + Runtime->DescriptorCount * sizeof (OPENBOOT_RUNTIME_DESCRIPTOR);
      if ((Runtime->DescriptorCount == 0) || (Runtime->Reserved != 0) ||
          (Bytes != Extension->Size))
      {
        return FALSE;
      }
      for (UINTN Index = 0; Index < Runtime->DescriptorCount; ++Index) {
        CONST OPENBOOT_RUNTIME_DESCRIPTOR  *Descriptor =
          (CONST VOID *)((CONST UINT8 *)(Runtime + 1) + Index * sizeof (*Descriptor));
        UINT64  Length;
        if ((Descriptor->Type != EfiRuntimeServicesCode) &&
            (Descriptor->Type != EfiRuntimeServicesData) &&
            (Descriptor->Type != EfiMemoryMappedIO) &&
            (Descriptor->Type != EfiReservedMemoryType) &&
            (Descriptor->Type != EfiACPIMemoryNVS) &&
            (Descriptor->Type != EfiACPIReclaimMemory))
        {
          return FALSE;
        }
        if ((Descriptor->Reserved != 0) || (Descriptor->NumberOfPages == 0) ||
            (Descriptor->NumberOfPages > MAX_UINT64 / SIZE_4KB) ||
            ((Descriptor->PhysicalStart & (SIZE_4KB - 1)) != 0) ||
            ((Descriptor->VirtualStart & (SIZE_4KB - 1)) != 0) ||
            (Descriptor->VirtualStart == 0) ||
            ((Descriptor->Attribute & EFI_MEMORY_RUNTIME) == 0))
        {
          return FALSE;
        }
        Length = Descriptor->NumberOfPages * SIZE_4KB;
        if ((Descriptor->PhysicalStart > MAX_UINT64 - Length) ||
            (Descriptor->VirtualStart > MAX_UINT64 - Length))
        {
          return FALSE;
        }
        for (UINTN Other = Index + 1; Other < Runtime->DescriptorCount; ++Other) {
          CONST OPENBOOT_RUNTIME_DESCRIPTOR  *Next =
            (CONST VOID *)((CONST UINT8 *)(Runtime + 1) + Other * sizeof (*Next));
          UINT64  NextLength;
          if ((Next->NumberOfPages > MAX_UINT64 / SIZE_4KB) ||
              (Next->PhysicalStart > MAX_UINT64 - Next->NumberOfPages * SIZE_4KB) ||
              (Next->VirtualStart > MAX_UINT64 - Next->NumberOfPages * SIZE_4KB))
          {
            return FALSE;
          }
          NextLength = Next->NumberOfPages * SIZE_4KB;
          if (((Descriptor->PhysicalStart < Next->PhysicalStart + NextLength) &&
               (Next->PhysicalStart < Descriptor->PhysicalStart + Length)) ||
              ((Descriptor->VirtualStart < Next->VirtualStart + NextLength) &&
               (Next->VirtualStart < Descriptor->VirtualStart + Length)))
          {
            return FALSE;
          }
        }
      }
    }
#endif


    Offset += Extension->Size;
  }
  return Offset == Handoff->TotalSize;
}

//
// Rules that span records: the debug controller, its DART and its CPU are
// stage-1's alone, and no two controllers share a base or a DART.
//
#ifndef OPENBOOT_HANDOFF_SEC_LITE
STATIC
BOOLEAN
OpenBootHandoffDebugRecordsValid (
  IN CONST OPENBOOT_UEFI_HANDOFF  *Handoff
  )
{
  CONST OPENBOOT_DEBUG_EXTENSION   *Debug;
  CONST OPENBOOT_SMP_EXTENSION     *Smp;
  CONST OPENBOOT_EXTENSION_HEADER  *Header;
  CONST OPENBOOT_EXTENSION_HEADER  *Next;
  CONST OPENBOOT_XHCI_EXTENSION    *Xhci;
  CONST OPENBOOT_XHCI_EXTENSION    *Other;

  Debug = (CONST VOID *)OpenBootHandoffFindExtension (Handoff, OPENBOOT_EXT_DEBUG);
  if ((Debug != NULL) &&
      (OpenBootHandoffFindNextExtension (Handoff, OPENBOOT_EXT_DEBUG, &Debug->Header) != NULL))
  {
    return FALSE;
  }

  for (Header = NULL;
       (Header = OpenBootHandoffFindNextExtension (Handoff, OPENBOOT_EXT_XHCI, Header)) != NULL;)
  {
    Xhci = (CONST VOID *)Header;
    if ((Debug != NULL) &&
        ((Xhci->ControllerBase == Debug->ControllerBase) || (Xhci->DartBase == Debug->DartBase)))
    {
      return FALSE;
    }
    for (Next = Header;
         (Next = OpenBootHandoffFindNextExtension (Handoff, OPENBOOT_EXT_XHCI, Next)) != NULL;)
    {
      Other = (CONST VOID *)Next;
      if ((Xhci->ControllerBase == Other->ControllerBase) || (Xhci->DartBase == Other->DartBase)) {
        return FALSE;
      }
    }
  }

  Smp = (CONST VOID *)OpenBootHandoffFindExtension (Handoff, OPENBOOT_EXT_SMP);
#ifndef OPENBOOT_HANDOFF_SEC_LITE
  {
    // The AIC record against the SMP record: an interrupt vector for every guest CPU, and no CPU in a cluster the AIC does not have
    // (Aff1 of the MPIDR is the cluster). The guest may list fewer CPUs than the SoC has (the debug core is held back).
    CONST OPENBOOT_AIC_EXTENSION  *AicRec = (CONST VOID *)OpenBootHandoffFindExtension (Handoff, OPENBOOT_EXT_AIC);

    if ((AicRec != NULL) && (Smp != NULL) &&
        (AicRec->VectorCount <= ARRAY_SIZE (AicRec->Vectors)) && (Smp->CpuCount <= ARRAY_SIZE (Smp->Cpus)))
    {
      if (AicRec->VectorCount < Smp->CpuCount) {
        return FALSE;
      }
      for (UINTN Cpu = 0; Cpu < Smp->CpuCount; ++Cpu) {
        if (((Smp->Cpus[Cpu].Mpidr >> 8) & 0xFF) >= AicRec->ClusterCount) {
          return FALSE;
        }
      }
    }
  }
  {
    // Records the validator skips (unknown Version) do not count here: one readable record, and its cluster map describes exactly
    // the guest's vCPUs.
    CONST OPENBOOT_EXTENSION_HEADER  *Header = OpenBootHandoffFindExtension (Handoff, OPENBOOT_EXT_CPUSPEED);
    UINTN                            Known   = 0;

    for ( ; Header != NULL; Header = OpenBootHandoffFindNextExtension (Handoff, OPENBOOT_EXT_CPUSPEED, Header)) {
      if (!OpenBootExtensionIsSkipped (Header) &&
          ((Smp == NULL) || (((CONST OPENBOOT_CPUSPEED_EXTENSION *)Header)->CpuCount != Smp->CpuCount) || (++Known > 1)))
      {
        return FALSE;
      }
    }
  }
  {
    CONST OPENBOOT_CPUPERF_EXTENSION  *Perf = (CONST VOID *)OpenBootHandoffFindExtension (Handoff, OPENBOOT_EXT_CPUPERF);

    // At most one CPUPERF record: a second one would escape the SMP CpuCount check below.
    if ((Perf != NULL) &&
        (OpenBootHandoffFindNextExtension (Handoff, OPENBOOT_EXT_CPUPERF, &Perf->Header) != NULL))
    {
      return FALSE;
    }

    // A CPUPERF record maps guest CPUs, so it needs the SMP record it was built against.
    if ((Perf != NULL) &&
        ((Smp == NULL) || (Perf->CpuCount != Smp->CpuCount)))
    {
      return FALSE;
    }
  }
#endif
  //
  // CpuMpidr 0 means no debug core this boot (the guest has every core): nothing to compare.
  //
  if ((Debug != NULL) && (Smp != NULL) && (Debug->CpuMpidr != 0)) {
    for (UINTN Cpu = 0; Cpu < Smp->CpuCount; ++Cpu) {
      if (Smp->Cpus[Cpu].Mpidr == Debug->CpuMpidr) {
        return FALSE;
      }
    }
  }

  return TRUE;
}
#endif

EFI_STATUS
EFIAPI
OpenBootHandoffValidate (
  IN CONST OPENBOOT_UEFI_HANDOFF  *Handoff
  )
{
  UINT64  RequiredFrameBuffer;

  if ((Handoff == NULL) ||
      (Handoff->Signature != OPENBOOT_UEFI_HANDOFF_SIGNATURE) ||
      (Handoff->Version != OPENBOOT_UEFI_HANDOFF_VERSION) ||
      (Handoff->HeaderSize != sizeof (*Handoff)) ||
      (Handoff->TotalSize < sizeof (*Handoff)) ||
      (Handoff->TotalSize > OPENBOOT_HANDOFF_MAX_TOTAL_SIZE) ||
      ((Handoff->TotalSize & 7) != 0) ||
      (Handoff->Reserved != 0) ||
      ((Handoff->Flags & ~(OPENBOOT_HANDOFF_HAS_FRAME_BUFFER |
                           OPENBOOT_HANDOFF_HAS_AIC |
                           OPENBOOT_HANDOFF_HAS_STORAGE |
                           OPENBOOT_HANDOFF_HAS_ADT |
                           OPENBOOT_HANDOFF_HAS_RESET |
                           OPENBOOT_HANDOFF_HAS_PSCI)) != 0) ||
      (Handoff->PsciConduit > OPENBOOT_PSCI_CONDUIT_HVC) ||
      (((Handoff->Flags & OPENBOOT_HANDOFF_HAS_PSCI) != 0) !=
       (Handoff->PsciConduit != OPENBOOT_PSCI_CONDUIT_NONE)) ||
      ((Handoff->PsciConduit == OPENBOOT_PSCI_CONDUIT_NONE) &&
       (Handoff->PsciVersion != 0)) ||
      ((Handoff->PsciConduit == OPENBOOT_PSCI_CONDUIT_HVC) &&
       (Handoff->PsciVersion != 0x00010001U)))
  {
    return EFI_INVALID_PARAMETER;
  }

  {
    UINT32  Crc;

    Crc = HandoffCrc32Update (MAX_UINT32, (CONST UINT8 *)Handoff,
                              OFFSET_OF (OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    if (Handoff->TotalSize > sizeof (*Handoff)) {
      Crc = HandoffCrc32Update (Crc, (CONST UINT8 *)(Handoff + 1),
                                Handoff->TotalSize - sizeof (*Handoff));
    }
    if (Crc != Handoff->HandoffCrc32) {
      return EFI_CRC_ERROR;
    }
  }

  if (!OpenBootHandoffExtensionsValid (Handoff)
#ifndef OPENBOOT_HANDOFF_SEC_LITE
      || !OpenBootHandoffDebugRecordsValid (Handoff)
#endif
      )
  {
    return EFI_INVALID_PARAMETER;
  }

  if (!HandoffRangeValid (Handoff->FirmwareBase, Handoff->FirmwareSize, SIZE_4KB) ||
      !HandoffRangeValid (Handoff->SystemMemoryBase, Handoff->SystemMemorySize, SIZE_4KB) ||
      !HandoffRangeValid (Handoff->UefiMemoryBase, Handoff->UefiMemorySize, SIZE_4KB) ||
      !HandoffRangeValid (Handoff->StackBase, Handoff->StackSize, 16) ||
      !HandoffRangeInside (Handoff->FvBase, Handoff->FvSize,
                           Handoff->FirmwareBase, Handoff->FirmwareSize) ||
      !HandoffRangeInside (Handoff->FirmwareBase, Handoff->FirmwareSize,
                           Handoff->SystemMemoryBase, Handoff->SystemMemorySize) ||
      !HandoffRangeInside (Handoff->UefiMemoryBase, Handoff->UefiMemorySize,
                           Handoff->SystemMemoryBase, Handoff->SystemMemorySize) ||
      !HandoffRangeInside (Handoff->StackBase, Handoff->StackSize,
                           Handoff->UefiMemoryBase, Handoff->UefiMemorySize) ||
      ((Handoff->UefiMemoryBase < Handoff->FirmwareBase + Handoff->FirmwareSize) &&
       (Handoff->FirmwareBase < Handoff->UefiMemoryBase + Handoff->UefiMemorySize)) ||
      (Handoff->FvSize == 0) || (Handoff->StackSize < SIZE_16KB) ||
      (Handoff->UefiMemorySize < SIZE_1MB))
  {
    return EFI_INVALID_PARAMETER;
  }

  if ((Handoff->Flags & OPENBOOT_HANDOFF_HAS_FRAME_BUFFER) != 0) {
    if ((Handoff->FrameBufferWidth == 0) || (Handoff->FrameBufferHeight == 0) ||
        (Handoff->FrameBufferStride == 0) || (Handoff->PixelFormat > PixelBitMask))
    {
      return EFI_INVALID_PARAMETER;
    }

    if (((UINT64)Handoff->FrameBufferWidth * sizeof (UINT32) > Handoff->FrameBufferStride) ||
        (Handoff->FrameBufferHeight > MAX_UINT64 / Handoff->FrameBufferStride))
    {
      return EFI_INVALID_PARAMETER;
    }

    RequiredFrameBuffer = (UINT64)Handoff->FrameBufferStride * Handoff->FrameBufferHeight;
    if ((Handoff->FrameBufferSize < RequiredFrameBuffer) ||
        (Handoff->FrameBufferBase > MAX_UINT64 - Handoff->FrameBufferSize))
    {
      return EFI_INVALID_PARAMETER;
    }
  }

  if ((Handoff->Flags & OPENBOOT_HANDOFF_HAS_AIC) != 0) {
    if (!HandoffRangeValid (Handoff->AicBase, Handoff->AicSize, 4) ||
        (Handoff->AicDieCount == 0) || (Handoff->AicDieCount > 8) ||
        (Handoff->AicIrqsPerDie == 0) || (Handoff->AicIrqsPerDie > 0x10000) ||
        (Handoff->AicMaskSetStride == 0) || (Handoff->AicMaskClearStride == 0) ||
        (Handoff->AicTimerIrq >= Handoff->AicDieCount * Handoff->AicIrqsPerDie) ||
        (Handoff->AicIackOffset > MAX_UINT64 - sizeof (UINT32)) ||
        (Handoff->AicIackOffset + sizeof (UINT32) > Handoff->AicSize) ||
        !HandoffAicRegisterInside (Handoff, Handoff->AicMaskSetOffset,
                                   Handoff->AicMaskSetStride) ||
        !HandoffAicRegisterInside (Handoff, Handoff->AicMaskClearOffset,
                                   Handoff->AicMaskClearStride) ||
        ((Handoff->AicGlobalConfigOffset != 0) &&
         ((Handoff->AicGlobalConfigOffset > Handoff->AicSize) ||
          (Handoff->AicSize - Handoff->AicGlobalConfigOffset < sizeof (UINT32)))))
    {
      return EFI_INVALID_PARAMETER;
    }
  }

  if ((Handoff->Flags & OPENBOOT_HANDOFF_HAS_STORAGE) != 0) {
    if ((Handoff->StorageRead == 0) || !HandoffBlockSizeValid (Handoff->StorageBlockSize) ||
        (Handoff->StorageBlockCount == 0) || (Handoff->StorageMaxTransferBlocks == 0) ||
        ((Handoff->StorageFlags & ~(OPENBOOT_STORAGE_REMOVABLE | OPENBOOT_STORAGE_READ_ONLY)) != 0))
    {
      return EFI_INVALID_PARAMETER;
    }
  }

  if (((Handoff->Flags & OPENBOOT_HANDOFF_HAS_ADT) != 0) &&
      ((Handoff->AdtBase == 0) || (Handoff->AdtSize == 0)))
  {
    return EFI_INVALID_PARAMETER;
  }

  if (((Handoff->Flags & OPENBOOT_HANDOFF_HAS_RESET) != 0) && (Handoff->ResetHandler == 0)) {
    return EFI_INVALID_PARAMETER;
  }

  return EFI_SUCCESS;
}
