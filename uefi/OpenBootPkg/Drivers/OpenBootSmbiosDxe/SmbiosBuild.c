/** @file
  The SMBIOS Type 4 and Type 7 builders of OpenBootSmbiosDxe. See OpenBootSmbiosDxe.h.

  SPDX-License-Identifier: BSD-2-Clause-Patent
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include "OpenBootSmbiosDxe.h"
#include <Library/BaseMemoryLib.h>

STATIC CONST CHAR8  mManufacturer[] = "Apple Inc.";

STATIC
UINTN
AppendString (
  IN OUT UINT8       *Buf,
  IN     UINTN       BufSize,
  IN     UINTN       Pos,
  IN     CONST CHAR8 *Text
  )
{
  UINTN  Length = 0;

  while (Text[Length] != '\0') {
    Length++;
  }
  if ((Pos > BufSize) || (BufSize - Pos < Length + 1)) {
    return 0;
  }
  CopyMem (Buf + Pos, Text, Length + 1);
  return Pos + Length + 1;
}

STATIC
BOOLEAN
PrintableName (
  IN CONST UINT8  *Name,
  IN UINTN        Size
  )
{
  UINTN  Index;

  if (Name[0] == 0) {
    return FALSE;
  }
  for (Index = 0; Index < Size; ++Index) {
    if (Name[Index] == 0) {
      return TRUE;
    }
    if ((Name[Index] < 0x20) || (Name[Index] > 0x7E)) {
      return FALSE;
    }
  }
  return FALSE;
}

STATIC
VOID
SetCacheSize (
  OUT SMBIOS_CACHE_SIZE    *Size,
  OUT SMBIOS_CACHE_SIZE_2  *Size2,
  IN  UINT32               Kb
  )
{
  if (Kb <= 0x7FFF) {
    Size->Size         = (UINT16)Kb;
    Size->Granularity64K  = 0;
    Size2->Size        = Kb;
    Size2->Granularity64K = 0;
  } else {
    Size->Size         = (UINT16)(Kb / 64 > 0x7FFF ? 0x7FFF : Kb / 64);
    Size->Granularity64K  = 1;
    Size2->Size        = Kb / 64;
    Size2->Granularity64K = 1;
  }
}

UINTN
EFIAPI
OpenBootSmbiosBuildCache (
  OUT UINT8                                *Buf,
  IN  UINTN                                BufSize,
  IN  CONST OPENBOOT_CPUSPEED_EXTENSION    *Ext,
  IN  UINT32                               Cluster
  )
{
  SMBIOS_TABLE_TYPE7  *T;
  CHAR8               Socket[] = "L2 cluster 0";
  UINTN               Pos;

  if ((Ext == NULL) || (Cluster >= Ext->ClusterCount) || (Cluster >= OPENBOOT_CPUSPEED_MAX_CLUSTERS) ||
      (Ext->Clusters[Cluster].L2CacheSize == 0) || (BufSize < sizeof (*T) + 2))
  {
    return 0;
  }
  ZeroMem (Buf, BufSize);
  T                         = (SMBIOS_TABLE_TYPE7 *)Buf;
  T->Hdr.Type               = SMBIOS_TYPE_CACHE_INFORMATION;
  T->Hdr.Length             = sizeof (*T);
  T->Hdr.Handle             = 0;
  T->SocketDesignation      = 1;
  // Level 2 (field 1), enabled (bit 7), operational mode unknown (3): the write policy is not known locally.
  T->CacheConfiguration     = 1 | BIT7 | (3 << 8);
  SetCacheSize (&T->MaximumCacheSize, &T->MaximumCacheSize2, Ext->Clusters[Cluster].L2CacheSize / 1024);
  SetCacheSize (&T->InstalledSize, &T->InstalledSize2, Ext->Clusters[Cluster].L2CacheSize / 1024);
  T->SupportedSRAMType.Unknown = 1;
  T->CurrentSRAMType.Unknown   = 1;
  T->CacheSpeed             = 0;
  T->ErrorCorrectionType    = CacheErrorUnknown;
  T->SystemCacheType        = CacheTypeUnified;   // CLIDR Ctype2 = 4 on every core (docs-src/m5/hardware-results.md:1607, :1617)
  T->Associativity          = CacheAssociativityUnknown;

  Socket[sizeof (Socket) - 2] = (CHAR8)('0' + Cluster);
  Pos = AppendString (Buf, BufSize, sizeof (*T), Socket);
  if ((Pos == 0) || (BufSize - Pos < 1)) {
    return 0;
  }
  Buf[Pos] = 0;
  return Pos + 1;
}

UINTN
EFIAPI
OpenBootSmbiosBuildProcessor (
  OUT UINT8                                *Buf,
  IN  UINTN                                BufSize,
  IN  CONST OPENBOOT_CPUSPEED_EXTENSION    *Ext,
  IN  UINT32                               BootCluster,
  IN  UINT16                               L2Handle
  )
{
  SMBIOS_TABLE_TYPE4  *T;
  UINT32              Cores;
  UINT32              Max;
  UINT32              Index;
  UINTN               Pos;

  if ((Ext == NULL) || (Ext->ClusterCount == 0) || (Ext->ClusterCount > OPENBOOT_CPUSPEED_MAX_CLUSTERS) ||
      (BootCluster >= Ext->ClusterCount) || !PrintableName (Ext->Name, sizeof (Ext->Name)) ||
      (BufSize < sizeof (*T) + 2))
  {
    return 0;
  }
  Cores = 0;
  Max   = 0;
  for (Index = 0; Index < Ext->ClusterCount; ++Index) {
    Cores += Ext->Clusters[Index].CpuCount;
    if (((Ext->Clusters[Index].Flags & OPENBOOT_CPUSPEED_CL_TABLE) != 0) && (Ext->Clusters[Index].MaxMhz > Max)) {
      Max = Ext->Clusters[Index].MaxMhz;
    }
  }
  if ((Cores == 0) || (Cores > 0xFFFF)) {
    return 0;
  }
  ZeroMem (Buf, BufSize);
  T                       = (SMBIOS_TABLE_TYPE4 *)Buf;
  T->Hdr.Type             = SMBIOS_TYPE_PROCESSOR_INFORMATION;
  T->Hdr.Length           = sizeof (*T);
  T->Hdr.Handle           = 0;
  T->Socket               = 1;
  T->ProcessorType        = CentralProcessor;
  T->ProcessorFamily      = ProcessorFamilyIndicatorFamily2;
  T->ProcessorManufacturer = 2;
  // ProcessorId stays 0: the ARM64 layout is the SMCCC SoC ID, which this platform does not provide.
  T->ProcessorVersion     = 3;
  // Voltage and ExternalClock stay 0 (unknown).
  T->MaxSpeed             = (UINT16)Max;                                      // the fastest cluster's table top, 0 unknown
  T->CurrentSpeed         = ((Ext->Clusters[BootCluster].Flags & OPENBOOT_CPUSPEED_CL_BOOT) != 0) ?
                              (UINT16)Ext->Clusters[BootCluster].BootMhz : 0;   // the boot CPU's cluster at launch, 0 unknown
  T->Status               = 0x41;                     // socket populated, CPU enabled
  T->ProcessorUpgrade     = ProcessorUpgradeNone;
  T->L1CacheHandle        = 0xFFFF;                   // no L1 information locally
  T->L2CacheHandle        = L2Handle;
  T->L3CacheHandle        = 0xFFFF;
  T->CoreCount            = (UINT8)(Cores > 0xFF ? 0xFF : Cores);   // 0xFF: see CoreCount2
  T->EnabledCoreCount     = T->CoreCount;
  T->ThreadCount          = T->CoreCount;             // one thread per core
  T->ProcessorCharacteristics = BIT2 | (Cores > 1 ? BIT3 : 0);   // 64-bit capable, multi-core
  T->ProcessorFamily2     = ProcessorFamilyARMv8;
  T->CoreCount2           = (UINT16)Cores;
  T->EnabledCoreCount2    = (UINT16)Cores;
  T->ThreadCount2         = (UINT16)Cores;
  T->ThreadEnabled        = (UINT16)Cores;

  Pos = AppendString (Buf, BufSize, sizeof (*T), "CPU");
  if (Pos != 0) {
    Pos = AppendString (Buf, BufSize, Pos, mManufacturer);
  }
  if (Pos != 0) {
    Pos = AppendString (Buf, BufSize, Pos, (CONST CHAR8 *)Ext->Name);
  }
  if ((Pos == 0) || (BufSize - Pos < 1)) {
    return 0;
  }
  Buf[Pos] = 0;
  return Pos + 1;
}
