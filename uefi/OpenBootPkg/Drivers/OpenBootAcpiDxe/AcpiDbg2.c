/** @file
  DBG2 for the Apple Samsung S5L-family debug UART.

  The Samsung uart0 register model (32-bit UFSTAT/UTXH/URXH) matches no
  standard DBG2 serial subtype, so no table is published by default. When the
  explicit build flag OPENBOOT_ACPI_DBG2 is set, this generator emits a DBG2
  with an OpenBoot-private OEM subtype for the Samsung console selected by the
  stage-1 handoff producer (OPENBOOT_SERIAL_EXTENSION, Flags
  OPENBOOT_SERIAL_SAMSUNG):

    PortType    EFI_ACPI_DBG2_PORT_TYPE_SERIAL (0x8000)
    PortSubtype OPENBOOT_DBG2_PORT_SUBTYPE_SAMSUNG_UART (0xE501)

  0xE501 is assigned by OpenBoot in the private/experimental range. It is not
  a Microsoft-allocated subtype and must not be claimed as one; Windows
  kdcom-class dispatch for it is a separate, unresolved decision
  (uefi/notes/serial-debug.md, win/debug/kdcom-samsung/README.md). The dockchannel
  console never produces DBG2 here: its register model is not characterized.

  GAS per the AppleSamsungSerial reference notes: AddressSpaceId SystemMemory
  (0), RegisterBitWidth 32, RegisterBitOffset 0, AccessSize DWORD (3),
  Address from the serial extension (uart0 PA 0x505200000); DBG2 device
  AddressSize 0x4000. No 16550/PL011/SAM5250 subtype is ever emitted.

  OPENBOOT_KD_VUART (second, independent flag): the guest's emulated debug UART of a KD_VUART image (openboot/src/kdvuart.h; the serial record carries
  Flags OPENBOOT_SERIAL_VUART_PL011 / _SBSA and UartBase = the stage-2 window) is published with the STANDARD Microsoft-defined DBG2 subtypes so that kdcom
  drives it with no vendor DLL:

    PortType    EFI_ACPI_DBG2_PORT_TYPE_SERIAL (0x8000)
    PortSubtype 0x0003 ARM PL011, or 0x000E ARM SBSA generic UART (32-bit-or-narrower access)
    GAS         SystemMemory, 32-bit registers, DWORD access, Address = window, AddressSize 0x1000
    Namespace   "." (the UART has no ACPI namespace object, the DBG2 convention for such a port)

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#if defined(OPENBOOT_ACPI_DBG2) || defined(OPENBOOT_KD_VUART)

#include <PiDxe.h>
#include <IndustryStandard/Acpi65.h>
#include <IndustryStandard/DebugPort2Table.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/AcpiTable.h>
#include "AcpiTable.h"

#define OPENBOOT_DBG2_PORT_SUBTYPE_SAMSUNG_UART  0xE501
#define OPENBOOT_DBG2_UART_ADDRESS_SIZE          0x4000

#pragma pack(1)
typedef struct {
  EFI_ACPI_DEBUG_PORT_2_DESCRIPTION_TABLE         Header;
  EFI_ACPI_DBG2_DEBUG_DEVICE_INFORMATION_STRUCT   Device;
  EFI_ACPI_6_5_GENERIC_ADDRESS_STRUCTURE              Gas;
  UINT32                                          AddressSize;
} OPENBOOT_DBG2_TABLE;
#pragma pack()

#ifdef OPENBOOT_KD_VUART
#define OPENBOOT_DBG2_VUART_SIZE  0x1000

#pragma pack(1)
typedef struct {
  EFI_ACPI_DEBUG_PORT_2_DESCRIPTION_TABLE         Header;
  EFI_ACPI_DBG2_DEBUG_DEVICE_INFORMATION_STRUCT   Device;
  EFI_ACPI_6_5_GENERIC_ADDRESS_STRUCTURE              Gas;
  UINT32                                          AddressSize;
  CHAR8                                           Namespace[2];
} OPENBOOT_DBG2_VUART_TABLE;
#pragma pack()

STATIC
EFI_STATUS
InstallDbg2Vuart (
  CONST OPENBOOT_SERIAL_EXTENSION  *Serial
  )
{
  OPENBOOT_DBG2_VUART_TABLE  *Table;
  EFI_ACPI_TABLE_PROTOCOL    *Acpi;
  EFI_STATUS                 Status;
  UINT16                     DeviceLength;

  DeviceLength = (UINT16)(sizeof (Table->Device) + sizeof (Table->Gas) +
                          sizeof (Table->AddressSize) + sizeof (Table->Namespace));
  Table = AllocateZeroPool (sizeof (*Table));
  if (Table == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  AcpiHeader (
    &Table->Header.Header,
    SIGNATURE_32 ('D', 'B', 'G', '2'),
    sizeof (*Table),
    EFI_ACPI_DEBUG_PORT_2_TABLE_REVISION
    );
  Table->Header.OffsetDbgDeviceInfo = OFFSET_OF (OPENBOOT_DBG2_VUART_TABLE, Device);
  Table->Header.NumberDbgDeviceInfo = 1;

  Table->Device.Revision                        = EFI_ACPI_DBG2_DEBUG_DEVICE_INFORMATION_STRUCT_REVISION;
  Table->Device.Length                          = DeviceLength;
  Table->Device.NumberofGenericAddressRegisters = 1;
  Table->Device.NameSpaceStringLength           = sizeof (Table->Namespace);
  Table->Device.NameSpaceStringOffset           =
    (UINT16)(OFFSET_OF (OPENBOOT_DBG2_VUART_TABLE, Namespace) - OFFSET_OF (OPENBOOT_DBG2_VUART_TABLE, Device));
  Table->Device.OemDataLength                   = 0;
  Table->Device.OemDataOffset                   = DeviceLength;
  Table->Device.PortType                        = EFI_ACPI_DBG2_PORT_TYPE_SERIAL;
  Table->Device.PortSubtype                     =
    (Serial->Flags == OPENBOOT_SERIAL_VUART_SBSA) ? 0x000E : 0x0003;
  Table->Device.BaseAddressRegisterOffset =
    (UINT16)(OFFSET_OF (OPENBOOT_DBG2_VUART_TABLE, Gas) - OFFSET_OF (OPENBOOT_DBG2_VUART_TABLE, Device));
  Table->Device.AddressSizeOffset =
    (UINT16)(OFFSET_OF (OPENBOOT_DBG2_VUART_TABLE, AddressSize) - OFFSET_OF (OPENBOOT_DBG2_VUART_TABLE, Device));

  Table->Gas.AddressSpaceId    = EFI_ACPI_6_5_SYSTEM_MEMORY;
  Table->Gas.RegisterBitWidth  = 32;
  Table->Gas.RegisterBitOffset = 0;
  Table->Gas.AccessSize        = EFI_ACPI_6_5_DWORD;
  Table->Gas.Address           = Serial->UartBase;
  Table->AddressSize           = OPENBOOT_DBG2_VUART_SIZE;
  Table->Namespace[0]          = '.';
  Table->Namespace[1]          = 0;

  Status = gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&Acpi);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  return AcpiInstall (Acpi, Table);
}
#endif // OPENBOOT_KD_VUART

EFI_STATUS
InstallDbg2 (
  VOID
  )
{
  CONST OPENBOOT_SERIAL_EXTENSION  *Serial;
#ifdef OPENBOOT_ACPI_DBG2
  OPENBOOT_DBG2_TABLE              *Table;
  UINT16                           DeviceLength;
#endif

  Serial = (CONST VOID *)OpenBootHandoffFindExtension (
                            OpenBootHandoffGet (), OPENBOOT_EXT_SERIAL);
#ifdef OPENBOOT_KD_VUART
  if ((Serial != NULL) &&
      ((Serial->Flags == OPENBOOT_SERIAL_VUART_PL011) || (Serial->Flags == OPENBOOT_SERIAL_VUART_SBSA)))
  {
    return InstallDbg2Vuart (Serial);
  }
#endif
#ifndef OPENBOOT_ACPI_DBG2
  return EFI_SUCCESS;
#else
  if ((Serial == NULL) || (Serial->Flags != OPENBOOT_SERIAL_SAMSUNG)) {
    return EFI_SUCCESS;
  }

  DeviceLength = (UINT16)(sizeof (Table->Device) + sizeof (Table->Gas) +
                          sizeof (Table->AddressSize));
  Table = AllocateZeroPool (sizeof (*Table));
  if (Table == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  AcpiHeader (
    &Table->Header.Header,
    SIGNATURE_32 ('D', 'B', 'G', '2'),
    sizeof (*Table),
    EFI_ACPI_DEBUG_PORT_2_TABLE_REVISION
    );
  Table->Header.OffsetDbgDeviceInfo = OFFSET_OF (OPENBOOT_DBG2_TABLE, Device);
  Table->Header.NumberDbgDeviceInfo = 1;

  Table->Device.Revision                          =
    EFI_ACPI_DBG2_DEBUG_DEVICE_INFORMATION_STRUCT_REVISION;
  Table->Device.Length                            = DeviceLength;
  Table->Device.NumberofGenericAddressRegisters   = 1;
  Table->Device.NameSpaceStringLength             = 0;
  Table->Device.NameSpaceStringOffset             = DeviceLength;
  Table->Device.OemDataLength                     = 0;
  Table->Device.OemDataOffset                     = DeviceLength;
  Table->Device.PortType                          = EFI_ACPI_DBG2_PORT_TYPE_SERIAL;
  Table->Device.PortSubtype                       =
    OPENBOOT_DBG2_PORT_SUBTYPE_SAMSUNG_UART;
  Table->Device.BaseAddressRegisterOffset =
    (UINT16)(OFFSET_OF (OPENBOOT_DBG2_TABLE, Gas) -
             OFFSET_OF (OPENBOOT_DBG2_TABLE, Device));
  Table->Device.AddressSizeOffset =
    (UINT16)(OFFSET_OF (OPENBOOT_DBG2_TABLE, AddressSize) -
             OFFSET_OF (OPENBOOT_DBG2_TABLE, Device));

  Table->Gas.AddressSpaceId    = EFI_ACPI_6_5_SYSTEM_MEMORY;
  Table->Gas.RegisterBitWidth  = 32;
  Table->Gas.RegisterBitOffset = 0;
  Table->Gas.AccessSize        = EFI_ACPI_6_5_DWORD;
  Table->Gas.Address           = Serial->UartBase;

  Table->AddressSize = OPENBOOT_DBG2_UART_ADDRESS_SIZE;

  {
    EFI_ACPI_TABLE_PROTOCOL  *Acpi;
    EFI_STATUS               Status;

    Status = gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&Acpi);
    if (EFI_ERROR (Status)) return Status;
    return AcpiInstall (Acpi, Table);
  }
#endif // OPENBOOT_ACPI_DBG2
}

#endif // OPENBOOT_ACPI_DBG2 || OPENBOOT_KD_VUART
