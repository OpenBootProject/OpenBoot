/** @file
  The PPTT (Processor Properties Topology Table) generator, built from the OPENBOOT_EXT_CPUPERF record (, design D§5.7.3
  generalised to every cluster). Flag-gated: OPENBOOT_ACPI_PPTT, default off, needs OPENBOOT_ACPI_CPUS.

  Layout (offsets for the T6050 16-vCPU record, clusters of 6, 6 and 4 CPUs):
    36   package node   flags PhysicalPackage, parent 0, AcpiProcessorId 0, no private resources        (20 bytes)
    per cluster k, in cluster order:
      56   L2 cache node  Flags SizeValid | CacheTypeValid | CacheIdValid, unified, NextLevelOfCache 0,
                          Size = Clusters[k].L2CacheSize, CacheId k + 1                                 (28 bytes)
      84   cluster node   flags 0, parent = package, AcpiProcessorId k, one private resource = that cache   (24 bytes)
    212  one leaf per guest CPU i: flags AcpiProcessorIdValid | NodeIsALeaf | IdenticalImplementation,
         parent = the node of cluster CpuCluster[i], AcpiProcessorId i (== MADT GICC AcpiProcessorUid, Madt.c)  (20 bytes each)
  Total 532 bytes for the record above. L1 caches are not described (their sizes are not in the record).

  The topology is a description of the processors as they are (no shim). The cluster of a CPU is the record's CpuCluster, which the
  producer takes from the ADT cluster-id. ADT cluster-id == MPIDR Aff1 is INFERRED: measured for the P cluster (cpu12-15 MPIDR
  0x80010200..03), fixture-only for clusters 0 and 1
  (uefi/tests/test_handoff_producer.c:36-38). pptt_madt_consistent proves only that Pptt.c and Madt.c agree when the record's CpuCluster
  already equals Aff1. InstallPptt checks it at runtime for every CPU of the record (PpttClustersMatchMadt: CpuCluster[i] == Aff1 of the
  SMP record's MPIDR) and installs no PPTT on a mismatch; the expectation that the check passes on T6050 is the INFERRED part.
  The MADT derives the efficiency class from Aff1, so if the relation holds the
  P-cluster leaves are exactly the class 1 GICCs when MADT_FLAT_EFF_CLASS is off. The PPTT does not
  encode the efficiency class and is identical in the flat A/B build. What Windows does with the topology is UNRESOLVED (U-B11,
  hardware gate H7).

  SPDX-License-Identifier: BSD-2-Clause-Patent
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include "OpenBootAcpiDxe.h"
#include "AcpiTable.h"

#if defined(OPENBOOT_ACPI_PPTT)

#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>

#define PPTT_MAX_CPUS      18U
#define PPTT_HEADER_SIZE   ((UINT32)sizeof (EFI_ACPI_DESCRIPTION_HEADER))
#define PPTT_PROC_SIZE     ((UINT32)sizeof (EFI_ACPI_6_5_PPTT_STRUCTURE_PROCESSOR))
#define PPTT_CACHE_SIZE    ((UINT32)sizeof (EFI_ACPI_6_5_PPTT_STRUCTURE_CACHE))
#define PPTT_RES_SIZE      4U
#define PPTT_CLUSTER_SIZE  (PPTT_PROC_SIZE + PPTT_RES_SIZE)

// F21: processor node 20 bytes (+ 4 per private resource), cache node 28 bytes, table header 36 bytes.
STATIC_ASSERT (sizeof (EFI_ACPI_6_5_PPTT_STRUCTURE_PROCESSOR) == 20, "PPTT processor node size");
STATIC_ASSERT (sizeof (EFI_ACPI_6_5_PPTT_STRUCTURE_CACHE) == 28, "PPTT cache node size");
STATIC_ASSERT (sizeof (EFI_ACPI_DESCRIPTION_HEADER) == 36, "ACPI header size");

EFI_STATUS
EFIAPI
PpttBuild (
  IN CONST OPENBOOT_CPUPERF_EXTENSION  *Cp,
  OUT EFI_ACPI_DESCRIPTION_HEADER      **Table
  )
{
  UINT32                                Clusters;
  UINT32                                Cpus;
  UINT32                                Index;
  UINT32                                Length;
  UINT32                                PackageOff;
  UINT32                                ClusterBase;
  UINT32                                LeafBase;
  UINT8                                 *Buffer;
  EFI_ACPI_DESCRIPTION_HEADER           *Header;
  EFI_ACPI_6_5_PPTT_STRUCTURE_PROCESSOR *Proc;
  EFI_ACPI_6_5_PPTT_STRUCTURE_CACHE     *Cache;
  UINT32                                *Resource;
  UINT32                                CacheOff;

  if (Table == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  *Table = NULL;
  if (Cp == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  Clusters = Cp->ClusterCount;
  Cpus     = Cp->CpuCount;
  if ((Clusters == 0) || (Clusters > OPENBOOT_CPUPERF_MAX_CLUSTERS) || (Cpus == 0) || (Cpus > PPTT_MAX_CPUS)) {
    return EFI_INVALID_PARAMETER;
  }
  // The handoff library validates the record; an out-of-range cluster here would still give a parent offset that is no node.
  for (Index = 0; Index < Cpus; Index++) {
    if (Cp->CpuCluster[Index] >= Clusters) {
      return EFI_INVALID_PARAMETER;
    }
  }

  PackageOff  = PPTT_HEADER_SIZE;
  ClusterBase = PackageOff + PPTT_PROC_SIZE;                                    // first (cache, cluster) pair
  LeafBase    = ClusterBase + Clusters * (PPTT_CACHE_SIZE + PPTT_CLUSTER_SIZE);
  Length      = LeafBase + Cpus * PPTT_PROC_SIZE;

  Buffer = AllocateZeroPool (Length);
  if (Buffer == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  Header = (EFI_ACPI_DESCRIPTION_HEADER *)Buffer;
  AcpiHeader (Header, EFI_ACPI_6_5_PROCESSOR_PROPERTIES_TOPOLOGY_TABLE_STRUCTURE_SIGNATURE, Length,
              EFI_ACPI_6_5_PROCESSOR_PROPERTIES_TOPOLOGY_TABLE_REVISION);
  CopyMem (&Header->OemTableId, "PPTT    ", 8);

  // Package node.
  Proc                         = (VOID *)(Buffer + PackageOff);
  Proc->Type                   = EFI_ACPI_6_5_PPTT_TYPE_PROCESSOR;
  Proc->Length                 = (UINT8)PPTT_PROC_SIZE;
  Proc->Flags.PhysicalPackage  = EFI_ACPI_6_5_PPTT_PACKAGE_PHYSICAL;
  Proc->Parent                 = 0;
  Proc->AcpiProcessorId        = 0;
  Proc->NumberOfPrivateResources = 0;

  // Per cluster: the L2 cache node, then the cluster node that owns it.
  for (Index = 0; Index < Clusters; Index++) {
    CacheOff = ClusterBase + Index * (PPTT_CACHE_SIZE + PPTT_CLUSTER_SIZE);
    Cache    = (VOID *)(Buffer + CacheOff);
    Cache->Type                   = EFI_ACPI_6_5_PPTT_TYPE_CACHE;
    Cache->Length                 = (UINT8)PPTT_CACHE_SIZE;
    Cache->Flags.SizePropertyValid = (Cp->Clusters[Index].L2CacheSize != 0) ? EFI_ACPI_6_5_PPTT_CACHE_SIZE_VALID
                                                                             : EFI_ACPI_6_5_PPTT_CACHE_SIZE_INVALID;
    Cache->Flags.CacheTypeValid   = EFI_ACPI_6_5_PPTT_CACHE_TYPE_VALID;
    Cache->Flags.CacheIdValid     = EFI_ACPI_6_5_PPTT_CACHE_ID_VALID;
    Cache->NextLevelOfCache       = 0;
    Cache->Size                   = Cp->Clusters[Index].L2CacheSize;
    Cache->NumberOfSets           = 0;       // UNRESOLVED pptt-l2-geometry: sets, associativity and line size of the M5 L2 are not in the record (flags stay clear)
    Cache->Associativity          = 0;
    Cache->Attributes.CacheType   = EFI_ACPI_6_5_CACHE_ATTRIBUTES_CACHE_TYPE_UNIFIED;
    Cache->LineSize               = 0;
    Cache->CacheId                = Index + 1;

    Proc                           = (VOID *)(Buffer + CacheOff + PPTT_CACHE_SIZE);
    Proc->Type                     = EFI_ACPI_6_5_PPTT_TYPE_PROCESSOR;
    Proc->Length                   = (UINT8)PPTT_CLUSTER_SIZE;
    Proc->Parent                   = PackageOff;
    Proc->AcpiProcessorId          = Index;
    Proc->NumberOfPrivateResources = 1;
    Resource                       = (VOID *)(Proc + 1);
    *Resource                      = CacheOff;
  }

  // One leaf per guest CPU.
  for (Index = 0; Index < Cpus; Index++) {
    Proc = (VOID *)(Buffer + LeafBase + Index * PPTT_PROC_SIZE);
    Proc->Type                        = EFI_ACPI_6_5_PPTT_TYPE_PROCESSOR;
    Proc->Length                      = (UINT8)PPTT_PROC_SIZE;
    Proc->Flags.AcpiProcessorIdValid  = EFI_ACPI_6_5_PPTT_PROCESSOR_ID_VALID;
    Proc->Flags.NodeIsALeaf           = EFI_ACPI_6_5_PPTT_NODE_IS_LEAF;
    Proc->Flags.IdenticalImplementation = EFI_ACPI_6_5_PPTT_IMPLEMENTATION_IDENTICAL;
    Proc->Parent                      = ClusterBase + Cp->CpuCluster[Index] * (PPTT_CACHE_SIZE + PPTT_CLUSTER_SIZE) + PPTT_CACHE_SIZE;
    Proc->AcpiProcessorId             = Index;
    Proc->NumberOfPrivateResources    = 0;
  }

  Header->Checksum = 0;
  Header->Checksum = AcpiChecksum (Header, Length);
  *Table           = Header;
  return EFI_SUCCESS;
}

/**
  Runtime cross-check of the two cluster notions (final-review S-5, T18 review S1): the PPTT groups CPU i by the record's CpuCluster[i]
  (ADT cluster-id), the MADT (Madt.c) classes it by MPIDR Aff1 from the SMP record. For every CPU of the record the two must agree.
  The ADT cluster-id == Aff1 relation itself stays INFERRED (see the file header); this check turns "nothing verifies it" into a
  refusal on a mismatch instead of a PPTT that contradicts the MADT.

  @retval TRUE   every CPU i < Cp->CpuCount has Smp->Cpus[i] with ((Mpidr >> 8) & 0xff) == Cp->CpuCluster[i]
  @retval FALSE  no SMP record, fewer SMP CPUs than the record, or any CPU that differs
**/
STATIC
BOOLEAN
PpttClustersMatchMadt (
  IN CONST OPENBOOT_CPUPERF_EXTENSION  *Cp,
  IN CONST OPENBOOT_SMP_EXTENSION      *Smp
  )
{
  UINT32  Index;

  if ((Cp == NULL) || (Smp == NULL) || (Smp->CpuCount < Cp->CpuCount) || (Cp->CpuCount > PPTT_MAX_CPUS)) {
    return FALSE;
  }
  for (Index = 0; Index < Cp->CpuCount; Index++) {
    if (((Smp->Cpus[Index].Mpidr >> 8) & 0xff) != Cp->CpuCluster[Index]) {
      DEBUG ((DEBUG_WARN, "OpenBootAcpiDxe: pptt refused: cpu %u record cluster %u, MPIDR Aff1 %u\n", Index, Cp->CpuCluster[Index],
              (UINT32)((Smp->Cpus[Index].Mpidr >> 8) & 0xff)));
      return FALSE;
    }
  }
  return TRUE;
}

EFI_STATUS
EFIAPI
InstallPptt (
  IN EFI_ACPI_TABLE_PROTOCOL  *Acpi
  )
{
  CONST OPENBOOT_CPUPERF_EXTENSION  *Cp;
  CONST OPENBOOT_SMP_EXTENSION      *Smp;
  EFI_STATUS                        Status;
  EFI_ACPI_DESCRIPTION_HEADER       *Table;

  Cp = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_CPUPERF);
  if (Cp == NULL) {
    return EFI_SUCCESS;   // no record (default image or a table the producer refused): no PPTT, the boot continues
  }
  Smp = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_SMP);
  if (!PpttClustersMatchMadt (Cp, Smp)) {
    return EFI_SUCCESS;   // the PPTT would contradict the MADT: no PPTT, the boot continues (the CPUS SSDT is not affected)
  }
  DEBUG ((DEBUG_INFO, "OpenBootAcpiDxe: pptt %u cpus %u clusters\n", Cp->CpuCount, Cp->ClusterCount));
  Status = PpttBuild (Cp, &Table);
  if (EFI_ERROR (Status)) return Status;
  return AcpiInstall (Acpi, Table);   // frees the pool buffer
}

#endif
