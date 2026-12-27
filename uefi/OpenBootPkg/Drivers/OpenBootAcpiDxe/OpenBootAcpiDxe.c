/** @file
  ACPI tables generated only from sourced OpenBoot platform descriptors.

  Apple AIC is not a GIC: AIC MMIO is never substituted for a GIC and no MADT
  GICC/GICD/GICR, GTDT GSIV, or DBG2 subtype is emitted by default. A MADT
  describing the EL2 virtual-GIC emulator window exists behind the compile
  flag OPENBOOT_ACPI_MADT (default OFF); see Madt.c and uefi/notes/vgic.md.
  With that flag the GTDT names the guest timers as vGIC PPIs (Gtdt.c);
  without it the GTDT is emitted only when the AIC handoff extension carries a
  confirmed timer vector (OPENBOOT_AIC_TIMER_VALID), otherwise it stays absent.
  The only DBG2 exception is the OpenBoot-private Samsung UART subtype behind
  the explicit build flag OPENBOOT_ACPI_DBG2 (default off, see AcpiDbg2.c).

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include "OpenBootAcpiDxe.h"

#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/AcpiTable.h>
#include "AcpiTable.h"

STATIC EFI_ACPI_TABLE_PROTOCOL  *mAcpi;

EFI_STATUS
EFIAPI
InstallGtdt (
  IN EFI_ACPI_TABLE_PROTOCOL       *Acpi,
  IN CONST OPENBOOT_AIC_EXTENSION  *Aic
  );

STATIC
EFI_STATUS
InstallFadt (
  VOID
  )
{
  EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE              *Fadt;
  EFI_ACPI_DESCRIPTION_HEADER                            *Dsdt;
  EFI_STATUS                                             Status;

  Dsdt = AllocateZeroPool (sizeof (*Dsdt));
  if (Dsdt == NULL) return EFI_OUT_OF_RESOURCES;
  AcpiHeader (Dsdt, EFI_ACPI_6_5_DIFFERENTIATED_SYSTEM_DESCRIPTION_TABLE_SIGNATURE,
              sizeof (*Dsdt), 2);
  Status = AcpiInstall (mAcpi, Dsdt);
  if (EFI_ERROR (Status)) return Status;

  //
  // No FACS: AcpiTableDxe always places it below 4 GB (AllocateMaxAddress
  // 0xFFFFFFFF), and all DRAM here is above 4 GB, so the install failed with
  // Out of Resources (m2a-t7j). The FADT is HW-reduced, where ACPI makes the
  // FACS optional.
  //
  Fadt = AllocateZeroPool (sizeof (*Fadt));
  if (Fadt == NULL) return EFI_OUT_OF_RESOURCES;
  AcpiHeader (&Fadt->Header, EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE_SIGNATURE,
              sizeof (*Fadt), EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE_REVISION);
  Fadt->ArmBootArch = 0;
  Fadt->Flags = EFI_ACPI_6_5_HW_REDUCED_ACPI;
  //
  // Advertise the stage-1 PSCI conduit so Windows selects HVC PSCI.
  //
  if (OpenBootHandoffGet ()->PsciConduit == OPENBOOT_PSCI_CONDUIT_HVC) {
    Fadt->ArmBootArch |= EFI_ACPI_6_5_ARM_PSCI_COMPLIANT |
                         EFI_ACPI_6_5_ARM_PSCI_USE_HVC;
  }
  return AcpiInstall (mAcpi, Fadt);
}

//
// DBG2 for the Samsung debug UART. Only compiled in when the explicit build
// flag OPENBOOT_ACPI_DBG2 is set; see AcpiDbg2.c for the subtype contract.
//
#if defined(OPENBOOT_ACPI_DBG2) || defined(OPENBOOT_KD_VUART)
EFI_STATUS
InstallDbg2 (
  VOID
  );
#endif

#if defined(OPENBOOT_ACPI_MADT)
EFI_STATUS
EFIAPI
InstallUsbptSsdt (
  IN EFI_ACPI_TABLE_PROTOCOL  *Acpi
  )
{
  CONST OPENBOOT_USBPT_EXTENSION  *Records[8 + 2];     // up to eight xHCI ports and the two MTP windows
  CONST OPENBOOT_EXTENSION_HEADER  *Next;
  UINTN                           Count;
  EFI_STATUS                      Status;
  EFI_ACPI_DESCRIPTION_HEADER     *Table;

  Count = 0;
  for (Next = NULL; (Next = OpenBootHandoffFindNextExtension (OpenBootHandoffGet (), OPENBOOT_EXT_USBPT, Next)) != NULL;) {
    CONST OPENBOOT_USBPT_EXTENSION  *Rec = (CONST VOID *)Next;

    if ((Rec->Kind != OPENBOOT_USBPT_KIND_XHCI) && (Rec->Kind != OPENBOOT_USBPT_KIND_MTP)) {
      continue;
    }
    if (Count == ARRAY_SIZE (Records)) {
      return EFI_INVALID_PARAMETER;
    }
    if (Rec->Kind == OPENBOOT_USBPT_KIND_MTP) {
      DEBUG ((DEBUG_INFO, "OpenBootAcpiDxe: usbpt ssdt MTP0 window %u base 0x%lx size 0x%lx intid %u\n",
              Rec->Port, Rec->Base, Rec->Size, Rec->Intid));
    } else {
      DEBUG ((DEBUG_INFO, "OpenBootAcpiDxe: usbpt ssdt XHC%u base 0x%lx size 0x%lx intid %u cca %u hid %u\n",
              Rec->Port, Rec->Base, Rec->Size, Rec->Intid, Rec->Cca, Rec->Hid));
    }
    Records[Count++] = Rec;
  }
  if (Count == 0) {
    return EFI_SUCCESS;
  }
  Status = UsbptSsdtBuild (Records, Count, &Table);
  if (EFI_ERROR (Status)) return Status;
  return AcpiInstall (Acpi, Table);   // frees the pool buffer
}
#endif

#if defined(OPENBOOT_ACPI_MADT)
// The AGX SSDT (SsdtAgx.c): \_SB.GPU0 (render-only) and \_SB.DSP0 (display-only) from the OPENBOOT_EXT_AGX record. The GPU's
// SPIs exist only in the vGIC this build's MADT describes, so the table rides the MADT flag. No record, no table.
STATIC
EFI_STATUS
InstallAgxSsdt (
  IN EFI_ACPI_TABLE_PROTOCOL  *Acpi
  )
{
  CONST OPENBOOT_AGX_EXTENSION        *Agx;
  CONST OPENBOOT_AGX_GUEST_EXTENSION  *Guest;
  CONST OPENBOOT_SMCTELEM_EXTENSION   *Telem;
  EFI_STATUS                          Status;
  EFI_ACPI_DESCRIPTION_HEADER         *Table;

  Agx = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_AGX);
  if (Agx == NULL) {
    return EFI_SUCCESS;
  }
  DEBUG ((DEBUG_INFO, "OpenBootAcpiDxe: agx ssdt window 0x%lx+0x%lx intids %u/%u/%u\n",
          Agx->GpuBase, Agx->GpuSize, Agx->IntidOutbox, Agx->IntidMcw, Agx->IntidSapt));
  Guest  = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_AGX_GUEST);   // AGX_GUEST images only; NULL builds today's node
  Telem  = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_SMCTELEM);   // SMC_TELEM images only; NULL builds today's node
  if (Telem != NULL) {
    Status = SsdtAgxBuildEx3 (Agx, Guest, Telem, &Table);
  } else {
    Status = (Guest != NULL) ? SsdtAgxBuildEx (Agx, Guest, &Table) : SsdtAgxBuild (Agx, &Table);
  }
  if (EFI_ERROR (Status)) return Status;
  return AcpiInstall (Acpi, Table);   // frees the pool buffer
}

// The SMC telemetry thermal zones (SmcTelemSsdt.c) from the OPENBOOT_EXT_SMCTELEM record. No record, no table. Rides the MADT flag like the AGX table (the production FD has it; it keeps the host tests that link this file without the table sources unchanged).
STATIC
EFI_STATUS
InstallSmcTelemSsdt (
  IN EFI_ACPI_TABLE_PROTOCOL  *Acpi
  )
{
  CONST OPENBOOT_SMCTELEM_EXTENSION  *Telem;
  EFI_STATUS                         Status;
  EFI_ACPI_DESCRIPTION_HEADER        *Table;

  Telem = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_SMCTELEM);
  if (Telem == NULL) {
    return EFI_SUCCESS;
  }
  Status = SmcTelemSsdtBuild (Telem, &Table);
  if (EFI_ERROR (Status)) return Status;
  DEBUG ((DEBUG_INFO, "OpenBootAcpiDxe: smc telemetry ssdt window 0x%lx+0x%lx (8 thermal zones)\n", Telem->Base, Telem->Size));
  return AcpiInstall (Acpi, Table);   // frees the pool buffer
}

// The battery and AC adapter (SmcBatterySsdt.c) from the same record. No record, no table: an image without SMC_TELEM has no battery.
STATIC
EFI_STATUS
InstallSmcBatterySsdt (
  IN EFI_ACPI_TABLE_PROTOCOL  *Acpi
  )
{
  CONST OPENBOOT_SMCTELEM_EXTENSION  *Telem;
  EFI_STATUS                         Status;
  EFI_ACPI_DESCRIPTION_HEADER        *Table;

  Telem = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_SMCTELEM);
  if (Telem == NULL) {
    return EFI_SUCCESS;
  }
  Status = SmcBatterySsdtBuild (Telem, &Table);
  if (EFI_ERROR (Status)) return Status;
  DEBUG ((DEBUG_INFO, "OpenBootAcpiDxe: smc battery ssdt window 0x%lx+0x%lx (BAT0, AC0, LID0)\n", Telem->Base, Telem->Size));
  return AcpiInstall (Acpi, Table);   // frees the pool buffer
}
#endif

#if defined(OPENBOOT_ACPI_CPUS) && !defined(OPENBOOT_ACPI_MADT)
#error "OPENBOOT_ACPI_CPUS needs OPENBOOT_ACPI_MADT"
#endif

#if defined(OPENBOOT_ACPI_CPUS) && defined(OPENBOOT_VGIC_SINGLE_CPU)
#error "OPENBOOT_ACPI_CPUS cannot be combined with OPENBOOT_VGIC_SINGLE_CPU"
#endif

#if defined(OPENBOOT_ACPI_CPUS)
EFI_STATUS
EFIAPI
InstallCpusSsdt (
  IN EFI_ACPI_TABLE_PROTOCOL  *Acpi
  )
{
  CONST OPENBOOT_CPUPERF_EXTENSION  *Cp;
  EFI_STATUS                        Status;
  EFI_ACPI_DESCRIPTION_HEADER       *Table;

  Cp = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_CPUPERF);
  if (Cp == NULL) {
    return EFI_SUCCESS;   // no record (default image or a table the producer refused): no devices, the boot continues
  }
  DEBUG ((DEBUG_INFO, "OpenBootAcpiDxe: cpus ssdt %u ACPI0007 devices\n", Cp->CpuCount));
  Status = CpusSsdtBuild (Cp, &Table);
  if (EFI_ERROR (Status)) return Status;
  Status = AcpiInstall (Acpi, Table);   // frees the pool buffer
#if defined(OPENBOOT_ACPI_CPPC)
  if (!EFI_ERROR (Status)) {
    //
    // \_SB._OSC granting CPPC (CpusOscSsdtBuild): without it Windows grants no CPPC revision and never reads the _CPC window. Not
    // fatal: no table (record without a usable CPPC window) or a failed install is the same as before, a boot without _OSC.
    //
    if (!EFI_ERROR (CpusOscSsdtBuild (Cp, &Table))) {
      if (EFI_ERROR (AcpiInstall (Acpi, Table))) {
        DEBUG ((DEBUG_WARN, "OpenBootAcpiDxe: cpus osc ssdt: install failed, no _OSC\n"));
      } else {
        DEBUG ((DEBUG_INFO, "OpenBootAcpiDxe: cpus osc ssdt installed (CPPC grant, trace at 0x%lx)\n", Cp->CppcBase + CPUS_OSC_TRACE_OFFSET));
      }
    }
  }
#endif
  return Status;
}
#endif

#if defined(OPENBOOT_ACPI_PPTT) && !defined(OPENBOOT_ACPI_CPUS)
#error "OPENBOOT_ACPI_PPTT needs OPENBOOT_ACPI_CPUS"
#endif

// _CPC and _PSD (CpuSsdt.c) live in the CPUS SSDT; the flag only has an effect with it.
#if defined(OPENBOOT_ACPI_CPPC) && !defined(OPENBOOT_ACPI_CPUS)
#error "OPENBOOT_ACPI_CPPC needs OPENBOOT_ACPI_CPUS"
#endif

// InstallPptt (and its MADT cross-check) lives in Pptt.c so that the host test can run it.

EFI_STATUS
EFIAPI
OpenBootAcpiInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  CONST OPENBOOT_SMP_EXTENSION  *Smp;
  CONST OPENBOOT_AIC_EXTENSION  *Aic;
#if defined(OPENBOOT_ACPI_MADT)
  CONST OPENBOOT_VXHCI_EXTENSION  *Vx;
  CONST OPENBOOT_VANS_EXTENSION   *Vans;
  CONST OPENBOOT_NVME_EXTENSION   *Nvme;
#endif
  EFI_STATUS                    Status;

  Smp = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_SMP);
  Aic = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_AIC);
  if ((Smp == NULL) || (Aic == NULL) || (Aic->VectorCount < Smp->CpuCount)) {
    return EFI_UNSUPPORTED;
  }
  Status = gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&mAcpi);
  if (EFI_ERROR (Status)) return Status;
  Status = InstallFadt ();
  if (EFI_ERROR (Status)) return Status;

#if defined(OPENBOOT_ACPI_MADT)
  //
  // The virtual-GIC build: the timers are vGIC PPIs, the GTDT is always there.
  //
  Status = InstallGtdt (mAcpi, Aic);
  if (EFI_ERROR (Status)) return Status;
#else
  //
  // GTDT only with a hardware-confirmed timer source; otherwise stay absent.
  //
  if ((Aic->TimerFlags & OPENBOOT_AIC_TIMER_VALID) != 0) {
    Status = InstallGtdt (mAcpi, Aic);
    if (EFI_ERROR (Status)) return Status;
  }
#endif

#if defined(OPENBOOT_ACPI_MADT)
  // Publishes the virtual-GIC MADT; never AIC MMIO relabeled as GIC.
  Status = InstallMadt (mAcpi);
  if (EFI_ERROR (Status)) return Status;

  // The EL2-emulated xHCI, when the launch published one.
  Vx = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_VXHCI);
  if (Vx != NULL) {
    DEBUG ((DEBUG_INFO, "OpenBootAcpiDxe: vxhci ssdt base 0x%lx size 0x%lx intid %u\n",
            Vx->Base, Vx->Size, Vx->Intid));
    Status = InstallVxhciSsdt (mAcpi, Vx);
    if (EFI_ERROR (Status)) return Status;
  }

  // The EL2-mediated NVMe window (vANS): NVM0, bound only by obans.sys. No record, no node.
  Vans = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_VANS);
  if (Vans != NULL) {
    DEBUG ((DEBUG_INFO, "OpenBootAcpiDxe: vans ssdt base 0x%lx size 0x%x intid %u cca %u\n",
            Vans->Base, Vans->Size, Vans->Intid, Vans->Cca));
    Status = InstallVansSsdt (mAcpi, Vans);
    if (EFI_ERROR (Status)) return Status;
  }

  // The guest-owned real ANS (NATIVE NVME record): NVM1, bound only by the guest's ANS driver. Never together with NVM0 (the validator refuses
  // both records). Without NATIVE the NVME record describes no node.
  Nvme = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_NVME);
  if ((Nvme != NULL) && ((Nvme->Flags & OPENBOOT_NVME_F_NATIVE) != 0) && (Vans == NULL)) {
    DEBUG ((DEBUG_INFO, "OpenBootAcpiDxe: native ans ssdt nvme 0x%lx asc 0x%lx sart 0x%lx flags 0x%x\n",
            Nvme->NvmeBase, Nvme->AscBase, Nvme->SartBase, Nvme->Flags));
    Status = InstallNativeAnsSsdt (mAcpi, Nvme);
    if (EFI_ERROR (Status)) return Status;
  }

  // The passed-through xHCI controllers (USBPT): XHC<port> nodes. No record, no table.
  Status = InstallUsbptSsdt (mAcpi);
  if (EFI_ERROR (Status)) return Status;

  // The N1 module's Bluetooth function (WLAN_BOOT): MCFG, the PCI0 host bridge, and the firmware hand-over at ReadyToBoot. No record, no
  // table; a record or table that is not taken leaves the boot as it was (never fatal).
  Status = InstallWlanPt (mAcpi);
  if (EFI_ERROR (Status)) return Status;

  // The Apple GPU (AGX): GPU0/DSP0 nodes. No record, no table.
  Status = InstallAgxSsdt (mAcpi);
  if (EFI_ERROR (Status)) return Status;

  // The SMC telemetry thermal zones (SMC_TELEM images): the type 30 record's window, served by EL2. No record, no table; a record or table that is not taken leaves the boot as
  // it was (never fatal: the temperatures are monitoring only).
  Status = InstallSmcTelemSsdt (mAcpi);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "OpenBootAcpiDxe: smc telemetry ssdt: %r, no thermal zones\n", Status));
  }

  // The battery and AC adapter of the same window, never fatal either.
  Status = InstallSmcBatterySsdt (mAcpi);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "OpenBootAcpiDxe: smc battery ssdt: %r, no battery\n", Status));
  }

#if defined(OPENBOOT_ACPI_CPUS)
  // The ACPI0007 processor devices (C000..), from the CPUPERF record. No record, no table.
  Status = InstallCpusSsdt (mAcpi);
  if (EFI_ERROR (Status)) return Status;
#endif

#if defined(OPENBOOT_ACPI_PPTT)
  // The processor topology (package, per-cluster L2 and cluster nodes, one leaf per CPU), from the CPUPERF record. No record, no table.
  Status = InstallPptt (mAcpi);
  if (EFI_ERROR (Status)) return Status;
#endif
#endif

#if defined(OPENBOOT_ACPI_DBG2) || defined(OPENBOOT_KD_VUART)
  return InstallDbg2 ();
#else
  return EFI_SUCCESS;
#endif
}
