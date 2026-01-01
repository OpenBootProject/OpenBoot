/** @file
  Trace selected boot-service calls made by Windows during the winload transition.

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#include <PiDxe.h>
#include <Guid/Acpi.h>
#include <Guid/EventGroup.h>
#include <IndustryStandard/Acpi65.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/MemoryAttribute.h>

#define EFI_TRACE_MAX_BLOCK_IO 4
//
// A table header longer than this is treated as corrupt rather than summed.
//
#define EFI_TRACE_MAX_ACPI_TABLE SIZE_1MB

typedef struct {
  EFI_HANDLE             Handle;
  EFI_BLOCK_IO_PROTOCOL  *Interface;
  EFI_BLOCK_READ         OriginalReadBlocks;
} EFI_TRACE_BLOCK_IO;

STATIC EFI_LOCATE_PROTOCOL       mOriginalLocateProtocol;
STATIC EFI_LOCATE_HANDLE         mOriginalLocateHandle;
STATIC EFI_OPEN_PROTOCOL         mOriginalOpenProtocol;
STATIC EFI_GET_VARIABLE          mOriginalGetVariable;
STATIC EFI_EXIT_BOOT_SERVICES    mOriginalExitBootServices;
STATIC EFI_GET_MEMORY_MAP        mOriginalGetMemoryMap;
STATIC EFI_ALLOCATE_PAGES        mOriginalAllocatePages;
STATIC EFI_FREE_PAGES            mOriginalFreePages;
STATIC EFI_SET_MEMORY_ATTRIBUTES mOriginalSetMemoryAttributes;
STATIC EFI_TRACE_BLOCK_IO        mBlockIo[EFI_TRACE_MAX_BLOCK_IO];
STATIC BOOLEAN                   mReadBlocksEnabled;

STATIC
EFI_STATUS
EFIAPI
TraceReadBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  OUT VOID                  *Buffer
  )
{
  EFI_STATUS  Status;
  UINTN       Index;

  for (Index = 0; Index < EFI_TRACE_MAX_BLOCK_IO; ++Index) {
    if (mBlockIo[Index].Interface == This) {
      Status = mBlockIo[Index].OriginalReadBlocks (This, MediaId, Lba, BufferSize, Buffer);
      if (mReadBlocksEnabled) {
        DEBUG ((DEBUG_INFO, "OpenBoot EFI trace: ReadBlocks handle 0x%lx LBA 0x%lx bytes 0x%lx -> %r\n",
                (unsigned long)(UINTN)mBlockIo[Index].Handle, (UINT64)Lba, (UINT64)BufferSize, Status));
      }
      return Status;
    }
  }
  return EFI_DEVICE_ERROR;
}

STATIC
EFI_STATUS
EFIAPI
TraceSetMemoryAttributes (
  IN EFI_MEMORY_ATTRIBUTE_PROTOCOL  *This,
  IN EFI_PHYSICAL_ADDRESS           BaseAddress,
  IN UINT64                         Length,
  IN UINT64                         Attributes
  )
{
  EFI_STATUS  Status = mOriginalSetMemoryAttributes (This, BaseAddress, Length, Attributes);

  if (!EFI_ERROR (Status) && (Length >= SIZE_2MB)) {
    mReadBlocksEnabled = TRUE;
  }
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
TraceLocateProtocol (
  IN EFI_GUID  *Protocol,
  IN VOID      *Registration  OPTIONAL,
  OUT VOID     **Interface
  )
{
  EFI_STATUS                    Status = mOriginalLocateProtocol (Protocol, Registration, Interface);
  EFI_MEMORY_ATTRIBUTE_PROTOCOL  *MemoryAttribute;

  if (!EFI_ERROR (Status) && (Interface != NULL) &&
      CompareGuid (Protocol, &gEfiMemoryAttributeProtocolGuid))
  {
    MemoryAttribute = (EFI_MEMORY_ATTRIBUTE_PROTOCOL *)*Interface;
    if (MemoryAttribute->SetMemoryAttributes != TraceSetMemoryAttributes) {
      mOriginalSetMemoryAttributes = MemoryAttribute->SetMemoryAttributes;
      MemoryAttribute->SetMemoryAttributes = TraceSetMemoryAttributes;
    }
  }
  DEBUG ((DEBUG_INFO, "OpenBoot EFI trace: LocateProtocol %g -> %r\n", Protocol, Status));
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
TraceLocateHandle (
  IN EFI_LOCATE_SEARCH_TYPE  SearchType,
  IN EFI_GUID                *Protocol      OPTIONAL,
  IN VOID                    *SearchKey     OPTIONAL,
  IN OUT UINTN               *BufferSize,
  OUT EFI_HANDLE             *Buffer
  )
{
  EFI_STATUS  Status = mOriginalLocateHandle (SearchType, Protocol, SearchKey, BufferSize, Buffer);

  DEBUG ((DEBUG_INFO, "OpenBoot EFI trace: LocateHandle type %u guid %g -> %r\n", SearchType, Protocol, Status));
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
TraceOpenProtocol (
  IN EFI_HANDLE  Handle,
  IN EFI_GUID    *Protocol,
  OUT VOID       **Interface  OPTIONAL,
  IN EFI_HANDLE  AgentHandle,
  IN EFI_HANDLE  ControllerHandle,
  IN UINT32      Attributes
  )
{
  EFI_STATUS             Status = mOriginalOpenProtocol (Handle, Protocol, Interface, AgentHandle,
                                                          ControllerHandle, Attributes);
  EFI_BLOCK_IO_PROTOCOL  *BlockIo;
  UINTN                  Index;
  UINTN                  Slot;
  UINTN                  Free;

  if (!EFI_ERROR (Status) && (Interface != NULL) &&
      ((Attributes & EFI_OPEN_PROTOCOL_TEST_PROTOCOL) == 0) &&
      (*Interface != NULL) && CompareGuid (Protocol, &gEfiBlockIoProtocolGuid))
  {
    BlockIo = (EFI_BLOCK_IO_PROTOCOL *)*Interface;
    Slot = EFI_TRACE_MAX_BLOCK_IO;
    Free = EFI_TRACE_MAX_BLOCK_IO;
    for (Index = 0; Index < EFI_TRACE_MAX_BLOCK_IO; ++Index) {
      if (mBlockIo[Index].Interface == BlockIo) {
        Slot = Index;
        break;
      }
      if ((Free == EFI_TRACE_MAX_BLOCK_IO) && (mBlockIo[Index].Interface == NULL)) {
        Free = Index;
      }
    }
    if ((Slot == EFI_TRACE_MAX_BLOCK_IO) && (Free < EFI_TRACE_MAX_BLOCK_IO)) {
      mBlockIo[Free].Handle = Handle;
      mBlockIo[Free].Interface = BlockIo;
      mBlockIo[Free].OriginalReadBlocks = BlockIo->ReadBlocks;
      BlockIo->ReadBlocks = TraceReadBlocks;
    }
  }
  DEBUG ((DEBUG_INFO, "OpenBoot EFI trace: OpenProtocol handle 0x%lx guid %g -> %r\n",
          (unsigned long)(UINTN)Handle, Protocol, Status));
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
TraceGetVariable (
  IN CHAR16     *VariableName,
  IN EFI_GUID   *VendorGuid,
  OUT UINT32    *Attributes     OPTIONAL,
  IN OUT UINTN  *DataSize,
  OUT VOID      *Data           OPTIONAL
  )
{
  EFI_STATUS  Status = mOriginalGetVariable (VariableName, VendorGuid, Attributes, DataSize, Data);

  DEBUG ((DEBUG_INFO, "OpenBoot EFI trace: GetVariable %s guid %g -> %r\n",
          VariableName, VendorGuid, Status));
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
TraceExitBootServices (
  IN EFI_HANDLE  ImageHandle,
  IN UINTN       MapKey
  )
{
  EFI_STATUS  Status;

  DEBUG ((DEBUG_INFO, "OpenBoot EFI trace: ExitBootServices map key 0x%lx\n", (UINT64)MapKey));
  Status = mOriginalExitBootServices (ImageHandle, MapKey);
  DEBUG ((DEBUG_INFO, "OpenBoot EFI trace: ExitBootServices -> %r\n", Status));
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
TraceGetMemoryMap (
  IN OUT UINTN                *MemoryMapSize,
  OUT EFI_MEMORY_DESCRIPTOR   *MemoryMap,
  OUT UINTN                   *MapKey,
  OUT UINTN                   *DescriptorSize,
  OUT UINT32                  *DescriptorVersion
  )
{
  EFI_STATUS  Status = mOriginalGetMemoryMap (MemoryMapSize, MemoryMap, MapKey,
                                               DescriptorSize, DescriptorVersion);
  UINTN       DescriptorCount = 0;

  if (!EFI_ERROR (Status) && (MemoryMapSize != NULL) &&
      (DescriptorSize != NULL) && (*DescriptorSize != 0))
  {
    DescriptorCount = *MemoryMapSize / *DescriptorSize;
  }
  DEBUG ((DEBUG_INFO,
          "OpenBoot EFI trace: GetMemoryMap key 0x%lx bytes 0x%lx descriptor size 0x%lx descriptors 0x%lx -> %r\n",
          (UINT64)(MapKey != NULL ? *MapKey : 0),
          (UINT64)(MemoryMapSize != NULL ? *MemoryMapSize : 0),
          (UINT64)(DescriptorSize != NULL ? *DescriptorSize : 0),
          (UINT64)DescriptorCount, Status));
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
TraceAllocatePages (
  IN EFI_ALLOCATE_TYPE         Type,
  IN EFI_MEMORY_TYPE           MemoryType,
  IN UINTN                     Pages,
  IN OUT EFI_PHYSICAL_ADDRESS  *Memory
  )
{
  EFI_STATUS  Status = mOriginalAllocatePages (Type, MemoryType, Pages, Memory);

  DEBUG ((DEBUG_INFO,
          "OpenBoot EFI trace: AllocatePages type %u memory type %u pages 0x%lx base 0x%lx -> %r\n",
          Type, MemoryType, (UINT64)Pages, (UINT64)(Memory != NULL ? *Memory : 0), Status));
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
TraceFreePages (
  IN EFI_PHYSICAL_ADDRESS  Memory,
  IN UINTN                 Pages
  )
{
  EFI_STATUS  Status = mOriginalFreePages (Memory, Pages);

  DEBUG ((DEBUG_INFO, "OpenBoot EFI trace: FreePages base 0x%lx pages 0x%lx -> %r\n",
          (UINT64)Memory, (UINT64)Pages, Status));
  return Status;
}

STATIC
UINT32
TraceSum8 (
  IN CONST VOID  *Data,
  IN UINTN       Length
  )
{
  CONST UINT8  *Bytes = Data;
  UINT8        Sum = 0;

  while (Length-- != 0) {
    Sum = (UINT8)(Sum + *Bytes++);
  }
  return Sum;
}

//
// Prints one ACPI table header. Returns the table when its length is sane
// enough to be read further, otherwise NULL.
//
STATIC
CONST EFI_ACPI_DESCRIPTION_HEADER *
TraceAcpiTable (
  IN UINT64  Address
  )
{
  CONST EFI_ACPI_DESCRIPTION_HEADER  *Table = (CONST VOID *)(UINTN)Address;
  CHAR8                              Signature[5];

  if (Table == NULL) {
    return NULL;
  }
  CopyMem (Signature, &Table->Signature, 4);
  Signature[4] = '\0';
  if ((Table->Length < sizeof (*Table)) || (Table->Length > EFI_TRACE_MAX_ACPI_TABLE)) {
    DEBUG ((DEBUG_INFO, "OpenBoot EFI trace: ACPI %a rev %u len %u at 0x%lx bad length\n",
            Signature, (UINT32)Table->Revision, Table->Length, Address));
    return NULL;
  }
  DEBUG ((DEBUG_INFO, "OpenBoot EFI trace: ACPI %a rev %u len %u at 0x%lx sum 0x%x\n",
          Signature, (UINT32)Table->Revision, Table->Length, Address, TraceSum8 (Table, Table->Length)));
  return Table;
}

STATIC
VOID
TraceFadt (
  IN CONST EFI_ACPI_DESCRIPTION_HEADER  *Header
  )
{
  CONST EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE  *Fadt = (CONST VOID *)Header;

  if (Header->Length < OFFSET_OF (EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE, HypervisorVendorIdentity) +
                       sizeof (Fadt->HypervisorVendorIdentity))
  {
    DEBUG ((DEBUG_INFO, "OpenBoot EFI trace: FADT short len %u\n", Header->Length));
    return;
  }
  DEBUG ((DEBUG_INFO,
          "OpenBoot EFI trace: FADT flags 0x%x arm boot arch 0x%x minor %u dsdt 0x%x x_dsdt 0x%lx "
          "facs 0x%x x_facs 0x%lx hypervisor 0x%lx\n",
          Fadt->Flags, (UINT32)Fadt->ArmBootArch, (UINT32)Fadt->MinorVersion, Fadt->Dsdt, Fadt->XDsdt,
          Fadt->FirmwareCtrl, Fadt->XFirmwareCtrl, Fadt->HypervisorVendorIdentity));
  TraceAcpiTable (Fadt->XDsdt != 0 ? Fadt->XDsdt : Fadt->Dsdt);
}

STATIC
VOID
TraceRsdp (
  IN CONST EFI_ACPI_6_5_ROOT_SYSTEM_DESCRIPTION_POINTER  *Rsdp
  )
{
  CONST EFI_ACPI_DESCRIPTION_HEADER  *Xsdt;
  CONST UINT8                        *Entry;
  UINT64                             Address;
  UINTN                              Count;
  UINTN                              Index;

  if ((Rsdp == NULL) || (Rsdp->Signature != EFI_ACPI_6_5_ROOT_SYSTEM_DESCRIPTION_POINTER_SIGNATURE)) {
    DEBUG ((DEBUG_INFO, "OpenBoot EFI trace: RSDP bad signature\n"));
    return;
  }
  if (Rsdp->Revision < 2) {
    DEBUG ((DEBUG_INFO, "OpenBoot EFI trace: RSDP rev %u rsdt 0x%x sum 0x%x\n",
            (UINT32)Rsdp->Revision, Rsdp->RsdtAddress, TraceSum8 (Rsdp, 20)));
    return;
  }
  DEBUG ((DEBUG_INFO, "OpenBoot EFI trace: RSDP rev %u rsdt 0x%x xsdt 0x%lx len %u sum 0x%x ext sum 0x%x\n",
          (UINT32)Rsdp->Revision, Rsdp->RsdtAddress, Rsdp->XsdtAddress, Rsdp->Length,
          TraceSum8 (Rsdp, 20), TraceSum8 (Rsdp, MIN (Rsdp->Length, sizeof (*Rsdp)))));
  if (Rsdp->XsdtAddress == 0) {
    DEBUG ((DEBUG_INFO, "OpenBoot EFI trace: RSDP no XSDT\n"));
    return;
  }

  Xsdt = (CONST VOID *)(UINTN)Rsdp->XsdtAddress;
  if ((Xsdt->Length < sizeof (*Xsdt)) || (Xsdt->Length > EFI_TRACE_MAX_ACPI_TABLE)) {
    DEBUG ((DEBUG_INFO, "OpenBoot EFI trace: ACPI XSDT rev %u len %u at 0x%lx bad length\n",
            (UINT32)Xsdt->Revision, Xsdt->Length, Rsdp->XsdtAddress));
    return;
  }
  Count = (Xsdt->Length - sizeof (*Xsdt)) / sizeof (UINT64);
  DEBUG ((DEBUG_INFO, "OpenBoot EFI trace: ACPI XSDT rev %u len %u at 0x%lx sum 0x%x entries %u\n",
          (UINT32)Xsdt->Revision, Xsdt->Length, Rsdp->XsdtAddress, TraceSum8 (Xsdt, Xsdt->Length),
          (UINT32)Count));
  Entry = (CONST UINT8 *)(Xsdt + 1);
  for (Index = 0; Index < Count; ++Index) {
    CopyMem (&Address, Entry + Index * sizeof (UINT64), sizeof (Address));
    Xsdt = TraceAcpiTable (Address);
    if ((Xsdt != NULL) && (Xsdt->Signature == EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE_SIGNATURE)) {
      TraceFadt (Xsdt);
    }
  }
}

//
// Prints every configuration table and walks the ACPI tree, so a console log
// shows exactly what the OS loader is handed.
//
STATIC
VOID
TraceConfigurationTables (
  VOID
  )
{
  CONST EFI_CONFIGURATION_TABLE  *Table;
  CONST EFI_GUID                 *Guid;
  UINTN                          Index;

  DEBUG ((DEBUG_INFO, "OpenBoot EFI trace: ConfigTable count %u\n", (UINT32)gST->NumberOfTableEntries));
  for (Index = 0; Index < gST->NumberOfTableEntries; ++Index) {
    Table = &gST->ConfigurationTable[Index];
    Guid = &Table->VendorGuid;
    DEBUG ((DEBUG_INFO,
            "OpenBoot EFI trace: ConfigTable %u guid %08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X at 0x%lx\n",
            (UINT32)Index, Guid->Data1, (UINT32)Guid->Data2, (UINT32)Guid->Data3,
            (UINT32)Guid->Data4[0], (UINT32)Guid->Data4[1], (UINT32)Guid->Data4[2], (UINT32)Guid->Data4[3],
            (UINT32)Guid->Data4[4], (UINT32)Guid->Data4[5], (UINT32)Guid->Data4[6], (UINT32)Guid->Data4[7],
            (UINT64)(UINTN)Table->VendorTable));
  }
  for (Index = 0; Index < gST->NumberOfTableEntries; ++Index) {
    Table = &gST->ConfigurationTable[Index];
    if (CompareGuid (&Table->VendorGuid, &gEfiAcpiTableGuid) ||
        CompareGuid (&Table->VendorGuid, &gEfiAcpi10TableGuid))
    {
      TraceRsdp (Table->VendorTable);
    }
  }
}

STATIC
VOID
EFIAPI
EfiTraceReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (gBS->LocateProtocol == TraceLocateProtocol) {
    return;
  }
  TraceConfigurationTables ();
  mOriginalLocateProtocol   = gBS->LocateProtocol;
  mOriginalLocateHandle     = gBS->LocateHandle;
  mOriginalOpenProtocol     = gBS->OpenProtocol;
  mOriginalGetVariable      = gRT->GetVariable;
  mOriginalExitBootServices = gBS->ExitBootServices;
  mOriginalGetMemoryMap     = gBS->GetMemoryMap;
  mOriginalAllocatePages    = gBS->AllocatePages;
  mOriginalFreePages        = gBS->FreePages;

  gBS->LocateProtocol   = TraceLocateProtocol;
  gBS->LocateHandle     = TraceLocateHandle;
  gBS->OpenProtocol     = TraceOpenProtocol;
  gRT->GetVariable      = TraceGetVariable;
  gBS->ExitBootServices = TraceExitBootServices;
  gBS->GetMemoryMap     = TraceGetMemoryMap;
  gBS->AllocatePages    = TraceAllocatePages;
  gBS->FreePages        = TraceFreePages;
}

EFI_STATUS
EFIAPI
OpenBootEfiTraceInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_EVENT  Event;

  return gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, EfiTraceReadyToBoot, NULL,
                             &gEfiEventReadyToBootGuid, &Event);
}
