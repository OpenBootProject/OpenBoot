/** @file
  The Thunderbolt SSDT driver (OPENBOOT_ACPI_TB FDs only): the iasl output of TbAcpi.asl, checked and installed once.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#ifndef OPENBOOT_TB_ACPI_DXE_H_
#define OPENBOOT_TB_ACPI_DXE_H_

#include <Uefi.h>
#include <IndustryStandard/Acpi.h>
#include <Protocol/AcpiTable.h>
#include <OpenBootHandoff.h>

#define TBACPI_SIGNATURE     SIGNATURE_32 ('S', 'S', 'D', 'T')
#define TBACPI_OEM_TABLE_ID  SIGNATURE_64 ('T', 'B', 'A', 'C', 'P', 'I', ' ', ' ')

//
// Sentinels found by TbAcpiPatch, per port (index 2 and 3 used): TBN Interrupt descriptors (31 expected), ATC ones (5), TBEN and hpm-live (1 each).
//
typedef struct {
  UINT32    Tbn[4];
  UINT32    Atc[4];
  UINT32    En[4];
  UINT32    Hpm[4];
#ifdef OPENBOOT_ACPI_TB_DP
  UINT32    Dp[4];    // DP event line descriptors (sentinel index 40): exactly 1 per port 2 and 3
#endif
} TBACPI_PATCH_COUNTS;

extern CONST UINT8  mTbAcpiAml[];
extern CONST UINTN  mTbAcpiAmlSize;

#ifdef OPENBOOT_ACPI_TB_DP
//
// The same table compiled with -D OB_TB_DP (OPENBOOT_ACPI_TB_DP FDs): TBN _CRS index 31 = the DP event line (sentinel index 40), _DSD "dp-regs".
//
extern CONST UINT8  mTbAcpiAmlDp[];
extern CONST UINTN  mTbAcpiAmlDpSize;
#endif

/**
  Header check of the compiled-in table: signature SSDT, OEM table id "TBACPI  ", Length equal to Size, the 8-bit sum of all bytes 0.
**/
EFI_STATUS
TbAcpiCheckTable (
  IN CONST UINT8  *Aml,
  IN UINTN        Size
  );

/**
  The record check of TbAcpiPatch: type, size, version, three ports in order, every forwarding port on the fixed block (512 + 64 * (port - 1),
  HPM line + 30, 25 / 4 / 1 lines), port 1 never enabled or forwarded. EFI_UNSUPPORTED otherwise.
**/
EFI_STATUS
TbAcpiRecordCheck (
  IN CONST OPENBOOT_TB_EXTENSION  *Tb
  );

/**
  Replace every sentinel of the table (TbAcpiPatch.c) with the record's value and recompute the checksum. EFI_UNSUPPORTED (bad record),
  EFI_NOT_FOUND (a sentinel count is not the expected one, or a sentinel names a port other than 2 / 3: Aml unchanged), EFI_INVALID_PARAMETER.
  Counts (optional) receives what was found.
**/
EFI_STATUS
TbAcpiPatch (
  IN OUT UINT8                        *Aml,
  IN     UINTN                        Size,
  IN     CONST OPENBOOT_TB_EXTENSION  *Tb,
  OUT    TBACPI_PATCH_COUNTS          *Counts OPTIONAL
  );

/**
  Install Aml once through Acpi, patched from the type-23 record Tb (TbAcpiPatch). Refused (EFI_UNSUPPORTED, nothing installed) without the SMP
  and AIC handoff records (the same rule OpenBootAcpiDxe applies to its own tables) or without a valid Tb (no record, no table; EFI_NOT_FOUND when
  the table's sentinels do not match); EFI_ALREADY_STARTED after one successful install; a failed install returns its status and
  leaves the driver able to try again. Never fatal to the boot.
**/
EFI_STATUS
TbAcpiInstall (
  IN EFI_ACPI_TABLE_PROTOCOL       *Acpi,
  IN CONST OPENBOOT_SMP_EXTENSION  *Smp,
  IN CONST OPENBOOT_AIC_EXTENSION  *Aic,
  IN CONST OPENBOOT_TB_EXTENSION   *Tb,
  IN CONST UINT8                   *Aml,
  IN UINTN                         Size,
  OUT UINTN                        *TableKey
  );

#endif
