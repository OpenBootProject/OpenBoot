/** @file
  Helpers shared by the OpenBoot ACPI table generators.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#ifndef OPENBOOT_ACPI_TABLE_H_
#define OPENBOOT_ACPI_TABLE_H_

#include <PiDxe.h>
#include <IndustryStandard/Acpi65.h>
#include <Protocol/AcpiTable.h>
#include <OpenBootHandoff.h>

UINT8
EFIAPI
AcpiChecksum (
  IN CONST VOID  *Table,
  IN UINTN       Length
  );

VOID
EFIAPI
AcpiHeader (
  OUT EFI_ACPI_DESCRIPTION_HEADER  *Header,
  IN UINT32                        Signature,
  IN UINT32                        Length,
  IN UINT8                         Revision
  );

EFI_STATUS
EFIAPI
AcpiInstall (
  IN EFI_ACPI_TABLE_PROTOCOL  *Acpi,
  IN VOID                     *Table
  );

/**
  The AGX SSDT (SsdtAgx.c, design 8.1 as amended by design 14 item 5): \_SB.GPU0 (one QWord window, three level SPIs, the _DSM
  region table) and \_SB.DSP0 (display-only node, no _CRS), from the OPENBOOT_EXT_AGX record. The DXE installs it only in
  OPENBOOT_ACPI_MADT builds and only when the record exists; without the record there is no table and no behaviour change.

  @retval EFI_SUCCESS            *Table is a pool buffer the caller frees: SSDT, revision 2, OemId "OPENBT", OemTableId "AGX     ",
                                 OemRevision 1, checksum valid.
  @retval EFI_NOT_FOUND          Ext is NULL (no record): no table, *Table is NULL.
  @retval EFI_INVALID_PARAMETER  Table is NULL, or the record is malformed (type, size, version, an empty or wrapping window, an
                                 INTID outside the SPI range 32..1019, two equal INTIDs); *Table is NULL.
**/
EFI_STATUS
EFIAPI
SsdtAgxBuild (
  IN CONST OPENBOOT_AGX_EXTENSION   *Ext,
  OUT EFI_ACPI_DESCRIPTION_HEADER   **Table
  );

/**
  SsdtAgxBuild plus the type 29 record of AGX_GUEST images (task H). Guest NULL builds exactly the table SsdtAgxBuild builds. With a valid record:
  OPENBOOT_AGX_GUEST_F_GFX1_RO adds `_DSM` function 2 (one 16-byte {base, size} Buffer, bit 2 of the function 0 mask; function 1 is unchanged),
  Fw1IntidCount != 0 adds that many Interrupt descriptors to GPU0 `_CRS` AFTER the three of the type-18 record.

  @retval EFI_INVALID_PARAMETER  as SsdtAgxBuild, or the type 29 record is malformed (type, size, version, unknown flags, an unaligned or empty pair,
                                 a count that does not match the flag, an INTID outside 32..1019 or equal to another INTID of the node).
**/
EFI_STATUS
EFIAPI
SsdtAgxBuildEx (
  IN CONST OPENBOOT_AGX_EXTENSION        *Ext,
  IN CONST OPENBOOT_AGX_GUEST_EXTENSION  *Guest OPTIONAL,
  OUT EFI_ACPI_DESCRIPTION_HEADER        **Table
  );

/**
  SsdtAgxBuildEx plus the type 30 record of SMC_TELEM images: a valid record adds `_DSM` function 3 (one 16-byte {base, size} Buffer, the SMC telemetry window; bit 3 of the
  function 0 mask) to GPU0. Telem NULL builds exactly the table SsdtAgxBuildEx builds; functions 1 and 2 are untouched.

  @retval EFI_INVALID_PARAMETER  as SsdtAgxBuildEx, or the type 30 record is malformed (type, size, version, page version, a window that is not 4 KiB, unaligned or wraps).
**/
EFI_STATUS
EFIAPI
SsdtAgxBuildEx3 (
  IN CONST OPENBOOT_AGX_EXTENSION        *Ext,
  IN CONST OPENBOOT_AGX_GUEST_EXTENSION  *Guest OPTIONAL,
  IN CONST OPENBOOT_SMCTELEM_EXTENSION   *Telem OPTIONAL,
  OUT EFI_ACPI_DESCRIPTION_HEADER        **Table
  );

//
// The SMC telemetry thermal zones (SmcTelemSsdt.c): \_TZ.TZCP/TZGP/TZS0/TZS1/TZAM/TZBT/TZSD/TZWF read the channels of the EL2-served window of the OPENBOOT_EXT_SMCTELEM record
// (type 30, SMC_TELEM images). Table "SMCTEL  " (OemId "OPENBT", revision 2), source SmcTelem.asl; the OperationRegion address in the blob is the QWORD at byte
// SMCTELEM_ADDR_OFFSET (checked against iasl output by uefi/tests/test_smctelem_ssdt.c). EFI_NOT_FOUND for a NULL record, EFI_INVALID_PARAMETER for a malformed one
// (type, size, version, page version, a window that is not 4 KiB, unaligned or wrapping), *Table NULL on any error.
//
#define SMCTELEM_ADDR_OFFSET  68U

EFI_STATUS
EFIAPI
SmcTelemSsdtBuild (
  IN CONST OPENBOOT_SMCTELEM_EXTENSION  *Telem,
  OUT EFI_ACPI_DESCRIPTION_HEADER       **Table
  );

//
// The battery, AC adapter and lid over the same window (SmcBatterySsdt.c): \_SB.BAT0 (PNP0C0A), \_SB.AC0 (ACPI0003) and \_SB.LID0 (PNP0C0D). Table "SMCBAT  " (OemId "OPENBT", revision 2), source
// SmcBattery.asl, installed with the thermal zones; \_SB.BNTF of this table is called by their TZCP._TMP. Same record rules and return values as SmcTelemSsdtBuild.
//
#define SMCBAT_ADDR_OFFSET  52U
// The interrupt of the Generic Event Device \_SB.GEDB in SmcBattery.asl: openboot/src/smc_telem.h SMCT_EV_INTID (the reason it is free is there).
#define SMCBAT_GED_INTID    149U

EFI_STATUS
EFIAPI
SmcBatterySsdtBuild (
  IN CONST OPENBOOT_SMCTELEM_EXTENSION  *Telem,
  OUT EFI_ACPI_DESCRIPTION_HEADER       **Table
  );

#endif
