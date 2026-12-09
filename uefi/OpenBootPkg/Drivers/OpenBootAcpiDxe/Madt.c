/** @file
  MADT generator for the EL2 virtual GICv3 emulator. Flag-gated.

  OPENBOOT_ACPI_MADT is OFF by default: no MADT is published and the
  behaviour of OpenBootAcpiDxe is unchanged. When the flag is enabled, the
  table describes the *emulator window* of the virtual GIC (see
  uefi/notes/vgic.md) — Apple AIC MMIO is never relabeled as GIC MMIO.

  The GICD/GICR physical addresses below are the EL2 synthetic window
  (el2_vgic.h EL2_VGIC_GICD_BASE): stage 2 leaves every access there
  unmapped, so the whole window is emulated at EL2 with a valid HPFAR;
  vxhci and CPPC use the same pattern at neighbouring addresses. The
  choice is host-validated by tests/dbg_host/check_agx_vgic_ipa.sh
  against the EL2 stage-2 limits, the MADT, the neighbour windows and
  the 2026-11-04 runtime ADT carveout capture. A build may still move
  it with -DOPENBOOT_VGIC_GICD_BASE.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include "OpenBootAcpiDxe.h"
#include "AcpiTable.h"

#if defined(OPENBOOT_ACPI_MADT)

#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/OpenBootHandoffLib.h>

// Virtual-GIC emulator window: the EL2 synthetic window (el2_vgic.h), the default the host check
// tests/dbg_host/check_agx_vgic_ipa.sh validates against stage 2, the MADT and the reserved ranges.
// A build may move it with -DOPENBOOT_VGIC_GICD_BASE; the GICR range then follows 64 KiB above.
// An IPA the EL2 stage-2 leaves unmapped (at or above EL2_S2_DRAM_END) keeps every guest access
// in EL2 instead of on real MMIO.
#ifndef OPENBOOT_VGIC_GICD_BASE
#define OPENBOOT_VGIC_GICD_BASE    0x1F000000000ULL
#endif
#define OPENBOOT_VGIC_GICR_BASE    (OPENBOOT_VGIC_GICD_BASE + 0x10000ULL)
#define OPENBOOT_VGIC_GICR_STRIDE  0x20000ULL

/* ProcessorPowerEfficiencyClass of the CPU with this MPIDR; the only place that maps a cluster to a class. ACPI: a LOWER class is
   the more efficient. The G1 cpuscan measured the loop8 / loop tick ratio per core, which does not depend on the clock: the last
   cluster (Aff1 == ClusterCount - 1, MIDR part 0x65, cpu15 among the guest's) runs 1.407, the other clusters 2.286, so it is the
   wider core and the performance class (1); the clusters before it are 0. Two ratios that were equal would have decided nothing and
   left every CPU at 0; they differ, so the mapping stands. With one vCPU the value is not used. */
STATIC
UINT8
EfficiencyClass (
  IN UINT64  Mpidr,
  IN UINT32  ClusterCount
  )
{
#if defined(OPENBOOT_MADT_FLAT_EFF_CLASS)
  /* A/B build: every CPU in class 0 */
  return 0;
#else
  return (((Mpidr >> 8) & 0xff) == (ClusterCount - 1)) ? 1 : 0;
#endif
}

EFI_STATUS
InstallMadt (
  IN EFI_ACPI_TABLE_PROTOCOL  *Acpi
  )
{
  CONST OPENBOOT_SMP_EXTENSION           *Smp;
  CONST OPENBOOT_AIC_EXTENSION           *Aic;
  EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_HEADER  *Madt;
  EFI_ACPI_6_5_GIC_STRUCTURE             *Gicc;
  EFI_ACPI_6_5_GIC_DISTRIBUTOR_STRUCTURE *Gicd;
  EFI_ACPI_6_5_GICR_STRUCTURE            *Gicr;
  EFI_ACPI_6_5_GIC_MSI_FRAME_STRUCTURE   *Frame;
  CONST OPENBOOT_WLAN_EXTENSION          *Wlan;
  UINT32                                  CpuCount;
  UINT32                                  SpiCount;
  UINT32                                  Length;
  UINT32                                  Index;
  UINT64                                  Mpidr;

  Smp = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_SMP);
  Aic = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_AIC);
  if ((Smp == NULL) || (Aic == NULL) || (Aic->VectorCount < Smp->CpuCount)) {
    return EFI_UNSUPPORTED;
  }

  /* OPENBOOT_VGIC_SINGLE_CPU publishes only the boot vCPU: one GICC and one 0x20000
     discovery frame, matching the one-vCPU emulator (PSCI CPU_ON is denied and the
     redistributor range beyond the first frame answers nothing). The default keeps the
     full started topology. The debug core is already excluded by the handoff producer. */
  CpuCount = Smp->CpuCount;
#if defined(OPENBOOT_VGIC_SINGLE_CPU)
  CpuCount = 1;
#endif

  /* The passed N1 Bluetooth function's MSI (and, in a TB_SVC_PWR image, the TB roots' devices): EL2 serves a GICv2m frame right above the WLAN ECAM
     window (OpenBootHandoff.h), of the record's SPI count, which the frame publishes as it is. */
  Wlan = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_WLAN);
  SpiCount = OpenBootWlanMsiSpiCount (Wlan);
  if ((Wlan != NULL) && (SpiCount == 0) && ((Wlan->Flags & OPENBOOT_WLAN_HAS_MSI_FRAME) != 0)) {
    DEBUG ((DEBUG_WARN, "OpenBootAcpiDxe: madt: wlan msi frame of %u SPIs from %u ends above %u: no frame\n", Wlan->MsiSpiCount,
            OPENBOOT_WLAN_MSI_SPI_BASE, OPENBOOT_WLAN_MSI_SPI_END));
  }
  if (SpiCount == 0) {
    Wlan = NULL;
  }

  Length = sizeof (*Madt) + CpuCount * sizeof (*Gicc) + sizeof (*Gicd) + sizeof (*Gicr) + (Wlan != NULL ? sizeof (*Frame) : 0);
  Madt = AllocateZeroPool (Length);
  if (Madt == NULL) return EFI_OUT_OF_RESOURCES;
  AcpiHeader (&Madt->Header, EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_SIGNATURE,
              Length, EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_REVISION);
  Madt->LocalApicAddress = 0; // 32-bit LAPIC field; meaningless for GIC (ARM64 uses 0)
  Madt->Flags = 0; // PC-AT compat absent, as on every ARM64 platform

  Gicc = (VOID *)(Madt + 1);
  for (Index = 0; Index < CpuCount; ++Index) {
    Mpidr = Smp->Cpus[Index].Mpidr;
    Gicc->Type = EFI_ACPI_6_5_GIC;
    Gicc->Length = (UINT8)sizeof (*Gicc);
    Gicc->CPUInterfaceNumber = Index;
    Gicc->AcpiProcessorUid = Index;
    Gicc->Flags = EFI_ACPI_6_5_GIC_ENABLED | EFI_ACPI_6_5_GIC_ONLINE_CAPABLE;
    Gicc->ParkingProtocolVersion = 0; // PSCI starts the CPUs; no parking protocol, no spin-table address (ParkedAddress below)
    // No sourced PMU GSIV exists (observation); do not publish the old 30/27/26 values.
    Gicc->PerformanceInterruptGsiv = 0;
    Gicc->ParkedAddress = 0;
    // CPU interface is system-register only; redistributors are discovered
    // through the GICR structure below.
    Gicc->PhysicalBaseAddress = 0;
    Gicc->GICV = 0; // no virtual CPU interface
    Gicc->GICH = 0;
    Gicc->VGICMaintenanceInterrupt = 0;
    Gicc->GICRBaseAddress = 0;
    Gicc->MPIDR = Mpidr;
    Gicc->ProcessorPowerEfficiencyClass = EfficiencyClass (Mpidr, Aic->ClusterCount);
    Gicc->SpeOverflowInterrupt = 0;
    Gicc->TrbeInterrupt = 0;
    Gicc++;
  }

  Gicd = (VOID *)Gicc;
  Gicd->Type = EFI_ACPI_6_5_GICD;
  Gicd->Length = (UINT8)sizeof (*Gicd);
  Gicd->GicId = 0;
  Gicd->PhysicalBaseAddress = OPENBOOT_VGIC_GICD_BASE;
  Gicd->SystemVectorBase = 0;
  Gicd->GicVersion = EFI_ACPI_6_5_GIC_V3;

  Gicr = (VOID *)(Gicd + 1);
  Gicr->Type = EFI_ACPI_6_5_GICR;
  Gicr->Length = (UINT8)sizeof (*Gicr);
  Gicr->DiscoveryRangeBaseAddress = OPENBOOT_VGIC_GICR_BASE;
  Gicr->DiscoveryRangeLength = CpuCount * (UINT32)OPENBOOT_VGIC_GICR_STRIDE;

  if (Wlan != NULL) {
    Frame = (VOID *)(Gicr + 1);
    Frame->Type = EFI_ACPI_6_5_GIC_MSI_FRAME;
    Frame->Length = (UINT8)sizeof (*Frame);
    Frame->GicMsiFrameId = 0;
    Frame->PhysicalBaseAddress = Wlan->EcamBase + OPENBOOT_WLAN_ECAM_SIZE;
    Frame->Flags = BIT0; // SPI Count/Base Select: the two fields below, not MSI_TYPER (which EL2 also serves)
    Frame->SPICount = (UINT16)SpiCount;
    Frame->SPIBase = OPENBOOT_WLAN_MSI_SPI_BASE;
  }

  return AcpiInstall (Acpi, Madt);
}

#endif // OPENBOOT_ACPI_MADT
