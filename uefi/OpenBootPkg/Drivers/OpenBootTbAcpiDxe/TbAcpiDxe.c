/** @file
  Installs the Thunderbolt SSDT (TbAcpi.asl: \_SB.TBN1/TBN2 OBTB0001, ATC1/ATC2 OBAC0001, PCI1/PCI2 hidden host bridges; ports 2 and 3,
  port 1 never described). The addresses are the M5 Pro's as in the ASL; the INTIDs, TBEN and hpm-live are patched from the handoff record
  OPENBOOT_EXT_THUNDERBOLT (type 23, TbAcpiPatch.c), the plan EL2 built its forwarder rows from: no record, no table.

  Present only in an OPENBOOT_ACPI_TB=1 FD, which build.sh and the dsc refuse without OPENBOOT_ACPI_MADT.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include "TbAcpiDxe.h"
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/UefiBootServicesTableLib.h>

STATIC BOOLEAN  mTbAcpiInstalled;

EFI_STATUS
TbAcpiCheckTable (
  IN CONST UINT8  *Aml,
  IN UINTN        Size
  )
{
  CONST EFI_ACPI_DESCRIPTION_HEADER  *Hdr;
  UINT8                              Sum;
  UINTN                              Index;

  if ((Aml == NULL) || (Size < sizeof (EFI_ACPI_DESCRIPTION_HEADER))) {
    return EFI_INVALID_PARAMETER;
  }
  Hdr = (CONST EFI_ACPI_DESCRIPTION_HEADER *)Aml;
  if ((Hdr->Signature != TBACPI_SIGNATURE) || (Hdr->OemTableId != TBACPI_OEM_TABLE_ID) || (Hdr->Length != Size)) {
    return EFI_INVALID_PARAMETER;
  }
  Sum = 0;
  for (Index = 0; Index < Size; Index++) {
    Sum = (UINT8)(Sum + Aml[Index]);
  }
  return (Sum == 0) ? EFI_SUCCESS : EFI_CRC_ERROR;
}

EFI_STATUS
TbAcpiInstall (
  IN EFI_ACPI_TABLE_PROTOCOL       *Acpi,
  IN CONST OPENBOOT_SMP_EXTENSION  *Smp,
  IN CONST OPENBOOT_AIC_EXTENSION  *Aic,
  IN CONST OPENBOOT_TB_EXTENSION   *Tb,
  IN CONST UINT8                   *Aml,
  IN UINTN                         Size,
  OUT UINTN                        *TableKey
  )
{
  EFI_STATUS  Status;
  UINTN       Key;
  VOID        *Copy;

  if ((Acpi == NULL) || (TableKey == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  *TableKey = 0;
  if (mTbAcpiInstalled) {
    return EFI_ALREADY_STARTED;
  }
  //
  // Same precondition as OpenBootAcpiDxe: without the SMP and AIC records there is no MADT / DSDT set this table belongs to.
  //
  if ((Smp == NULL) || (Aic == NULL) || (Aic->VectorCount < Smp->CpuCount)) {
    return EFI_UNSUPPORTED;
  }
  Status = TbAcpiCheckTable (Aml, Size);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  //
  // no record, no table: the INTIDs are the record's (the forwarder rows EL2 built from the same plan)
  //
  Status = TbAcpiRecordCheck (Tb);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  //
  // InstallAcpiTable takes a writable buffer (and copies it): hand it a pool copy of the read-only array, patched, freed afterwards.
  //
  Copy = AllocateCopyPool (Size, Aml);
  if (Copy == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  Status = TbAcpiPatch (Copy, Size, Tb, NULL);
  if (EFI_ERROR (Status)) {
    FreePool (Copy);
    return Status;
  }
  Key    = 0;
  Status = Acpi->InstallAcpiTable (Acpi, Copy, Size, &Key);
  FreePool (Copy);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  mTbAcpiInstalled = TRUE;
  *TableKey        = Key;
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
OpenBootTbAcpiInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_ACPI_TABLE_PROTOCOL  *Acpi;
  EFI_STATUS               Status;
  UINTN                    Key;

#ifdef OPENBOOT_ACPI_TB_DP
 #define TB_AML       mTbAcpiAmlDp
 #define TB_AML_SIZE  mTbAcpiAmlDpSize
#else
 #define TB_AML       mTbAcpiAml
 #define TB_AML_SIZE  mTbAcpiAmlSize
#endif

  Status = gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&Acpi);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "OpenBootTbAcpiDxe: no ACPI table protocol: %r\n", Status));
    return Status;
  }
  Status = TbAcpiInstall (
             Acpi,
             (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_SMP),
             (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_AIC),
             (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_THUNDERBOLT),
             TB_AML,
             TB_AML_SIZE,
             &Key
             );
  DEBUG ((
    EFI_ERROR (Status) ? DEBUG_ERROR : DEBUG_INFO,
    "OpenBootTbAcpiDxe: TB SSDT (%u bytes) %a: %r\n",
    (UINT32)TB_AML_SIZE,
    EFI_ERROR (Status) ? "not installed" : "installed",
    Status
    ));
#ifdef OPENBOOT_ACPI_TB_DP
  if (!EFI_ERROR (Status)) {
    CONST OPENBOOT_TB_EXTENSION  *Tb = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_THUNDERBOLT);

    DEBUG ((
      DEBUG_INFO,
      "TbAcpi: DP event lines p2 %u p3 %u\n",
      (Tb != NULL) ? Tb->Port[1].DpIntid : 0,
      (Tb != NULL) ? Tb->Port[2].DpIntid : 0
      ));
    (VOID)Tb;
  }
#endif
  return Status;
}
