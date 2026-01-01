/** @file
  Apple xHCI MMIO/DART binding for the unmodified EDK II XHCI driver.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiDxe.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/ArmLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/OpenBootDmaLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/DevicePath.h>
#include <Protocol/PciIo.h>

#define PCI_MAX_MAPPINGS  256
#define DMA_GRANULE       SIZE_16KB

typedef struct {
  VOID    *Host;
  UINTN   Bytes;
  UINT64  Iova;
  UINT64  Operation;
  VOID    *Allocation;
  UINTN   AllocationPages;
  UINT64  AlignedHost;
} PCI_MAPPING;

typedef struct {
  VENDOR_DEVICE_PATH        Node;
  UINT32                    Instance;
  EFI_DEVICE_PATH_PROTOCOL  End;
} XHCI_DEVICE_PATH;

typedef struct {
  EFI_PCI_IO_PROTOCOL            PciIo;
  CONST OPENBOOT_XHCI_EXTENSION  *Extension;
  XHCI_DEVICE_PATH               DevicePath;
  UINT8                          Config[SIZE_4KB];
  PCI_MAPPING                    Mappings[PCI_MAX_MAPPINGS];
  UINT64                         NextIova;
  UINT64                         Attributes;
  BOOLEAN                        OriginLogged;
} OPENBOOT_PCI_PRIVATE;

#define PCI_FROM_IO(This)  BASE_CR (This, OPENBOOT_PCI_PRIVATE, PciIo)

STATIC OPENBOOT_PCI_PRIVATE  mPci[OPENBOOT_XHCI_MAX];

// Every controller has its own copy, told apart by Instance: the DXE core
// refuses a second handle with the same device path.
STATIC CONST XHCI_DEVICE_PATH  mDevicePath = {
  {
    { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, { sizeof (VENDOR_DEVICE_PATH) + sizeof (UINT32), 0 } },
    // gOpenBootXhciDevicePathGuid
    { 0x1e30e96e, 0x506d, 0x4b0d, { 0x8e, 0x75, 0x79, 0xee, 0xca, 0x68, 0x06, 0x2c } }
  },
  0,
  { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 } }
};

STATIC
UINTN
WidthBytes (
  IN EFI_PCI_IO_PROTOCOL_WIDTH  Width
  )
{
  if (Width == EfiPciIoWidthUint8) return 1;
  if (Width == EfiPciIoWidthUint16) return 2;
  if (Width == EfiPciIoWidthUint32) return 4;
  if (Width == EfiPciIoWidthUint64) return 8;
  return 0;
}

// One device access of exactly Bytes, as PCI I/O requires. CopyMem would split,
// repeat or narrow it: a 4-byte CopyMem reads and writes the register twice.
STATIC
VOID
MmioAccess (
  IN     UINTN    Address,
  IN     UINTN    Bytes,
  IN OUT VOID     *Buffer,
  IN     BOOLEAN  Write
  )
{
  UINT64  Value;

  Value = 0;
  if (Write) {
    CopyMem (&Value, Buffer, Bytes);
    if (Bytes == 1) {
      MmioWrite8 (Address, (UINT8)Value);
    } else if (Bytes == 2) {
      MmioWrite16 (Address, (UINT16)Value);
    } else if (Bytes == 4) {
      MmioWrite32 (Address, (UINT32)Value);
    } else {
      MmioWrite64 (Address, Value);
    }
    return;
  }
  if (Bytes == 1) {
    Value = MmioRead8 (Address);
  } else if (Bytes == 2) {
    Value = MmioRead16 (Address);
  } else if (Bytes == 4) {
    Value = MmioRead32 (Address);
  } else {
    Value = MmioRead64 (Address);
  }
  CopyMem (Buffer, &Value, Bytes);
}

STATIC
EFI_STATUS
PciAccess (
  IN EFI_PCI_IO_PROTOCOL        *This,
  IN EFI_PCI_IO_PROTOCOL_WIDTH  Width,
  IN UINTN                      Offset,
  IN UINTN                      Count,
  IN OUT VOID                   *Buffer,
  IN BOOLEAN                    Write
  )
{
  OPENBOOT_PCI_PRIVATE  *Pci = PCI_FROM_IO (This);
  UINTN                 Bytes;

  Bytes = WidthBytes (Width);
  if ((Buffer == NULL) || (Bytes == 0) || (Count > SIZE_4KB / Bytes) ||
      (Offset > SIZE_4KB - Count * Bytes))
  {
    return EFI_INVALID_PARAMETER;
  }
  if (Write) {
    CopyMem (Pci->Config + Offset, Buffer, Count * Bytes);
  } else {
    CopyMem (Buffer, Pci->Config + Offset, Count * Bytes);
  }
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
XhciPciRead (
  IN EFI_PCI_IO_PROTOCOL        *This,
  IN EFI_PCI_IO_PROTOCOL_WIDTH  Width,
  IN UINT32                     Offset,
  IN UINTN                      Count,
  OUT VOID                      *Buffer
  )
{
  return PciAccess (This, Width, Offset, Count, Buffer, FALSE);
}

EFI_STATUS
EFIAPI
XhciPciWrite (
  IN EFI_PCI_IO_PROTOCOL        *This,
  IN EFI_PCI_IO_PROTOCOL_WIDTH  Width,
  IN UINT32                     Offset,
  IN UINTN                      Count,
  IN VOID                       *Buffer
  )
{
  return PciAccess (This, Width, Offset, Count, Buffer, TRUE);
}

STATIC
EFI_STATUS
MemAccess (
  IN EFI_PCI_IO_PROTOCOL        *This,
  IN EFI_PCI_IO_PROTOCOL_WIDTH  Width,
  IN UINT8                      BarIndex,
  IN UINT64                     Offset,
  IN UINTN                      Count,
  IN OUT VOID                   *Buffer,
  IN BOOLEAN                    Write
  )
{
  OPENBOOT_PCI_PRIVATE  *Pci = PCI_FROM_IO (This);
  UINTN                 Bytes;
  UINTN                 Index;

  if (BarIndex != 0) {
    return EFI_UNSUPPORTED;
  }
  Bytes = WidthBytes (Width);
  if ((Buffer == NULL) || (Bytes == 0) || (Count > Pci->Extension->ControllerSize / Bytes) ||
      (Offset > Pci->Extension->ControllerSize - Count * Bytes))
  {
    return EFI_INVALID_PARAMETER;
  }
  for (Index = 0; Index < Count; ++Index) {
    MmioAccess ((UINTN)(Pci->Extension->ControllerBase + Offset + Index * Bytes), Bytes,
                (UINT8 *)Buffer + Index * Bytes, Write);
  }
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
XhciMemRead (
  IN EFI_PCI_IO_PROTOCOL        *This,
  IN EFI_PCI_IO_PROTOCOL_WIDTH  Width,
  IN UINT8                      BarIndex,
  IN UINT64                     Offset,
  IN UINTN                      Count,
  OUT VOID                      *Buffer
  )
{
  return MemAccess (This, Width, BarIndex, Offset, Count, Buffer, FALSE);
}

EFI_STATUS
EFIAPI
XhciMemWrite (
  IN EFI_PCI_IO_PROTOCOL        *This,
  IN EFI_PCI_IO_PROTOCOL_WIDTH  Width,
  IN UINT8                      BarIndex,
  IN UINT64                     Offset,
  IN UINTN                      Count,
  IN VOID                       *Buffer
  )
{
  return MemAccess (This, Width, BarIndex, Offset, Count, Buffer, TRUE);
}

EFI_STATUS
EFIAPI
XhciIoRead (
  IN EFI_PCI_IO_PROTOCOL        *This,
  IN EFI_PCI_IO_PROTOCOL_WIDTH  Width,
  IN UINT8                      BarIndex,
  IN UINT64                     Offset,
  IN UINTN                      Count,
  OUT VOID                      *Buffer
  )
{
  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
XhciIoWrite (
  IN EFI_PCI_IO_PROTOCOL        *This,
  IN EFI_PCI_IO_PROTOCOL_WIDTH  Width,
  IN UINT8                      BarIndex,
  IN UINT64                     Offset,
  IN UINTN                      Count,
  IN VOID                       *Buffer
  )
{
  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
XhciCopyMem (
  IN EFI_PCI_IO_PROTOCOL        *This,
  IN EFI_PCI_IO_PROTOCOL_WIDTH  Width,
  IN UINT8                      DestinationBarIndex,
  IN UINT64                     DestinationOffset,
  IN UINT8                      SourceBarIndex,
  IN UINT64                     SourceOffset,
  IN UINTN                      Count
  )
{
  OPENBOOT_PCI_PRIVATE  *Pci = PCI_FROM_IO (This);
  UINTN                 Bytes;
  UINTN                 Index;
  UINTN                 Element;
  UINT64                Value;

  if ((DestinationBarIndex != 0) || (SourceBarIndex != 0)) {
    return EFI_UNSUPPORTED;
  }
  Bytes = WidthBytes (Width);
  if ((Bytes == 0) || (Count > Pci->Extension->ControllerSize / Bytes) ||
      (DestinationOffset > Pci->Extension->ControllerSize - Count * Bytes) ||
      (SourceOffset > Pci->Extension->ControllerSize - Count * Bytes))
  {
    return EFI_INVALID_PARAMETER;
  }
  // Element by element, backwards when the ranges overlap that way.
  for (Index = 0; Index < Count; ++Index) {
    Element = (DestinationOffset > SourceOffset) ? Count - 1 - Index : Index;
    MmioAccess ((UINTN)(Pci->Extension->ControllerBase + SourceOffset + Element * Bytes),
                Bytes, &Value, FALSE);
    MmioAccess ((UINTN)(Pci->Extension->ControllerBase + DestinationOffset + Element * Bytes),
                Bytes, &Value, TRUE);
  }
  return EFI_SUCCESS;
}

// EL2 holds this port's DART with an identity table: the controller sees guest physical addresses and the driver never
// touches the DART.
STATIC
BOOLEAN
XhciIdentityDma (
  IN CONST OPENBOOT_PCI_PRIVATE  *Pci
  )
{
  return (Pci->Extension->Flags & OPENBOOT_XHCI_EL2_DART) != 0;
}

STATIC
PCI_MAPPING *
MappingAlloc (
  IN OPENBOOT_PCI_PRIVATE  *Pci
  )
{
  UINTN  Index;

  for (Index = 0; Index < PCI_MAX_MAPPINGS; ++Index) {
    if (Pci->Mappings[Index].Host == NULL) {
      return &Pci->Mappings[Index];
    }
  }
  return NULL;
}

STATIC
PCI_MAPPING *
MappingFind (
  IN VOID  *Mapping
  )
{
  return (PCI_MAPPING *)Mapping;
}

EFI_STATUS
EFIAPI
XhciMap (
  IN EFI_PCI_IO_PROTOCOL           *This,
  IN EFI_PCI_IO_PROTOCOL_OPERATION Operation,
  IN VOID                          *HostAddress,
  IN OUT UINTN                     *NumberOfBytes,
  OUT EFI_PHYSICAL_ADDRESS         *DeviceAddress,
  OUT VOID                         **Mapping
  )
{
  OPENBOOT_PCI_PRIVATE  *Pci = PCI_FROM_IO (This);
  PCI_MAPPING           *Map;
  UINT64                Host;
  UINT64                Aligned;
  UINT64                End;
  UINT64                Iova;
  UINT64                MapLength;
  EFI_STATUS            Status;

  if ((HostAddress == NULL) || (NumberOfBytes == NULL) ||
      (DeviceAddress == NULL) || (Mapping == NULL) || (*NumberOfBytes == 0) ||
      (Operation >= EfiPciIoOperationMaximum))
  {
    return EFI_INVALID_PARAMETER;
  }
  Map = MappingAlloc (Pci);
  if (Map == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Host = (UINT64)(UINTN)HostAddress;
  Aligned = Host & ~(DMA_GRANULE - 1);
  if (XhciIdentityDma (Pci)) {
    CONST OPENBOOT_UEFI_HANDOFF  *Handoff = OpenBootHandoffGet ();

    if ((Host < Handoff->SystemMemoryBase) ||
        (Host - Handoff->SystemMemoryBase > Handoff->SystemMemorySize) ||
        (*NumberOfBytes > Handoff->SystemMemorySize - (Host - Handoff->SystemMemoryBase)))
    {
      return EFI_DEVICE_ERROR;
    }
    Aligned = Host;
    Iova = Host;
  } else {
    if (Host > MAX_UINT64 - *NumberOfBytes) {
      return EFI_INVALID_PARAMETER;
    }
    End = Host + *NumberOfBytes;
    MapLength = (End - Aligned + DMA_GRANULE - 1) & ~(DMA_GRANULE - 1);
    for (Iova = Pci->NextIova;; Iova += DMA_GRANULE) {
      if ((Iova < Pci->Extension->DartVmBase) ||
          (Iova - Pci->Extension->DartVmBase + MapLength < MapLength))
      {
        return EFI_OUT_OF_RESOURCES;
      }
      Status = OpenBootDartMap (Pci->Extension, Iova, Aligned, MapLength);
      if (Status != EFI_ALREADY_STARTED) {
        break;
      }
    }
    if (EFI_ERROR (Status)) {
      return Status;
    }
    if (!Pci->OriginLogged) {
      Pci->OriginLogged = TRUE;
      DEBUG ((
        DEBUG_INFO,
        "OpenBootDma: dart 0x%lx sid %u %a\n",
        Pci->Extension->DartBase,
        Pci->Extension->DartSid,
        OpenBootDartTreeAdopted (Pci->Extension) ? "adopted" : "fresh"
        ));
    }
    Pci->NextIova = Iova + MapLength;
  }

  Map->Host = HostAddress;
  Map->Bytes = *NumberOfBytes;
  Map->Iova = Iova;
  Map->Operation = Operation;
  Map->AlignedHost = Aligned;
  *Mapping = Map;
  *DeviceAddress = Iova + Host - Aligned;
  if (Operation != EfiPciIoOperationBusMasterWrite) {
    WriteBackDataCacheRange (HostAddress, *NumberOfBytes);
  } else {
    InvalidateDataCacheRange (HostAddress, *NumberOfBytes);
  }
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
XhciUnmap (
  IN EFI_PCI_IO_PROTOCOL  *This,
  IN VOID                 *Mapping
  )
{
  OPENBOOT_PCI_PRIVATE  *Pci = PCI_FROM_IO (This);
  PCI_MAPPING           *Map;
  UINT64                Length;

  Map = MappingFind (Mapping);
  if ((Map == NULL) || (Map->Host == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  if (Map->Operation != EfiPciIoOperationBusMasterRead) {
    InvalidateDataCacheRange (Map->Host, Map->Bytes);
  }
  if (!XhciIdentityDma (Pci)) {
    Length = (UINT64)(UINTN)Map->Host + Map->Bytes - Map->AlignedHost;
    Length = (Length + DMA_GRANULE - 1) & ~(DMA_GRANULE - 1);
    OpenBootDartUnmap (Pci->Extension, Map->Iova, Length);
    if (Map->Iova < Pci->NextIova) {
      Pci->NextIova = Map->Iova;
    }
  }
  if (Map->Allocation != NULL) {
    FreePages (Map->Allocation, Map->AllocationPages);
  }
  ZeroMem (Map, sizeof (*Map));
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
XhciAllocateBuffer (
  IN EFI_PCI_IO_PROTOCOL  *This,
  IN EFI_ALLOCATE_TYPE    Type,
  IN EFI_MEMORY_TYPE      MemoryType,
  IN UINTN                Pages,
  OUT VOID                **HostAddress,
  IN UINT64               Attributes
  )
{
  OPENBOOT_PCI_PRIVATE  *Pci = PCI_FROM_IO (This);
  PCI_MAPPING           *Map;
  UINTN                 AllocationPages;
  VOID                  *Allocation;

  if ((HostAddress == NULL) || (Pages == 0) ||
      ((MemoryType != EfiBootServicesData) && (MemoryType != EfiRuntimeServicesData)) ||
      ((Attributes & ~(EFI_PCI_IO_ATTRIBUTE_MEMORY_WRITE_COMBINE | EFI_PCI_IO_ATTRIBUTE_MEMORY_CACHED |
                       EFI_PCI_IO_ATTRIBUTE_DUAL_ADDRESS_CYCLE)) != 0))
  {
    return EFI_INVALID_PARAMETER;
  }
  Map = MappingAlloc (Pci);
  if (Map == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  // The buffer starts at the next 16 KB boundary, up to 3 pages in, and the DART maps it in whole 16 KB
  // granules: all of that has to be ours. Pages * 2 is not enough for 1 or 2 pages (XhcInitSched's
  // scratchpads), and the buffer then lies on the allocation above it, such as DmaLib's L2 table.
  AllocationPages = ALIGN_VALUE (Pages, EFI_SIZE_TO_PAGES (DMA_GRANULE)) + EFI_SIZE_TO_PAGES (DMA_GRANULE) - 1;
  Allocation = AllocatePages (AllocationPages);
  if (Allocation == NULL) {
    ZeroMem (Map, sizeof (*Map));
    return EFI_OUT_OF_RESOURCES;
  }
  Map->Host = (VOID *)(((UINTN)Allocation + DMA_GRANULE - 1) & ~(DMA_GRANULE - 1));
  Map->Allocation = Allocation;
  Map->AllocationPages = AllocationPages;
  Map->AlignedHost = (UINT64)(UINTN)Map->Host;
  Map->Bytes = EFI_PAGES_TO_SIZE (Pages);
  *HostAddress = Map->Host;
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
XhciFreeBuffer (
  IN EFI_PCI_IO_PROTOCOL  *This,
  IN UINTN                Pages,
  IN VOID                 *HostAddress
  )
{
  OPENBOOT_PCI_PRIVATE  *Pci = PCI_FROM_IO (This);
  PCI_MAPPING           *Map;

  for (Map = Pci->Mappings; Map < Pci->Mappings + PCI_MAX_MAPPINGS; ++Map) {
    if ((Map->Host == HostAddress) && (Map->Allocation != NULL)) {
      FreePages (Map->Allocation, Map->AllocationPages);
      ZeroMem (Map, sizeof (*Map));
      return EFI_SUCCESS;
    }
  }
  return EFI_INVALID_PARAMETER;
}

EFI_STATUS
EFIAPI
XhciFlush (
  IN EFI_PCI_IO_PROTOCOL  *This
  )
{
  ArmDataSynchronizationBarrier ();
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
XhciGetLocation (
  IN EFI_PCI_IO_PROTOCOL  *This,
  OUT UINTN               *SegmentNumber,
  OUT UINTN               *BusNumber,
  OUT UINTN               *DeviceNumber,
  OUT UINTN               *FunctionNumber
  )
{
  OPENBOOT_PCI_PRIVATE  *Pci = PCI_FROM_IO (This);

  if ((SegmentNumber == NULL) || (BusNumber == NULL) ||
      (DeviceNumber == NULL) || (FunctionNumber == NULL))
  {
    return EFI_INVALID_PARAMETER;
  }
  *SegmentNumber = 0;
  *BusNumber = 0;
  *DeviceNumber = (UINTN)(Pci - mPci);
  *FunctionNumber = 0;
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
XhciAttributes (
  IN EFI_PCI_IO_PROTOCOL                       *This,
  IN EFI_PCI_IO_PROTOCOL_ATTRIBUTE_OPERATION  Operation,
  IN UINT64                                   Attributes,
  OUT UINT64                                  *Result OPTIONAL
  )
{
  OPENBOOT_PCI_PRIVATE  *Pci = PCI_FROM_IO (This);
  CONST UINT64          Supported = EFI_PCI_DEVICE_ENABLE | EFI_PCI_IO_ATTRIBUTE_DUAL_ADDRESS_CYCLE;

  if ((Attributes & ~Supported) != 0) {
    return EFI_UNSUPPORTED;
  }
  switch (Operation) {
    case EfiPciIoAttributeOperationGet:
      if (Result != NULL) *Result = Pci->Attributes;
      break;
    case EfiPciIoAttributeOperationSupported:
      if (Result != NULL) *Result = Supported;
      break;
    case EfiPciIoAttributeOperationSet:
      Pci->Attributes = Attributes;
      break;
    case EfiPciIoAttributeOperationEnable:
      Pci->Attributes |= Attributes;
      break;
    case EfiPciIoAttributeOperationDisable:
      Pci->Attributes &= ~Attributes;
      break;
    default:
      return EFI_INVALID_PARAMETER;
  }
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
XhciGetBarAttributes (
  IN EFI_PCI_IO_PROTOCOL  *This,
  IN UINT8                BarIndex,
  OUT UINT64              *Supports OPTIONAL,
  OUT VOID                **Resources OPTIONAL
  )
{
  OPENBOOT_PCI_PRIVATE               *Pci = PCI_FROM_IO (This);
  EFI_ACPI_ADDRESS_SPACE_DESCRIPTOR  *Descriptor;
  EFI_ACPI_END_TAG_DESCRIPTOR        *End;

  if ((Supports == NULL) && (Resources == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  if (BarIndex != 0) {
    return EFI_UNSUPPORTED;
  }
  if (Supports != NULL) {
    *Supports = EFI_PCI_IO_ATTRIBUTE_MEMORY_CACHED | EFI_PCI_IO_ATTRIBUTE_MEMORY_WRITE_COMBINE;
  }
  if (Resources != NULL) {
    Descriptor = AllocateZeroPool (sizeof (*Descriptor) + sizeof (*End));
    if (Descriptor == NULL) {
      return EFI_OUT_OF_RESOURCES;
    }
    Descriptor->Desc = ACPI_ADDRESS_SPACE_DESCRIPTOR;
    Descriptor->Len = sizeof (*Descriptor) - 3;
    Descriptor->ResType = ACPI_ADDRESS_SPACE_TYPE_MEM;
    Descriptor->GenFlag = 0;
    Descriptor->SpecificFlag = 0;
    Descriptor->AddrSpaceGranularity = 32;
    Descriptor->AddrRangeMin = Pci->Extension->ControllerBase;
    Descriptor->AddrRangeMax = Pci->Extension->ControllerBase + Pci->Extension->ControllerSize - 1;
    Descriptor->AddrTranslationOffset = 0;
    Descriptor->AddrLen = Pci->Extension->ControllerSize;
    End = (VOID *)(Descriptor + 1);
    End->Desc = ACPI_END_TAG_DESCRIPTOR;
    End->Checksum = 0;
    *Resources = Descriptor;
  }
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
XhciSetBarAttributes (
  IN EFI_PCI_IO_PROTOCOL  *This,
  IN UINT64               Attributes,
  IN UINT8                BarIndex,
  IN OUT UINT64           *Offset,
  IN OUT UINT64           *Length
  )
{
  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
XhciPollMem (
  IN EFI_PCI_IO_PROTOCOL        *This,
  IN EFI_PCI_IO_PROTOCOL_WIDTH  Width,
  IN UINT8                      BarIndex,
  IN UINT64                     Offset,
  IN UINT64                     Mask,
  IN UINT64                     Value,
  IN UINT64                     Delay,
  OUT UINT64                    *Result
  )
{
  UINT64  Current;
  UINT64  Iterations;

  if ((Result == NULL) || (WidthBytes (Width) == 0)) {
    return EFI_INVALID_PARAMETER;
  }
  for (Iterations = 0; Iterations < 100000; ++Iterations) {
    Current = 0;
    XhciMemRead (This, Width, BarIndex, Offset, 1, &Current);
    if ((Current & Mask) == Value) {
      *Result = Current;
      return EFI_SUCCESS;
    }
    gBS->Stall (MAX (Delay, 1));
  }
  return EFI_TIMEOUT;
}

EFI_STATUS
EFIAPI
XhciPollIo (
  IN EFI_PCI_IO_PROTOCOL        *This,
  IN EFI_PCI_IO_PROTOCOL_WIDTH  Width,
  IN UINT8                      BarIndex,
  IN UINT64                     Offset,
  IN UINT64                     Mask,
  IN UINT64                     Value,
  IN UINT64                     Delay,
  OUT UINT64                    *Result
  )
{
  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
OpenBootXhciPciInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  CONST OPENBOOT_EXTENSION_HEADER  *Header;
  OPENBOOT_PCI_PRIVATE             *Pci;
  EFI_HANDLE                       Handle;
  EFI_STATUS                       Status;
  EFI_STATUS                       InstallStatus;
  UINTN                            Count;
  UINTN                            Installed;

  ZeroMem (mPci, sizeof (mPci));
  Status = EFI_UNSUPPORTED;
  Count = 0;
  Installed = 0;
  for (Header = NULL;
       (Header = OpenBootHandoffFindNextExtension (OpenBootHandoffGet (), OPENBOOT_EXT_XHCI, Header)) != NULL;)
  {
    if (Count == OPENBOOT_XHCI_MAX) {
      DEBUG ((DEBUG_WARN, "OpenBootXhciPci: more than %u XHCI records, the rest are ignored\n", OPENBOOT_XHCI_MAX));
      break;
    }
    Pci = &mPci[Count];
    Pci->Extension = (VOID *)Header;
    if (XhciIdentityDma (Pci)) {
      DEBUG ((
        DEBUG_INFO,
        "OpenBootXhciPci: %u controller 0x%lx identity dma\n",
        (UINT32)Count,
        Pci->Extension->ControllerBase
        ));
    } else {
      DEBUG ((
        DEBUG_INFO,
        "OpenBootXhciPci: %u controller 0x%lx dart 0x%lx sid %u\n",
        (UINT32)Count,
        Pci->Extension->ControllerBase,
        Pci->Extension->DartBase,
        Pci->Extension->DartSid
        ));
    }
    CopyMem (&Pci->DevicePath, &mDevicePath, sizeof (mDevicePath));
    Pci->DevicePath.Instance = (UINT32)Count;
    Pci->NextIova = Pci->Extension->DartVmBase;
    Pci->Attributes = EFI_PCI_DEVICE_ENABLE;
    Pci->Config[0] = 0x6b;
    Pci->Config[1] = 0x10;
    Pci->Config[2] = 0x01;
    Pci->Config[3] = 0x20;
    // The class code is the three bytes at 0x09 (the revision at 0x08 stays 0):
    // prog-IF xHCI, subclass USB, class serial bus. XhciDxe binds on them.
    Pci->Config[0x09] = 0x30;
    Pci->Config[0x0a] = 0x03;
    Pci->Config[0x0b] = 0x0c;
    Pci->Config[4] = 6;
    Pci->Config[0x10] = (UINT8)Pci->Extension->ControllerBase;
    Pci->Config[0x11] = (UINT8)(Pci->Extension->ControllerBase >> 8);
    Pci->Config[0x12] = (UINT8)(Pci->Extension->ControllerBase >> 16);
    Pci->Config[0x13] = (UINT8)(Pci->Extension->ControllerBase >> 24);
    Pci->Config[0x14] = (UINT8)(Pci->Extension->ControllerBase >> 32);
    Pci->Config[0x15] = (UINT8)(Pci->Extension->ControllerBase >> 40);

    Pci->PciIo.PollMem = XhciPollMem;
    Pci->PciIo.PollIo = XhciPollIo;
    Pci->PciIo.Mem.Read = XhciMemRead;
    Pci->PciIo.Mem.Write = XhciMemWrite;
    Pci->PciIo.Io.Read = XhciIoRead;
    Pci->PciIo.Io.Write = XhciIoWrite;
    Pci->PciIo.Pci.Read = XhciPciRead;
    Pci->PciIo.Pci.Write = XhciPciWrite;
    Pci->PciIo.CopyMem = XhciCopyMem;
    Pci->PciIo.Map = XhciMap;
    Pci->PciIo.Unmap = XhciUnmap;
    Pci->PciIo.AllocateBuffer = XhciAllocateBuffer;
    Pci->PciIo.FreeBuffer = XhciFreeBuffer;
    Pci->PciIo.Flush = XhciFlush;
    Pci->PciIo.GetLocation = XhciGetLocation;
    Pci->PciIo.Attributes = XhciAttributes;
    Pci->PciIo.GetBarAttributes = XhciGetBarAttributes;
    Pci->PciIo.SetBarAttributes = XhciSetBarAttributes;

    Handle = NULL;
    InstallStatus = gBS->InstallMultipleProtocolInterfaces (
                      &Handle,
                      &gEfiPciIoProtocolGuid,
                      &Pci->PciIo,
                      &gEfiDevicePathProtocolGuid,
                      &Pci->DevicePath,
                      NULL
                      );
    if (EFI_ERROR (InstallStatus)) {
      OpenBootDmaReset (Pci->Extension);
      Status = InstallStatus;
    } else {
      ++Installed;
    }
    ++Count;
  }
  return (Installed != 0) ? EFI_SUCCESS : Status;
}
