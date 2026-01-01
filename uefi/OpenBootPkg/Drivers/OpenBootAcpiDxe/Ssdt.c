/** @file
  The SSDT that describes the EL2-emulated xHCI (OPENBOOT_EXT_VXHCI), built with AmlLib. Flag-gated with the MADT:
  the virtual-GIC build is the only one with an EL2 that can serve the window.

  The ASL it encodes:
    Scope (\_SB) { Device (XHC0) {
      Name (_HID, EISAID ("PNP0D10"))
      Name (_UID, 0)
      Name (_CCA, 1)
      Method (_STA, 0) { Return (0x0F) }
      Name (_CRS, ResourceTemplate () {
        QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                     0, Base, Base + Size - 1, 0, Size)
        Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { Intid } })
      Method (_DSM, 4) {                                  // the USB _DSM, hand-written AML (AmlLib has no If/LEqual)
        If (LEqual (Arg0, ToUUID ("ce2ee385-00e6-48cb-9f05-2edb927c4899"))) {
          If (LEqual (Arg2, 0)) { Return (Buffer (1) {0x41}) }   // functions 0 and 6
          If (LEqual (Arg2, 6)) { Return (1) }                   // 32-bit register access not required
        }
        Return (Buffer (1) {0}) } } }

  The vANS record (OPENBOOT_EXT_VANS) gets a table of its own, VansSsdtBuild, the same shape with _HID "OBNV0001" (no _CID) under \_SB.NVM0:
    Device (NVM0) { Name (_HID, "OBNV0001") Name (_UID, 0) Name (_CCA, Cca) Method (_STA, 0) { Return (0x0F) }
      Name (_CRS, ResourceTemplate () { QWordMemory (... Base, Base + Size - 1 ...) Interrupt (...) { Intid } }) }

  The same table also carries Device (NVM1) { Name (_HID, "OBNV0002") Name (_UID, 0) Method (_STA, 0) { Return (0x0F) } } with no resources: the
  placeholder that lets Windows install obansn on the mediator image (see VansSsdtBuild).

  The guest-owned real ANS (OPENBOOT_EXT_NVME with OPENBOOT_NVME_F_NATIVE) gets NativeAnsSsdtBuild, OemTableId "ANSN    ": \_SB.NVM1, _HID "OBNV0002",
  _CCA from the record, a _CRS of four QWordMemory windows (NVMe BAR, ASC, SART, EL2 info page) and an Interrupt when the INTID field of Flags is set.

  _HID is the EISAID itself, the form the Raspberry Pi 4 UEFI ships; the first build had the vendor id OBTX0001 with _CID
  PNP0D10 and Windows enumerated the node but installed no driver (devnode problem 28, no service).

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include "OpenBootAcpiDxe.h"
#include "AcpiTable.h"

#if defined(OPENBOOT_ACPI_MADT)

#include <Library/AmlLib/AmlLib.h>
#include <Library/BaseMemoryLib.h>

#define VXHCI_EISAID_PNP0D10  0x100DD041U
#define USBPT_EISAID_PNP0D10  0x100DD041U
#define USBPT_EISAID_PNP0D15  0x150DD041U

/* The _DSM method as AML. The table header and this method form a tiny SSDT that AmlLib parses, so its tree node can move into
 * the device and the PkgLengths and the table length stay AmlLib's. The scalar returns are an Integer (function 6) and
 * one-byte Buffers (the function bitmask), as ACPI wants for _DSM. */
static CONST UINT8  mDsmMethod[] = {
  0x14, 0x37, '_', 'D', 'S', 'M', 0x04,                          // Method (_DSM, 4, NotSerialized), PkgLength 55
  0xA0, 0x2A,                                                    // If, PkgLength 42
    0x93, 0x68,                                                  //   LEqual (Arg0,
    0x11, 0x13, 0x0A, 0x10,                                      //     Buffer (16) ToUUID
      0x85, 0xE3, 0x2E, 0xCE, 0xE6, 0x00, 0xCB, 0x48,            //       ce2ee385-00e6-48cb-
      0x9F, 0x05, 0x2E, 0xDB, 0x92, 0x7C, 0x48, 0x99,            //       9f05-2edb927c4899)
    0xA0, 0x0A, 0x93, 0x6A, 0x00,                                //   If (LEqual (Arg2, 0))
      0xA4, 0x11, 0x04, 0x0A, 0x01, 0x41,                        //     Return (Buffer (1) {0x41})
    0xA0, 0x07, 0x93, 0x6A, 0x0A, 0x06,                          //   If (LEqual (Arg2, 6))
      0xA4, 0x01,                                                //     Return (One)
  0xA4, 0x11, 0x04, 0x0A, 0x01, 0x00                             // Return (Buffer (1) {0})
};

STATIC
EFI_STATUS
VxhciAddDsm (
  IN AML_OBJECT_NODE_HANDLE  Device
  )
{
  EFI_STATUS                   Status;
  UINT8                        Fragment[sizeof (EFI_ACPI_DESCRIPTION_HEADER) + sizeof (mDsmMethod)] = { 0 };
  EFI_ACPI_DESCRIPTION_HEADER  *Header;
  AML_ROOT_NODE_HANDLE         FragRoot;
  AML_NODE_HANDLE              Method;

  Header            = (EFI_ACPI_DESCRIPTION_HEADER *)Fragment;
  Header->Signature = EFI_ACPI_6_5_SECONDARY_SYSTEM_DESCRIPTION_TABLE_SIGNATURE;
  Header->Length    = sizeof (Fragment);
  Header->Revision  = 2;
  CopyMem (Header->OemId, "OPENBT", sizeof (Header->OemId));
  Header->OemTableId = SIGNATURE_64 ('F', 'R', 'A', 'G', ' ', ' ', ' ', ' ');
  CopyMem (Fragment + sizeof (EFI_ACPI_DESCRIPTION_HEADER), mDsmMethod, sizeof (mDsmMethod));
  Header->Checksum = AcpiChecksum (Header, Header->Length);

  FragRoot = NULL;
  Status   = AmlParseDefinitionBlock (Header, &FragRoot);
  if (EFI_ERROR (Status)) return Status;
  Method = NULL;
  Status = AmlFindNode (FragRoot, "_DSM", &Method);
  if (!EFI_ERROR (Status) && (Method == NULL)) Status = EFI_NOT_FOUND;
  if (!EFI_ERROR (Status)) Status = AmlDetachNode (Method);
  if (!EFI_ERROR (Status)) Status = AmlAttachNode (Device, Method);
  AmlDeleteTree (FragRoot);   // the method moved out of it
  return Status;
}

/* What the nodes share after their _HID: _UID, _CCA, _STA 0x0F and an empty _CRS (returned in Crs). */
STATIC
EFI_STATUS
AddCommonProperties (
  IN  AML_OBJECT_NODE_HANDLE  Device,
  IN  UINT32                  Uid,
  IN  UINT32                  Cca,
  OUT AML_OBJECT_NODE_HANDLE  *Crs
  )
{
  EFI_STATUS  Status;

  Status = AmlCodeGenNameInteger ("_UID", Uid, Device, NULL);
  if (EFI_ERROR (Status)) return Status;
  Status = AmlCodeGenNameInteger ("_CCA", Cca, Device, NULL);
  if (EFI_ERROR (Status)) return Status;
  Status = AmlCodeGenMethodRetInteger ("_STA", 0x0F, 0, FALSE, 0, Device, NULL);
  if (EFI_ERROR (Status)) return Status;
  return AmlCodeGenNameResourceTemplate ("_CRS", Device, Crs);
}

/* One window as a non-cacheable QWord memory resource of the _CRS. */
STATIC
EFI_STATUS
AddWindow (
  IN AML_OBJECT_NODE_HANDLE  Crs,
  IN UINT64                  Base,
  IN UINT64                  Size
  )
{
  return AmlCodeGenRdQWordMemory (
           TRUE,                    // ResourceConsumer
           TRUE,                    // PosDecode
           TRUE,                    // MinFixed
           TRUE,                    // MaxFixed
           AmlMemoryNonCacheable,
           TRUE,                    // ReadWrite
           0,                       // granularity
           Base,
           Base + Size - 1,
           0,                       // translation
           Size,
           0,
           NULL,
           AmlAddressRangeMemory,
           TRUE,                    // TypeStatic (TTP bit clear)
           Crs,
           NULL
           );
}

/* One level, active-high, exclusive SPI of the _CRS. */
STATIC
EFI_STATUS
AddInterrupt (
  IN AML_OBJECT_NODE_HANDLE  Crs,
  IN UINT32                  Intid
  )
{
  return AmlCodeGenRdInterrupt (
           TRUE,                      // ResourceConsumer
           FALSE,                     // Level
           FALSE,                     // ActiveHigh
           FALSE,                     // Exclusive
           &Intid,
           1,
           Crs,
           NULL
           );
}

/* What the single-window nodes (XHC<n>, XHC0, NVM0) share after their _HID: the common properties, the window and one level SPI. */
STATIC
EFI_STATUS
AddWindowProperties (
  IN AML_OBJECT_NODE_HANDLE  Device,
  IN UINT32                  Uid,
  IN UINT32                  Cca,
  IN UINT64                  Base,
  IN UINT64                  Size,
  IN UINT32                  Intid
  )
{
  EFI_STATUS              Status;
  AML_OBJECT_NODE_HANDLE  Crs;

  Status = AddCommonProperties (Device, Uid, Cca, &Crs);
  if (EFI_ERROR (Status)) return Status;
  Status = AddWindow (Crs, Base, Size);
  if (EFI_ERROR (Status)) return Status;
  return AddInterrupt (Crs, Intid);
}

EFI_STATUS
EFIAPI
VxhciSsdtBuild (
  IN CONST OPENBOOT_VXHCI_EXTENSION  *Vx,
  OUT EFI_ACPI_DESCRIPTION_HEADER    **Table
  )
{
  EFI_STATUS              Status;
  AML_ROOT_NODE_HANDLE    Root;
  AML_OBJECT_NODE_HANDLE  Scope;
  AML_OBJECT_NODE_HANDLE  Device;
  EFI_ACPI_DESCRIPTION_HEADER  *Out;
  UINT32                  Intid;

  if ((Vx == NULL) || (Table == NULL) || (Vx->Size == 0) || (Vx->Base > MAX_UINT64 - Vx->Size)) {
    return EFI_INVALID_PARAMETER;
  }
  *Table = NULL;
  Intid  = Vx->Intid;
  Root   = NULL;

  Status = AmlCodeGenDefinitionBlock ("SSDT", "OPENBT", "VXHCI   ", 1, &Root);
  if (EFI_ERROR (Status)) return Status;

  Status = AmlCodeGenScope ("\\_SB_", Root, &Scope);
  if (EFI_ERROR (Status)) goto Fail;
  Status = AmlCodeGenDevice ("XHC0", Scope, &Device);
  if (EFI_ERROR (Status)) goto Fail;
  Status = AmlCodeGenNameInteger ("_HID", VXHCI_EISAID_PNP0D10, Device, NULL);
  if (EFI_ERROR (Status)) goto Fail;
  Status = AddWindowProperties (Device, 0, 1, Vx->Base, Vx->Size, Intid);
  if (EFI_ERROR (Status)) goto Fail;
  Status = VxhciAddDsm (Device);
  if (EFI_ERROR (Status)) goto Fail;

  Status = AmlSerializeDefinitionBlock (Root, &Out);
  if (EFI_ERROR (Status)) goto Fail;
  AmlDeleteTree (Root);

  // The serializer's header revision is not the contract: SSDT revision 2, checksum recomputed.
  if (Out->Revision != 2) {
    Out->Revision = 2;
  }
  Out->Checksum = 0;
  Out->Checksum = AcpiChecksum (Out, Out->Length);
  *Table        = Out;
  return EFI_SUCCESS;

Fail:
  AmlDeleteTree (Root);
  return Status;
}

EFI_STATUS
EFIAPI
InstallVxhciSsdt (
  IN EFI_ACPI_TABLE_PROTOCOL           *Acpi,
  IN CONST OPENBOOT_VXHCI_EXTENSION    *Vx
  )
{
  EFI_STATUS                   Status;
  EFI_ACPI_DESCRIPTION_HEADER  *Table;

  Status = VxhciSsdtBuild (Vx, &Table);
  if (EFI_ERROR (Status)) return Status;
  return AcpiInstall (Acpi, Table);   // frees the pool buffer
}

EFI_STATUS
EFIAPI
VansSsdtBuild (
  IN CONST OPENBOOT_VANS_EXTENSION  *Vans,
  OUT EFI_ACPI_DESCRIPTION_HEADER   **Table
  )
{
  EFI_STATUS                   Status;
  AML_ROOT_NODE_HANDLE         Root;
  AML_OBJECT_NODE_HANDLE       Scope;
  AML_OBJECT_NODE_HANDLE       Device;
  EFI_ACPI_DESCRIPTION_HEADER  *Out;
  UINT32                       Intid;

  if ((Vans == NULL) || (Table == NULL) || (Vans->Size == 0) || (Vans->Base > MAX_UINT64 - Vans->Size) || (Vans->Cca > 1)) {
    return EFI_INVALID_PARAMETER;
  }
  *Table = NULL;
  Intid  = Vans->Intid;
  Root   = NULL;

  Status = AmlCodeGenDefinitionBlock ("SSDT", "OPENBT", "VANS    ", 1, &Root);
  if (EFI_ERROR (Status)) return Status;

  Status = AmlCodeGenScope ("\\_SB_", Root, &Scope);
  if (EFI_ERROR (Status)) goto Fail;
  Status = AmlCodeGenDevice ("NVM0", Scope, &Device);
  if (EFI_ERROR (Status)) goto Fail;
  Status = AmlCodeGenNameString ("_HID", "OBNV0001", Device, NULL);
  if (EFI_ERROR (Status)) goto Fail;
  Status = AddWindowProperties (Device, 0, Vans->Cca, Vans->Base, Vans->Size, Intid);
  if (EFI_ERROR (Status)) goto Fail;
  // NVM1: the placeholder of the native ANS disk (_HID "OBNV0002", present, no resources). With it Windows enumerates the device on the
  // mediator image and installs obansn on it the ordinary PnP way, so the native image finds a device that is already installed. The
  // driver finds no resources here and answers "not found"; the real NVM1 table (NativeAnsSsdtBuild) is published only under a native image.
  Status = AmlCodeGenDevice ("NVM1", Scope, &Device);
  if (EFI_ERROR (Status)) goto Fail;
  Status = AmlCodeGenNameString ("_HID", "OBNV0002", Device, NULL);
  if (EFI_ERROR (Status)) goto Fail;
  Status = AmlCodeGenNameInteger ("_UID", 0, Device, NULL);
  if (EFI_ERROR (Status)) goto Fail;
  Status = AmlCodeGenMethodRetInteger ("_STA", 0x0F, 0, FALSE, 0, Device, NULL);
  if (EFI_ERROR (Status)) goto Fail;

  Status = AmlSerializeDefinitionBlock (Root, &Out);
  if (EFI_ERROR (Status)) goto Fail;
  AmlDeleteTree (Root);

  Out->Revision = 2;
  Out->Checksum = 0;
  Out->Checksum = AcpiChecksum (Out, Out->Length);
  *Table        = Out;
  return EFI_SUCCESS;

Fail:
  AmlDeleteTree (Root);
  return Status;
}

EFI_STATUS
EFIAPI
InstallVansSsdt (
  IN EFI_ACPI_TABLE_PROTOCOL          *Acpi,
  IN CONST OPENBOOT_VANS_EXTENSION    *Vans
  )
{
  EFI_STATUS                   Status;
  EFI_ACPI_DESCRIPTION_HEADER  *Table;

  Status = VansSsdtBuild (Vans, &Table);
  if (EFI_ERROR (Status)) return Status;
  return AcpiInstall (Acpi, Table);   // frees the pool buffer
}

EFI_STATUS
EFIAPI
NativeAnsSsdtBuild (
  IN CONST OPENBOOT_NVME_EXTENSION  *Nvme,
  OUT EFI_ACPI_DESCRIPTION_HEADER   **Table
  )
{
  EFI_STATUS                   Status;
  AML_ROOT_NODE_HANDLE         Root;
  AML_OBJECT_NODE_HANDLE       Scope;
  AML_OBJECT_NODE_HANDLE       Device;
  AML_OBJECT_NODE_HANDLE       Crs;
  EFI_ACPI_DESCRIPTION_HEADER  *Out;
  UINT32                       Intid;

  if ((Nvme == NULL) || (Table == NULL) || ((Nvme->Flags & OPENBOOT_NVME_F_NATIVE) == 0) ||
      ((Nvme->Flags & ~OPENBOOT_NVME_F_KNOWN) != 0) ||
      (Nvme->NvmeBase > MAX_UINT64 - OPENBOOT_NVME_NATIVE_BAR_SIZE) ||
      (Nvme->AscBase > MAX_UINT64 - OPENBOOT_NVME_NATIVE_ASC_SIZE) ||
      (Nvme->SartBase > MAX_UINT64 - OPENBOOT_NVME_NATIVE_SART_SIZE))
  {
    return EFI_INVALID_PARAMETER;
  }
  *Table = NULL;
  Intid  = Nvme->Flags >> OPENBOOT_NVME_F_INTID_SHIFT;
  Root   = NULL;

  Status = AmlCodeGenDefinitionBlock ("SSDT", "OPENBT", "ANSN    ", 1, &Root);
  if (EFI_ERROR (Status)) return Status;

  Status = AmlCodeGenScope ("\\_SB_", Root, &Scope);
  if (EFI_ERROR (Status)) goto Fail;
  Status = AmlCodeGenDevice ("NVM1", Scope, &Device);
  if (EFI_ERROR (Status)) goto Fail;
  Status = AmlCodeGenNameString ("_HID", "OBNV0002", Device, NULL);
  if (EFI_ERROR (Status)) goto Fail;
  Status = AddCommonProperties (Device, 0, ((Nvme->Flags & OPENBOOT_NVME_F_CCA) != 0) ? 1 : 0, &Crs);
  if (EFI_ERROR (Status)) goto Fail;
  Status = AddWindow (Crs, Nvme->NvmeBase, OPENBOOT_NVME_NATIVE_BAR_SIZE);
  if (EFI_ERROR (Status)) goto Fail;
  Status = AddWindow (Crs, Nvme->AscBase, OPENBOOT_NVME_NATIVE_ASC_SIZE);
  if (EFI_ERROR (Status)) goto Fail;
  Status = AddWindow (Crs, Nvme->SartBase, OPENBOOT_NVME_NATIVE_SART_SIZE);
  if (EFI_ERROR (Status)) goto Fail;
  Status = AddWindow (Crs, OPENBOOT_NVME_NATIVE_INFO_BASE, OPENBOOT_NVME_NATIVE_INFO_SIZE);
  if (EFI_ERROR (Status)) goto Fail;
  if (Intid != 0) {
    Status = AddInterrupt (Crs, Intid);
    if (EFI_ERROR (Status)) goto Fail;
  }

  Status = AmlSerializeDefinitionBlock (Root, &Out);
  if (EFI_ERROR (Status)) goto Fail;
  AmlDeleteTree (Root);

  Out->Revision = 2;
  Out->Checksum = 0;
  Out->Checksum = AcpiChecksum (Out, Out->Length);
  *Table        = Out;
  return EFI_SUCCESS;

Fail:
  AmlDeleteTree (Root);
  return Status;
}

EFI_STATUS
EFIAPI
InstallNativeAnsSsdt (
  IN EFI_ACPI_TABLE_PROTOCOL          *Acpi,
  IN CONST OPENBOOT_NVME_EXTENSION    *Nvme
  )
{
  EFI_STATUS                   Status;
  EFI_ACPI_DESCRIPTION_HEADER  *Table;

  Status = NativeAnsSsdtBuild (Nvme, &Table);
  if (EFI_ERROR (Status)) return Status;
  return AcpiInstall (Acpi, Table);   // frees the pool buffer
}

EFI_STATUS
EFIAPI
UsbptSsdtBuild (
  IN CONST OPENBOOT_USBPT_EXTENSION  *CONST  *Records,
  IN UINTN                                   Count,
  OUT EFI_ACPI_DESCRIPTION_HEADER            **Table
  )
{
  EFI_STATUS                   Status;
  AML_ROOT_NODE_HANDLE         Root;
  AML_OBJECT_NODE_HANDLE       Scope;
  AML_OBJECT_NODE_HANDLE       Device;
  AML_OBJECT_NODE_HANDLE       Crs;
  EFI_ACPI_DESCRIPTION_HEADER  *Out;
  CONST OPENBOOT_USBPT_EXTENSION  *Rec;
  CONST OPENBOOT_USBPT_EXTENSION  *Mtp[2];
  UINTN                        Index;
  UINTN                        Nodes;
  UINT32                       Seen;
  UINT32                       MtpSeen;
  CHAR8                        Name[5] = { 'X', 'H', 'C', '0', 0 };

  if (Table == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  *Table = NULL;
  if ((Records == NULL) || (Count == 0)) {
    return EFI_INVALID_PARAMETER;
  }

  Seen    = 0;
  MtpSeen = 0;
  Nodes   = 0;
  Mtp[0]  = NULL;
  Mtp[1]  = NULL;
  for (Index = 0; Index < Count; Index++) {
    Rec = Records[Index];
    if (Rec == NULL) {
      return EFI_INVALID_PARAMETER;
    }
    if (Rec->Kind == OPENBOOT_USBPT_KIND_MTP) {
      // Kind 1: Port is the window index (0 mailbox, 1 DockChannel), each exactly once; the interrupt is Port 0's.
      if ((Rec->Version != OPENBOOT_USBPT_VERSION) || (Rec->Port > 1) || ((MtpSeen & (1U << Rec->Port)) != 0) ||
          (Rec->Hid != OPENBOOT_USBPT_HID_OBHD0001) || (Rec->Cca != 0) || (Rec->Reserved != 0) ||
          (Rec->Size == 0) || (Rec->Base > MAX_UINT64 - Rec->Size) ||
          ((Rec->Port == 0) ? ((Rec->Intid != 0) && ((Rec->Intid < 32) || (Rec->Intid > 1019))) : (Rec->Intid != 0)))
      {
        return EFI_INVALID_PARAMETER;
      }
      MtpSeen |= 1U << Rec->Port;
      Mtp[Rec->Port] = Rec;
      continue;
    }
    if (Rec->Kind != OPENBOOT_USBPT_KIND_XHCI) {
      continue;
    }
    if ((Rec->Port >= 8) || ((Seen & (1U << Rec->Port)) != 0) || (Rec->Size == 0) ||
        (Rec->Base > MAX_UINT64 - Rec->Size) || (Rec->Cca > 1) || (Rec->Hid > 1))
    {
      return EFI_INVALID_PARAMETER;
    }
    Seen |= 1U << Rec->Port;
    Nodes++;
  }
  if ((MtpSeen != 0) && (MtpSeen != 3)) {
    return EFI_INVALID_PARAMETER;         // one window alone is no device
  }
  if (MtpSeen != 0) {
    Nodes++;
  }
  if (Nodes == 0) {
    return EFI_INVALID_PARAMETER;
  }

  Root   = NULL;
  Status = AmlCodeGenDefinitionBlock ("SSDT", "OPENBT", "USBPT   ", 1, &Root);
  if (EFI_ERROR (Status)) return Status;
  Status = AmlCodeGenScope ("\\_SB_", Root, &Scope);
  if (EFI_ERROR (Status)) goto Fail;

  for (Index = 0; Index < Count; Index++) {
    Rec = Records[Index];
    if (Rec->Kind != OPENBOOT_USBPT_KIND_XHCI) {
      continue;
    }
    Name[3] = (CHAR8)('0' + Rec->Port);
    Status = AmlCodeGenDevice (Name, Scope, &Device);
    if (EFI_ERROR (Status)) goto Fail;
    // _HID as an integer, never with a _CID.
    Status = AmlCodeGenNameInteger ("_HID", (Rec->Hid == 0) ? USBPT_EISAID_PNP0D10 : USBPT_EISAID_PNP0D15, Device, NULL);
    if (EFI_ERROR (Status)) goto Fail;
    Status = AddWindowProperties (Device, Rec->Port, Rec->Cca, Rec->Base, Rec->Size, Rec->Intid);
    if (EFI_ERROR (Status)) goto Fail;
    Status = VxhciAddDsm (Device);
    if (EFI_ERROR (Status)) goto Fail;
  }

  if (MtpSeen != 0) {
    // MTP0: _HID the string "OBHD0001" (no _CID), _UID 0, _CCA 0, _STA 0x0F, _CRS = the mailbox window, the DockChannel window, and
    // Port 0's interrupt when it has one; no _DSM (obhid is not a USB function driver).
    Status = AmlCodeGenDevice ("MTP0", Scope, &Device);
    if (EFI_ERROR (Status)) goto Fail;
    Status = AmlCodeGenNameString ("_HID", "OBHD0001", Device, NULL);
    if (EFI_ERROR (Status)) goto Fail;
    Status = AddCommonProperties (Device, 0, 0, &Crs);
    if (EFI_ERROR (Status)) goto Fail;
    Status = AddWindow (Crs, Mtp[0]->Base, Mtp[0]->Size);
    if (EFI_ERROR (Status)) goto Fail;
    Status = AddWindow (Crs, Mtp[1]->Base, Mtp[1]->Size);
    if (EFI_ERROR (Status)) goto Fail;
    if (Mtp[0]->Intid != 0) {
      Status = AddInterrupt (Crs, Mtp[0]->Intid);
      if (EFI_ERROR (Status)) goto Fail;
    }
  }

  Status = AmlSerializeDefinitionBlock (Root, &Out);
  if (EFI_ERROR (Status)) goto Fail;
  AmlDeleteTree (Root);

  Out->Revision = 2;
  Out->Checksum = 0;
  Out->Checksum = AcpiChecksum (Out, Out->Length);
  *Table        = Out;
  return EFI_SUCCESS;

Fail:
  AmlDeleteTree (Root);
  return Status;
}

#endif
