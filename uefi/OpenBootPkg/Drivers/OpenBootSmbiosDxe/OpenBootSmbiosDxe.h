/** @file
  SMBIOS Type 4 (Processor Information) and Type 7 (Cache Information) structures built from the OPENBOOT_EXT_CPUSPEED record.

  Pure builders: they fill a caller buffer and touch no protocol, so a host test checks every byte.

  SPDX-License-Identifier: BSD-2-Clause-Patent
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#ifndef OPENBOOT_SMBIOS_DXE_H_
#define OPENBOOT_SMBIOS_DXE_H_

#include <PiDxe.h>
#include <IndustryStandard/SmBios.h>
#include <Library/OpenBootHandoffLib.h>

#define OPENBOOT_SMBIOS_MAX_STRUCTURE  256U

//
// One Type 7 structure for the L2 cache of Ext->Clusters[Cluster]: unified, internal, enabled, size from the record's L2CacheSize
// (kilobytes, or 64 KiB units above 32767 KiB, with the SMBIOS 3.1 size fields carrying the same value). Level, write policy, speed,
// associativity and error correction are not known locally and are published as unknown. Returns the byte length written to Buf
// (formatted area, strings, double NUL), 0 when Cluster is out of range, the cache size is 0, or BufSize is too small.
//
UINTN
EFIAPI
OpenBootSmbiosBuildCache (
  OUT UINT8                                *Buf,
  IN  UINTN                                BufSize,
  IN  CONST OPENBOOT_CPUSPEED_EXTENSION    *Ext,
  IN  UINT32                               Cluster
  );

//
// The ONE Type 4 structure of the single physical package: central processor, ARMv8, manufacturer "Apple Inc.", Processor Version =
// the record's name. Core, enabled-core and thread counts (and the Count2 words) = the guest vCPUs over all clusters (one thread per
// core; the cores the hypervisor holds back are not counted and are to be given to the guest, so the numbers follow the guest).
// Max Speed = the largest MaxMhz of any cluster (the fastest cluster's table top, a hardware capability); Current Speed = the BootMhz
// of BootCluster, the cluster the boot CPU runs in, as SMBIOS defines it (speed at boot); either is 0 (unknown, SMBIOS's own word)
// when the record does not know it, never a guess. L1 and L3 absent, L2 = L2Handle (the boot cluster's Type 7). Voltage, external
// clock, Processor ID (no SoC ID source) and the serial, asset and part strings are unknown / absent. Returns the byte length written
// to Buf, 0 when BootCluster is out of range, no cluster has vCPUs, the name is not printable ASCII, or BufSize is too small.
//
UINTN
EFIAPI
OpenBootSmbiosBuildProcessor (
  OUT UINT8                                *Buf,
  IN  UINTN                                BufSize,
  IN  CONST OPENBOOT_CPUSPEED_EXTENSION    *Ext,
  IN  UINT32                               BootCluster,
  IN  UINT16                               L2Handle
  );

#endif
