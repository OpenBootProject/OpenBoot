/** @file
  Helpers shared by the OpenBoot ACPI table generators.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiDxe.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include "AcpiTable.h"

UINT8
EFIAPI
AcpiChecksum (
  IN CONST VOID  *Table,
  IN UINTN       Length
  )
{
  CONST UINT8  *Bytes;
  UINT8        Sum;
  UINTN        Index;

  Bytes = Table;
  Sum = 0;
  for (Index = 0; Index < Length; ++Index) Sum = (UINT8)(Sum + Bytes[Index]);
  return (UINT8)(0U - Sum);
}

VOID
EFIAPI
AcpiHeader (
  OUT EFI_ACPI_DESCRIPTION_HEADER  *Header,
  IN UINT32                        Signature,
  IN UINT32                        Length,
  IN UINT8                         Revision
  )
{
  Header->Signature = Signature;
  Header->Length = Length;
  Header->Revision = Revision;
  CopyMem (Header->OemId, "OPENBT", 6);
  CopyMem (&Header->OemTableId, "M5UEFI  ", 8);
  Header->OemRevision = 1;
  CopyMem (&Header->CreatorId, "OBUE", 4);
  Header->CreatorRevision = 1;
  Header->Checksum = 0;
  Header->Checksum = AcpiChecksum (Header, Length);
}

EFI_STATUS
EFIAPI
AcpiInstall (
  IN EFI_ACPI_TABLE_PROTOCOL  *Acpi,
  IN VOID                     *Table
  )
{
  EFI_STATUS                    Status;
  UINTN                         Key;
  EFI_ACPI_DESCRIPTION_HEADER  *Header;

  Header = Table;
  if (Header->Signature != EFI_ACPI_6_5_FIRMWARE_ACPI_CONTROL_STRUCTURE_SIGNATURE) {
    Header->Checksum = 0;
    Header->Checksum = AcpiChecksum (Header, Header->Length);
  }
  Status = Acpi->InstallAcpiTable (Acpi, Table, Header->Length, &Key);
  FreePool (Table);
  return Status;
}
