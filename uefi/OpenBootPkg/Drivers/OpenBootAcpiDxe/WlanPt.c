/** @file
  The N1 module's Bluetooth function, passed through by EL2 (OPENBOOT_EXT_WLAN, WLAN_BOOT images; openboot/src/wlan_boot.h).

  1. The firmware blob. EL2 has powered the module and trained its link at the launch; the module waits in its boot ROM for its firmware.
     At ReadyToBoot (the boot volume is connected by then) this file reads the ftab with its manifest (about 31 MiB) into 16 KiB-aligned
     pages, zero-padded to 16 KiB, and hands it to EL2 with `hvc #0` (x0 = the record's HvcFid, x1 = address, x2 = length, x3 = the MSI frame the MADT
     published: OPENBOOT_WLAN_FW_FRAME_TAG | SPI base << 16 | SPI count; EL2 refuses the hand-over when that is not the frame it serves).
     Which file: a record that carries the measured slot's pin (N1Size != 0, record version 2) names it: \EFI\OpenBoot\fw\n1-<16 hex digits of N1Pin>.bin
     on the file system of the partition whose unique GUID is EspGuid, of exactly N1Size bytes; no other file system is looked at. Without a pin a release
     image (OPENBOOT_WLAN_PIN_REQUIRED) loads nothing; a gate image keeps the old search for \EFI\OpenBoot\n1-firmware.bin on the first file system that has it.
     EL2 copies the blob out of the guest's pages and checks its sha256 against the slot before it uses a byte of it; this file decides only where to look. EL2 boots the module from it (about
     2 s) and answers 0 when the Bluetooth function is up. The pages are freed afterwards: EL2 has taken them out of the module's map.
     No file, or a refusal: the boot goes on without Bluetooth.
  2. The tables. MCFG names the record's ECAM window as segment 0, bus 0. The SSDT describes its host bridge and the one device on it:
       Scope (\_SB) { Device (PCI0) {
         Name (_HID, EISAID ("PNP0A08")) Name (_CID, EISAID ("PNP0A03")) Name (_UID, 0) Name (_SEG, 0) Name (_BBN, 0) Name (_CCA, 1)
         Method (_STA) { Return (0x0F) }
         Name (_CRS, ResourceTemplate () {
           WordBusNumber (ResourceProducer, MinFixed, MaxFixed, PosDecode, 0, 0, 0, 0, 1)
           QWordMemory (ResourceProducer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite, 0, BarBase, BarBase + BarSize - 1, 0, BarSize) })
         Device (BT00) { Name (_ADR, 0)
           Name (_DSD, Package () { ToUUID ("daffd814-6eba-4d8c-8a91-bc9bbf4aa301"), Package () {
             Package () { "apple,dma-offset", DmaOffset }, Package () { "apple,bd-address", BdAddr },
             and the same two as 32-bit halves "apple,dma-offset-lo/-hi", "apple,bd-address-lo/-hi" (ACPI.sys returns 32-bit integers) } }) } } }
     The window is exactly BAR0 of the function, so the only assignment the guest's PCI driver can make is the one EL2 made. The tables are
     published whether or not the module boots: before the hand-over, and after a failed one, the bus is empty (all-ones).

  SPDX-License-Identifier: BSD-2-Clause-Patent
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include "OpenBootAcpiDxe.h"
#include "AcpiTable.h"

#if defined(OPENBOOT_ACPI_MADT)

#include <Guid/EventGroup.h>
#include <Guid/FileInfo.h>
#include <IndustryStandard/MemoryMappedConfigurationSpaceAccessTable.h>
#include <Library/AmlLib/AmlLib.h>
#include <Library/ArmHvcLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Protocol/DevicePath.h>
#include <Protocol/SimpleFileSystem.h>

#define WLAN_EISAID_PNP0A08  0x080AD041U
#define WLAN_EISAID_PNP0A03  0x030AD041U
#define WLAN_FW_PATH         L"\\EFI\\OpenBoot\\n1-firmware.bin"
#define WLAN_FW_DIR_PATH     L"\\EFI\\OpenBoot\\fw\\n1-"   // + 16 hex digits + L".bin"
#define WLAN_FW_NAME_CHARS   64
#define WLAN_FW_MAX          0x1ff0000U   // EL2's IOVA room for the blob (wlan_boot.c IO_BLOB_MAX)
#define WLAN_FW_ALIGN        0x4000U

#pragma pack(1)
typedef struct {
  EFI_ACPI_MEMORY_MAPPED_CONFIGURATION_BASE_ADDRESS_TABLE_HEADER                           Header;
  EFI_ACPI_MEMORY_MAPPED_ENHANCED_CONFIGURATION_SPACE_BASE_ADDRESS_ALLOCATION_STRUCTURE    Segment;
} WLAN_MCFG;
#pragma pack()

STATIC CONST EFI_GUID  mDsdUuid = {
  0xdaffd814, 0x6eba, 0x4d8c, { 0x8a, 0x91, 0xbc, 0x9b, 0xbf, 0x4a, 0xa3, 0x01 }
};

STATIC OPENBOOT_WLAN_EXTENSION  mWlan;

STATIC
BOOLEAN
WlanGuidIsZero (
  IN CONST EFI_GUID  *Guid
  )
{
  STATIC CONST EFI_GUID  Zero = { 0, 0, 0, { 0, 0, 0, 0, 0, 0, 0, 0 } };

  return CompareMem (Guid, &Zero, sizeof (Zero)) == 0;
}
STATIC EFI_EVENT                mReadyToBoot;

#if !defined(OPENBOOT_ACPI_TB)
STATIC
EFI_STATUS
InstallWlanMcfg (
  IN EFI_ACPI_TABLE_PROTOCOL  *Acpi
  )
{
  WLAN_MCFG  *Mcfg;

  Mcfg = AllocateZeroPool (sizeof (*Mcfg));
  if (Mcfg == NULL) return EFI_OUT_OF_RESOURCES;
  AcpiHeader (&Mcfg->Header.Header, EFI_ACPI_6_5_PCI_EXPRESS_MEMORY_MAPPED_CONFIGURATION_SPACE_BASE_ADDRESS_DESCRIPTION_TABLE_SIGNATURE,
              sizeof (*Mcfg), EFI_ACPI_MEMORY_MAPPED_CONFIGURATION_SPACE_ACCESS_TABLE_REVISION);
  Mcfg->Segment.BaseAddress           = mWlan.EcamBase;
  Mcfg->Segment.PciSegmentGroupNumber = 0;
  Mcfg->Segment.StartBusNumber        = 0;
  Mcfg->Segment.EndBusNumber          = 0;
  return AcpiInstall (Acpi, Mcfg);   // frees the pool buffer
}
#endif
#if defined(OPENBOOT_ACPI_TB)
// The Thunderbolt PCIe root complexes of port 2 (apciec1; TbAcpi.asl PCI1, _SEG 2) and port 3 (apciec2; PCI2, _SEG 3): their ECAM windows (ADT reg row 0
// of each root), buses 0 .. 0x80 as the PCIx _CRS bus range. The same M5 Pro addresses the TB SSDT carries (docs-src/drivers/acpi-ids.md known gap: no
// hand-off record gates them). PCI1 / PCI2 are _STA 0 until obtb reveals them. apciec0 (port 1, segment 1) is never listed.
#define TB_MCFG_END_BUS    0x80
STATIC CONST struct {
  UINT64  EcamBase;
  UINT16  Segment;
} mTbMcfg[] = {
  { 0x1C60000000ULL, 2 },   // apciec1, port 2
  { 0x1C70000000ULL, 3 },   // apciec2, port 3
};

#pragma pack(1)
typedef struct {
  EFI_ACPI_MEMORY_MAPPED_CONFIGURATION_BASE_ADDRESS_TABLE_HEADER                           Header;
  EFI_ACPI_MEMORY_MAPPED_ENHANCED_CONFIGURATION_SPACE_BASE_ADDRESS_ALLOCATION_STRUCTURE    Segment[3];
} PCI_MCFG;
#pragma pack()

// The one MCFG of a TB build: the N1 function's window as segment 0 when its record is taken (HaveWlan), and the Thunderbolt root complexes as
// segments 2 and 3. Only one MCFG is allowed, so all go here (the WLAN-only InstallWlanMcfg above is the default image's and is not used then).
STATIC
EFI_STATUS
InstallPciMcfg (
  IN EFI_ACPI_TABLE_PROTOCOL  *Acpi,
  IN BOOLEAN                  HaveWlan
  )
{
  PCI_MCFG  *Mcfg;
  UINTN     N;
  UINTN     T;

  N    = 0;
  Mcfg = AllocateZeroPool (sizeof (*Mcfg));
  if (Mcfg == NULL) return EFI_OUT_OF_RESOURCES;
  if (HaveWlan) {
    Mcfg->Segment[N].BaseAddress           = mWlan.EcamBase;
    Mcfg->Segment[N].PciSegmentGroupNumber = 0;
    Mcfg->Segment[N].StartBusNumber        = 0;
    Mcfg->Segment[N].EndBusNumber          = 0;
    N++;
  }
  for (T = 0; T < ARRAY_SIZE (mTbMcfg); T++) {
    Mcfg->Segment[N].BaseAddress           = mTbMcfg[T].EcamBase;
    Mcfg->Segment[N].PciSegmentGroupNumber = mTbMcfg[T].Segment;
    Mcfg->Segment[N].StartBusNumber        = 0;
    Mcfg->Segment[N].EndBusNumber          = TB_MCFG_END_BUS;
    N++;
  }
  AcpiHeader (&Mcfg->Header.Header, EFI_ACPI_6_5_PCI_EXPRESS_MEMORY_MAPPED_CONFIGURATION_SPACE_BASE_ADDRESS_DESCRIPTION_TABLE_SIGNATURE,
              (UINT32)(sizeof (Mcfg->Header) + N * sizeof (Mcfg->Segment[0])), EFI_ACPI_MEMORY_MAPPED_CONFIGURATION_SPACE_ACCESS_TABLE_REVISION);
  return AcpiInstall (Acpi, Mcfg);   // frees the pool buffer
}
#endif

STATIC
EFI_STATUS
WlanSsdtBuild (
  OUT EFI_ACPI_DESCRIPTION_HEADER  **Table
  )
{
  EFI_STATUS                   Status;
  AML_ROOT_NODE_HANDLE         Root;
  AML_OBJECT_NODE_HANDLE       Scope;
  AML_OBJECT_NODE_HANDLE       Host;
  AML_OBJECT_NODE_HANDLE       Dev;
  AML_OBJECT_NODE_HANDLE       Crs;
  AML_OBJECT_NODE_HANDLE       Dsd;
  AML_OBJECT_NODE_HANDLE       Props;
  EFI_ACPI_DESCRIPTION_HEADER  *Out;
  UINT64                       BdAddr;
  UINTN                        Index;

  *Table = NULL;
  Root   = NULL;
  Status = AmlCodeGenDefinitionBlock ("SSDT", "OPENBT", "WLANPT  ", 1, &Root);
  if (EFI_ERROR (Status)) return Status;
  Status = AmlCodeGenScope ("\\_SB_", Root, &Scope);
  if (!EFI_ERROR (Status)) Status = AmlCodeGenDevice ("PCI0", Scope, &Host);
  if (!EFI_ERROR (Status)) Status = AmlCodeGenNameInteger ("_HID", WLAN_EISAID_PNP0A08, Host, NULL);
  if (!EFI_ERROR (Status)) Status = AmlCodeGenNameInteger ("_CID", WLAN_EISAID_PNP0A03, Host, NULL);
  if (!EFI_ERROR (Status)) Status = AmlCodeGenNameInteger ("_UID", 0, Host, NULL);
  if (!EFI_ERROR (Status)) Status = AmlCodeGenNameInteger ("_SEG", 0, Host, NULL);
  if (!EFI_ERROR (Status)) Status = AmlCodeGenNameInteger ("_BBN", 0, Host, NULL);
  if (!EFI_ERROR (Status)) Status = AmlCodeGenNameInteger ("_CCA", 1, Host, NULL);
  if (!EFI_ERROR (Status)) Status = AmlCodeGenMethodRetInteger ("_STA", 0x0F, 0, FALSE, 0, Host, NULL);
  if (!EFI_ERROR (Status)) Status = AmlCodeGenNameResourceTemplate ("_CRS", Host, &Crs);
  if (!EFI_ERROR (Status)) {
    Status = AmlCodeGenRdWordBusNumber (FALSE, TRUE, TRUE, TRUE, 0, 0, 0, 0, 1, 0, NULL, Crs, NULL);
  }
  if (!EFI_ERROR (Status)) {
    Status = AmlCodeGenRdQWordMemory (FALSE, TRUE, TRUE, TRUE, AmlMemoryNonCacheable, TRUE, 0, mWlan.BarBase,
                                      mWlan.BarBase + mWlan.BarSize - 1, 0, mWlan.BarSize, 0, NULL, AmlAddressRangeMemory, TRUE, Crs, NULL);
  }
  if (!EFI_ERROR (Status)) Status = AmlCodeGenDevice ("BT00", Host, &Dev);
  if (!EFI_ERROR (Status)) Status = AmlCodeGenNameInteger ("_ADR", 0, Dev, NULL);
  if (!EFI_ERROR (Status)) Status = AmlCodeGenNamePackage ("_DSD", Dev, &Dsd);
  if (!EFI_ERROR (Status)) Status = AmlAddDeviceDataDescriptorPackage (&mDsdUuid, Dsd, &Props);
  // Windows' ACPI.sys returns _DSD integers as 32 bits (IOCTL_ACPI_EVAL_METHOD and _V2 alike, obbt run wlan2-k8: the 2^40 offset read 0),
  // so each 64-bit value also goes out as its two 32-bit halves, "<name>-lo" and "<name>-hi".
  if (!EFI_ERROR (Status)) Status = AmlAddNameIntegerPackage ("apple,dma-offset", mWlan.DmaOffset, Props);
  if (!EFI_ERROR (Status)) Status = AmlAddNameIntegerPackage ("apple,dma-offset-lo", (UINT32)mWlan.DmaOffset, Props);
  if (!EFI_ERROR (Status)) Status = AmlAddNameIntegerPackage ("apple,dma-offset-hi", (UINT32)RShiftU64 (mWlan.DmaOffset, 32), Props);
  if (!EFI_ERROR (Status) && ((mWlan.Flags & OPENBOOT_WLAN_HAS_BDADDR) != 0)) {
    BdAddr = 0;
    for (Index = 0; Index < sizeof (mWlan.BdAddr); Index++) {
      BdAddr |= LShiftU64 (mWlan.BdAddr[Index], 8 * Index);
    }
    Status = AmlAddNameIntegerPackage ("apple,bd-address", BdAddr, Props);
    if (!EFI_ERROR (Status)) Status = AmlAddNameIntegerPackage ("apple,bd-address-lo", (UINT32)BdAddr, Props);
    if (!EFI_ERROR (Status)) Status = AmlAddNameIntegerPackage ("apple,bd-address-hi", (UINT32)RShiftU64 (BdAddr, 32), Props);
  }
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

/* EFI_FILE_INFO of an open file (pool memory), NULL on failure. */
STATIC
EFI_FILE_INFO *
FileHandleGetInfoLocal (
  IN EFI_FILE_PROTOCOL  *File
  )
{
  EFI_FILE_INFO  *Info;
  UINTN          Size;

  Size = 0;
  if (File->GetInfo (File, &gEfiFileInfoGuid, &Size, NULL) != EFI_BUFFER_TOO_SMALL) return NULL;
  Info = AllocatePool (Size);
  if ((Info != NULL) && EFI_ERROR (File->GetInfo (File, &gEfiFileInfoGuid, &Size, Info))) {
    FreePool (Info);
    Info = NULL;
  }
  return Info;
}

/* TRUE when the handle's device path has a GPT partition node with this unique GUID. */
STATIC
BOOLEAN
WlanFsIsEsp (
  IN EFI_HANDLE       Handle,
  IN CONST EFI_GUID  *Esp
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *Path;
  UINTN                     Length;

  if (EFI_ERROR (gBS->HandleProtocol (Handle, &gEfiDevicePathProtocolGuid, (VOID **)&Path)) || (Path == NULL)) {
    return FALSE;
  }
  while (Path->Type != END_DEVICE_PATH_TYPE) {
    Length = (UINTN)Path->Length[0] | ((UINTN)Path->Length[1] << 8);
    if (Length < sizeof (*Path)) {
      return FALSE;
    }
    if ((Path->Type == MEDIA_DEVICE_PATH) && (Path->SubType == MEDIA_HARDDRIVE_DP) && (Length >= sizeof (HARDDRIVE_DEVICE_PATH))) {
      CONST HARDDRIVE_DEVICE_PATH  *Hd = (CONST VOID *)Path;

      if ((Hd->SignatureType == SIGNATURE_TYPE_GUID) && CompareMem (Hd->Signature, Esp, sizeof (*Esp)) == 0) {
        return TRUE;
      }
    }
    Path = (EFI_DEVICE_PATH_PROTOCOL *)((UINT8 *)Path + Length);
  }
  return FALSE;
}

/* The firmware file's path from the record's pin: \EFI\OpenBoot\fw\n1-<16 lower-case hex digits>.bin */
STATIC
VOID
WlanPinPath (
  OUT CHAR16  Path[WLAN_FW_NAME_CHARS]
  )
{
  STATIC CONST CHAR16  Hex[] = L"0123456789abcdef";
  CHAR16               *P;
  UINTN                Index;

  P = Path;
  for (Index = 0; Index < sizeof (WLAN_FW_DIR_PATH) / sizeof (CHAR16) - 1; Index++) {
    *P++ = WLAN_FW_DIR_PATH[Index];
  }
  for (Index = 0; Index < sizeof (mWlan.N1Pin); Index++) {
    *P++ = Hex[mWlan.N1Pin[Index] >> 4];
    *P++ = Hex[mWlan.N1Pin[Index] & 15];
  }
  *P++ = L'.';
  *P++ = L'b';
  *P++ = L'i';
  *P++ = L'n';
  *P   = 0;
}

/* The blob into 16 KiB-aligned pages, zero past the file. With a pin in the record: only the pinned file, only on the ESP the pin names, exactly N1Size bytes.
 * Without one: nothing in a release image, and in a gate image the old search of the first file system that has the legacy name. */
STATIC
EFI_STATUS
WlanFwRead (
  OUT VOID   **Buffer,
  OUT UINTN  *Pages,
  OUT UINTN  *Length
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                       *Handles;
  UINTN                            Count;
  UINTN                            Index;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Vol;
  EFI_FILE_PROTOCOL                *File;
  EFI_FILE_INFO                    *Info;
  UINTN                            Size;
  BOOLEAN                          Pinned;
  CHAR16                           PinPath[WLAN_FW_NAME_CHARS];
  CONST CHAR16                     *Path;

  *Buffer = NULL;
  Pinned  = (mWlan.N1Size != 0);
  if (Pinned) {
    WlanPinPath (PinPath);
    Path = PinPath;
  } else if ((mWlan.Flags & OPENBOOT_WLAN_PIN_REQUIRED) != 0) {
    DEBUG ((DEBUG_WARN, "OpenBootAcpiDxe: wlan: the install slot pins no N1 firmware: nothing is loaded\n"));
    return EFI_NOT_FOUND;
  } else {
    Path = WLAN_FW_PATH;
  }
  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) return Status;
  Status = EFI_NOT_FOUND;
  for (Index = 0; Index < Count && *Buffer == NULL; Index++) {
    if (Pinned && !WlanFsIsEsp (Handles[Index], &mWlan.EspGuid)) {
      continue;
    }
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) ||
        EFI_ERROR (Fs->OpenVolume (Fs, &Vol)))
    {
      continue;
    }
    if (EFI_ERROR (Vol->Open (Vol, &File, (CHAR16 *)Path, EFI_FILE_MODE_READ, 0))) {
      Vol->Close (Vol);
      continue;
    }
    Info = FileHandleGetInfoLocal (File);
    if ((Info != NULL) && (Info->FileSize >= WLAN_FW_ALIGN) && (Info->FileSize <= WLAN_FW_MAX) && (!Pinned || (Info->FileSize == mWlan.N1Size))) {
      Size   = (UINTN)Info->FileSize;
      *Pages = EFI_SIZE_TO_PAGES (ALIGN_VALUE (Size, WLAN_FW_ALIGN));
      *Buffer = AllocateAlignedPages (*Pages, WLAN_FW_ALIGN);
      if (*Buffer != NULL) {
        ZeroMem (*Buffer, EFI_PAGES_TO_SIZE (*Pages));
        *Length = Size;
        Status  = File->Read (File, &Size, *Buffer);
        if (EFI_ERROR (Status) || (Size != *Length)) {
          FreeAlignedPages (*Buffer, *Pages);
          *Buffer = NULL;
          Status  = EFI_ERROR (Status) ? Status : EFI_END_OF_FILE;
        }
      } else {
        Status = EFI_OUT_OF_RESOURCES;
      }
    } else {
      DEBUG ((DEBUG_WARN, "OpenBootAcpiDxe: wlan: %s has a size EL2 does not take\n", Path));
    }
    if (Info != NULL) FreePool (Info);
    File->Close (File);
    Vol->Close (Vol);
  }
  FreePool (Handles);
  return *Buffer != NULL ? EFI_SUCCESS : Status;
}

STATIC
VOID
EFIAPI
WlanFwReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_STATUS    Status;
  VOID          *Buffer;
  UINTN         Pages;
  UINTN         Length;
  ARM_HVC_ARGS  Args;

  gBS->CloseEvent (Event);   // once per boot: EL2 takes one hand-over
  Pages  = 0;
  Length = 0;
  Status = WlanFwRead (&Buffer, &Pages, &Length);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "OpenBootAcpiDxe: wlan: no firmware (%r): no Bluetooth this boot\n", Status));
    return;
  }
  DEBUG ((DEBUG_INFO, "OpenBootAcpiDxe: wlan: firmware %u bytes at 0x%lx, hand-over to EL2\n", (UINT32)Length, (UINT64)(UINTN)Buffer));
  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = mWlan.HvcFid;
  Args.Arg1 = (UINTN)Buffer;
  Args.Arg2 = Length;
  Args.Arg3 = (UINTN)(OPENBOOT_WLAN_FW_FRAME_TAG | ((UINT64)OPENBOOT_WLAN_MSI_SPI_BASE << 16) | OpenBootWlanMsiSpiCount (&mWlan));
  ArmCallHvc (&Args);
  DEBUG ((DEBUG_INFO, "OpenBootAcpiDxe: wlan: EL2 answered %ld (0: the Bluetooth function is up)\n", (INT64)Args.Arg0));
  FreeAlignedPages (Buffer, Pages);
}

EFI_STATUS
EFIAPI
InstallWlanPt (
  IN EFI_ACPI_TABLE_PROTOCOL  *Acpi
  )
{
  CONST OPENBOOT_WLAN_EXTENSION  *Rec;
  EFI_ACPI_DESCRIPTION_HEADER    *Table;
  EFI_STATUS                     Status;

  Rec = (CONST VOID *)OpenBootHandoffFindExtension (OpenBootHandoffGet (), OPENBOOT_EXT_WLAN);
  if (Rec == NULL) {
#if defined(OPENBOOT_ACPI_TB)
    // No usable N1 record: the Thunderbolt root complex is the only PCI segment. Never fatal.
    Status = InstallPciMcfg (Acpi, FALSE);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_WARN, "OpenBootAcpiDxe: tb mcfg not installed (%r)\n", Status));
    }
#endif
    return EFI_SUCCESS;
  }
  if ((Rec->Version != OPENBOOT_WLAN_VERSION) || (Rec->EcamSize != OPENBOOT_WLAN_ECAM_SIZE) || (Rec->EcamBase == 0) ||
      ((Rec->EcamBase & (OPENBOOT_WLAN_ECAM_SIZE - 1)) != 0) || (Rec->BarSize < 16) || ((Rec->BarSize & (Rec->BarSize - 1)) != 0) ||
      ((Rec->BarBase & (Rec->BarSize - 1)) != 0) || (Rec->HvcFid == 0) || (Rec->N1Size > WLAN_FW_MAX) ||
      ((Rec->N1Size != 0) && WlanGuidIsZero (&Rec->EspGuid)))
  {
    DEBUG ((DEBUG_WARN, "OpenBootAcpiDxe: wlan: record version %u not taken\n", Rec->Version));
#if defined(OPENBOOT_ACPI_TB)
    // No usable N1 record: the Thunderbolt root complex is the only PCI segment. Never fatal.
    Status = InstallPciMcfg (Acpi, FALSE);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_WARN, "OpenBootAcpiDxe: tb mcfg not installed (%r)\n", Status));
    }
#endif
    return EFI_SUCCESS;
  }
  CopyMem (&mWlan, Rec, sizeof (mWlan));
  DEBUG ((DEBUG_INFO, "OpenBootAcpiDxe: wlan: ecam 0x%lx bar 0x%lx+0x%lx dma offset 0x%lx fid 0x%x\n", mWlan.EcamBase, mWlan.BarBase,
          mWlan.BarSize, mWlan.DmaOffset, mWlan.HvcFid));
#if defined(OPENBOOT_ACPI_TB)
  Status = InstallPciMcfg (Acpi, TRUE);
#else
  Status = InstallWlanMcfg (Acpi);
#endif
  if (!EFI_ERROR (Status)) Status = WlanSsdtBuild (&Table);
  if (!EFI_ERROR (Status)) Status = AcpiInstall (Acpi, Table);   // frees the pool buffer
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "OpenBootAcpiDxe: wlan: tables not installed (%r)\n", Status));
    return EFI_SUCCESS;
  }
  Status = EfiCreateEventReadyToBootEx (TPL_CALLBACK, WlanFwReadyToBoot, NULL, &mReadyToBoot);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "OpenBootAcpiDxe: wlan: no ReadyToBoot event (%r)\n", Status));
  }
  return EFI_SUCCESS;
}

#endif
