/** @file
  Internal interfaces shared by the OpenBoot ACPI DXE sources.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#ifndef OPENBOOT_ACPI_DXE_H_
#define OPENBOOT_ACPI_DXE_H_

#include <PiDxe.h>
#include <IndustryStandard/Acpi65.h>
#include <Protocol/AcpiTable.h>
#include <Library/OpenBootHandoffLib.h>

#if defined(OPENBOOT_ACPI_MADT)
EFI_STATUS
InstallMadt (
  IN EFI_ACPI_TABLE_PROTOCOL  *Acpi
  );

//
// The SSDT that describes the EL2-emulated xHCI (Ssdt.c): XHC0 under \_SB with a 64 KiB window and one level SPI.
//
// Builds the SSDT into a pool buffer the caller frees: signature SSDT, revision 2, OemId "OPENBT",
// OemTableId "VXHCI   ", OemRevision 1, checksum valid.
EFI_STATUS
EFIAPI
VxhciSsdtBuild (
  IN CONST OPENBOOT_VXHCI_EXTENSION  *Vx,
  OUT EFI_ACPI_DESCRIPTION_HEADER    **Table
  );

EFI_STATUS
EFIAPI
InstallVxhciSsdt (
  IN EFI_ACPI_TABLE_PROTOCOL           *Acpi,
  IN CONST OPENBOOT_VXHCI_EXTENSION    *Vx
  );

//
// The SSDT that describes the EL2-emulated NVMe window (vANS, Ssdt.c): NVM0 under \_SB, _HID "OBNV0001" (no _CID, so only obans.sys
// binds), the record's window and level SPI, _CCA from the record. A table of its own, next to the xHCI one: signature SSDT,
// revision 2, OemId "OPENBT", OemTableId "VANS    ", OemRevision 1, checksum valid. Cca above 1 is refused.
//
EFI_STATUS
EFIAPI
VansSsdtBuild (
  IN CONST OPENBOOT_VANS_EXTENSION  *Vans,
  OUT EFI_ACPI_DESCRIPTION_HEADER   **Table
  );

EFI_STATUS
EFIAPI
InstallVansSsdt (
  IN EFI_ACPI_TABLE_PROTOCOL          *Acpi,
  IN CONST OPENBOOT_VANS_EXTENSION    *Vans
  );

//
// The SSDT of the guest-owned real ANS (OPENBOOT_EXT_NVME with OPENBOOT_NVME_F_NATIVE, Ssdt.c): NVM1 under \_SB, _HID "OBNV0002" (no _CID), _UID 0,
// _CCA from OPENBOOT_NVME_F_CCA, _CRS of the NVMe BAR, the ASC, the SART and the EL2 info page (the OPENBOOT_NVME_NATIVE_* sizes, in this order), then
// one level SPI when the INTID field of Flags is not 0. OemTableId "ANSN    ". A record without NATIVE, or with Flags bits that are not
// defined, is refused (EFI_INVALID_PARAMETER); the installer does nothing for it.
//
EFI_STATUS
EFIAPI
NativeAnsSsdtBuild (
  IN CONST OPENBOOT_NVME_EXTENSION  *Nvme,
  OUT EFI_ACPI_DESCRIPTION_HEADER   **Table
  );

EFI_STATUS
EFIAPI
InstallNativeAnsSsdt (
  IN EFI_ACPI_TABLE_PROTOCOL          *Acpi,
  IN CONST OPENBOOT_NVME_EXTENSION    *Nvme
  );

//
// The N1 module's Bluetooth function (OPENBOOT_EXT_WLAN, WlanPt.c): MCFG of the record's ECAM window, the SSDT "WLANPT  " of the PCI0 host
// bridge and its device BT00, and the ReadyToBoot hand-over of the module's firmware file to EL2. No record: nothing. A record or table that is
// not taken is logged and the boot goes on (EFI_SUCCESS).
//
EFI_STATUS
EFIAPI
InstallWlanPt (
  IN EFI_ACPI_TABLE_PROTOCOL  *Acpi
  );

//
// The SPI count of the GIC MSI frame the MADT publishes for a WLAN record (Madt.c), and the one the firmware hand-over reports to EL2 (WlanPt.c):
// the record's MsiSpiCount (0 = OPENBOOT_WLAN_MSI_SPI_COUNT). 0 = no frame: the record has none, or its count would end above OPENBOOT_WLAN_MSI_SPI_END.
//
STATIC inline
UINT32
OpenBootWlanMsiSpiCount (
  IN CONST OPENBOOT_WLAN_EXTENSION  *Wlan
  )
{
  UINT32  Count;

  if ((Wlan == NULL) || ((Wlan->Flags & OPENBOOT_WLAN_HAS_MSI_FRAME) == 0) || (Wlan->EcamBase == 0)) {
    return 0;
  }
  Count = (Wlan->MsiSpiCount != 0) ? Wlan->MsiSpiCount : OPENBOOT_WLAN_MSI_SPI_COUNT;
  return ((UINT64)OPENBOOT_WLAN_MSI_SPI_BASE + Count <= OPENBOOT_WLAN_MSI_SPI_END) ? Count : 0;
}

//
// The SSDT of the passed-through controllers (USBPT, Ssdt.c): one table "USBPT   " (OemId "OPENBT", revision 2). Each OPENBOOT_EXT_USBPT
// record of Kind 0 is a device XHC<Port>: _HID the EISAID PNP0D10 (Hid 0) or PNP0D15 (Hid 1) as an integer, _UID the port, _CCA from the
// record, the record's window and level SPI, the USB _DSM; no _CID, no power methods. The two Kind 1 (MTP) records, Port 0 = the mailbox
// window and Port 1 = the DockChannel window, are one device MTP0: _HID the string "OBHD0001" (Hid 2, no _CID), _UID 0, _CCA 0, _STA 0x0F,
// a _CRS of the two non-cacheable windows in Port order and, only when Port 0's Intid is not 0, one level SPI; no _DSM. A Kind from 2 up is
// skipped. Count 0, no Kind 0 or Kind 1 record, a duplicate Kind 0 port, Port above 7, Size 0, a wrapping window, Cca or Hid above 1, and for
// Kind 1: a Version other than 1, a Port other than 0 and 1 or a repeated one, a lone window, Hid other than 2, Cca or Reserved other than 0,
// an Intid on Port 1 or on Port 0 outside 0 and 32..1019, are refused with *Table NULL.
//
EFI_STATUS
EFIAPI
UsbptSsdtBuild (
  IN CONST OPENBOOT_USBPT_EXTENSION  *CONST  *Records,
  IN UINTN                                   Count,
  OUT EFI_ACPI_DESCRIPTION_HEADER            **Table
  );

// Collects the handoff's Kind 0 and Kind 1 USBPT records, builds the table and installs it once; no record, no table.
EFI_STATUS
EFIAPI
InstallUsbptSsdt (
  IN EFI_ACPI_TABLE_PROTOCOL  *Acpi
  );

//
// The SSDT of the ACPI0007 processor devices (CpuSsdt.c, OPENBOOT_ACPI_CPUS): table "CPUS    " (OemId "OPENBT", revision 2), under \_SB
// one Device (C%03X) per guest CPU i of the OPENBOOT_EXT_CPUPERF record, Name (_HID, "ACPI0007") and Name (_UID, i), where i is the
// MADT AcpiProcessorUid. Cp NULL, CpuCount 0 or above 18 is refused with *Table NULL. The record is validated by the handoff library
// before this runs; its cluster data is not used here.
//
EFI_STATUS
EFIAPI
CpusSsdtBuild (
  IN CONST OPENBOOT_CPUPERF_EXTENSION  *Cp,
  OUT EFI_ACPI_DESCRIPTION_HEADER      **Table
  );

#if defined(OPENBOOT_ACPI_CPPC)
//
// The \_SB._OSC SSDT (CpuSsdt.c, only with OPENBOOT_ACPI_CPPC): table "OSC     " (OemId "OPENBT", revision 2), source CpusOsc.asl.
// Built for a record with OPENBOOT_CPUPERF_CPPC_VALID that the _CPC objects can describe and whose window holds the trace words;
// any other valid call is EFI_UNSUPPORTED (no table, no _OSC), NULL arguments or a record without CPPC_VALID EFI_INVALID_PARAMETER,
// *Table NULL on any error. The four trace DWORDs live at CppcBase + CPUS_OSC_TRACE_OFFSET (inside the trapped window, past the 16
// CPU blocks); the OperationRegion address in the blob is the QWORD at byte CPUS_OSC_ADDR_OFFSET (checked against iasl output by
// uefi/tests/test_cppc_osc.c).
//
#define CPUS_OSC_TRACE_OFFSET  0xFC0U
#define CPUS_OSC_TRACE_SIZE    0x10U
#define CPUS_OSC_ADDR_OFFSET   0x34U

EFI_STATUS
EFIAPI
CpusOscSsdtBuild (
  IN CONST OPENBOOT_CPUPERF_EXTENSION  *Cp,
  OUT EFI_ACPI_DESCRIPTION_HEADER      **Table
  );
#endif

// Finds the handoff's CPUPERF record, builds the table and installs it once; no record, no table, EFI_SUCCESS.
EFI_STATUS
EFIAPI
InstallCpusSsdt (
  IN EFI_ACPI_TABLE_PROTOCOL  *Acpi
  );

//
// The PPTT (Pptt.c, OPENBOOT_ACPI_PPTT, needs OPENBOOT_ACPI_CPUS): revision 3, OemId "OPENBT", OemTableId "PPTT    ". One physical
// package node, per cluster of the OPENBOOT_EXT_CPUPERF record an L2 cache node (Size = L2CacheSize, CacheId k + 1) followed by the
// cluster node that owns it, then one leaf per guest CPU whose AcpiProcessorId is the MADT AcpiProcessorUid and whose parent is the
// node of cluster CpuCluster[i]. Cp NULL, CpuCount 0 or above 18, ClusterCount 0 or above 4, or a CpuCluster entry at or above
// ClusterCount is refused with *Table NULL. The pool buffer is the caller's.
//
EFI_STATUS
EFIAPI
PpttBuild (
  IN CONST OPENBOOT_CPUPERF_EXTENSION  *Cp,
  OUT EFI_ACPI_DESCRIPTION_HEADER      **Table
  );

// Finds the handoff's CPUPERF record, builds the table and installs it once; no record, no table, EFI_SUCCESS. The record's CpuCluster[i]
// must equal MPIDR Aff1 of the SMP record's CPU i for every CPU of the record (the MADT's cluster notion); a mismatch installs no table and
// returns EFI_SUCCESS (defined in Pptt.c).
EFI_STATUS
EFIAPI
InstallPptt (
  IN EFI_ACPI_TABLE_PROTOCOL  *Acpi
  );
#endif

#endif
