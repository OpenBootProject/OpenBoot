/** @file
  GTDT generator.

  The virtual-GIC build (OPENBOOT_ACPI_MADT, Madt.c) always publishes it: the
  guest's generic timers are PPIs of the EL2 vGIC, not AIC lines (spec 6.5).
  EL2 delivers the EL1 physical timer (CNTP) as PPI 30 and the virtual timer
  (CNTV) as PPI 27, both level-triggered and active-high (flags 0).

  Without that build the table is gated on the confirmed handoff timer vector.
  The observation does not source any ARM generic-timer GSIV on T6050: the ADT has no
  armv8-timer node, `aic-timebase` has no interrupts property, and the per-core
  AIC vectors 69..148 have an UNRESOLVED purpose. The table is therefore
  emitted only when the stage-1 producer has measured a timer source and set
  OPENBOOT_AIC_TIMER_VALID in the AIC handoff extension. With the flag unset
  (the shipped default) no GTDT is installed and behavior is unchanged.

  Field semantics of the gated table, all sourced from the handoff extension:
  - NonSecurePL1TimerGSIV  = Aic->TimerVector (per-core vector, boot CPU).
  - All other timer slots (secure PL1, virtual, NS/virt PL2) stay zero: absent.
  - CntControl/CntReadBase stay zero: the Apple generic timer is CPU-sysreg
    only; there is no memory-mapped control frame in the observation evidence.
  - OPENBOOT_AIC_TIMER_EDGE maps to the GTDT edge-triggered flag; all other
    delivery characteristics stay at the ACPI default (level, active-high)
    until measured.

  GTDT carries no frequency: the guest reads CNTFRQ_EL0, 1 GHz on the M5
  (uefi/notes/timer-gtdt.md; the ADT's 24 MHz timebase-frequency is a
  different clock).

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiDxe.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/OpenBootHandoffLib.h>
#include "AcpiTable.h"

#if defined(OPENBOOT_ACPI_MADT)
#define GTDT_VGIC_CNTP_GSIV  30
#define GTDT_VGIC_CNTV_GSIV  27
#endif

EFI_STATUS
EFIAPI
InstallGtdt (
  IN EFI_ACPI_TABLE_PROTOCOL     *Acpi,
  IN CONST OPENBOOT_AIC_EXTENSION  *Aic
  )
{
  EFI_ACPI_6_5_GENERIC_TIMER_DESCRIPTION_TABLE  *Gtdt;

#if !defined(OPENBOOT_ACPI_MADT)
  if ((Aic == NULL) || (Aic->TimerVector == 0) ||
      ((Aic->TimerFlags & OPENBOOT_AIC_TIMER_VALID) == 0))
  {
    return EFI_UNSUPPORTED;
  }
#endif

  Gtdt = AllocateZeroPool (sizeof (*Gtdt));
  if (Gtdt == NULL) return EFI_OUT_OF_RESOURCES;

  AcpiHeader (&Gtdt->Header, EFI_ACPI_6_5_GENERIC_TIMER_DESCRIPTION_TABLE_SIGNATURE,
              sizeof (*Gtdt), EFI_ACPI_6_5_GENERIC_TIMER_DESCRIPTION_TABLE_REVISION);

  //
  // No memory-mapped counter control/read frame exists on this SoC.
  //
  Gtdt->CntControlBasePhysicalAddress = 0;
  Gtdt->CntReadBasePhysicalAddress = 0;

#if defined(OPENBOOT_ACPI_MADT)
  //
  // The vGIC PPIs; flags 0 is level-triggered, active-high. The secure and
  // hypervisor slots remain zero (timer absent).
  //
  Gtdt->NonSecurePL1TimerGSIV = GTDT_VGIC_CNTP_GSIV;
  Gtdt->VirtualTimerGSIV = GTDT_VGIC_CNTV_GSIV;
#else
  //
  // Only the confirmed non-secure EL1 physical timer is published. The secure,
  // virtual and hypervisor slots remain zero (timer absent).
  //
  Gtdt->NonSecurePL1TimerGSIV = Aic->TimerVector;
  if ((Aic->TimerFlags & OPENBOOT_AIC_TIMER_EDGE) != 0) {
    Gtdt->NonSecurePL1TimerFlags = EFI_ACPI_6_5_GTDT_TIMER_FLAG_TIMER_INTERRUPT_MODE;
  }
#endif

  Gtdt->PlatformTimerCount = 0;

  return AcpiInstall (Acpi, Gtdt);
}
