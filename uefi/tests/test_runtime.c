// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <PiDxe.h>
#include <Library/ArmHvcLib.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/ResetSystemLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>

EFI_BOOT_SERVICES *gBS;
EFI_DXE_SERVICES *gDS;
EFI_RUNTIME_SERVICES *gRT;
EFI_GUID gEfiEventVirtualAddressChangeGuid = {1, 0, 0, {0}};
EFI_GUID gEfiEventExitBootServicesGuid = {2, 0, 0, {0}};

static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_RUNTIME_EXTENSION Runtime;
    OPENBOOT_RUNTIME_DESCRIPTOR Descriptors[3];
} handoff;
static EFI_MEMORY_DESCRIPTOR final_map[3];
static UINTN final_count;
static EFI_EVENT_NOTIFY exit_notify;
static EFI_EVENT_NOTIFY virtual_notify;
static UINT64 converted_values[4];
static UINTN converted_count;

static unsigned crc_update(unsigned crc, const unsigned char *data, UINTN size)
{
    UINTN index;
    unsigned bit;
    for (index = 0; index < size; index++) {
        crc ^= data[index];
        for (bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
    }
    return crc;
}
static void seal(void)
{
    unsigned crc = 0xffffffffU;
    handoff.Core.HandoffCrc32 = 0;
    crc = ~crc_update(crc, (const unsigned char *)&handoff.Core,
                      OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    crc = ~crc_update(crc, (const unsigned char *)&handoff.Runtime,
                      handoff.Core.TotalSize - sizeof(handoff.Core));
    handoff.Core.HandoffCrc32 = crc;
}

CONST OPENBOOT_UEFI_HANDOFF *EFIAPI OpenBootHandoffGet(VOID) { return &handoff.Core; }
VOID EFIAPI OpenBootHandoffSet(IN CONST OPENBOOT_UEFI_HANDOFF *Handoff) {}
VOID EFIAPI CpuDeadLoop(VOID) { assert(0); }
VOID ArmCallHvc(IN OUT ARM_HVC_ARGS *Args) { assert(0); }  // no EL2 record in this handoff

static EFI_STATUS EFIAPI allocate_pages(EFI_ALLOCATE_TYPE Type, EFI_MEMORY_TYPE MemoryType,
    UINTN Pages, EFI_PHYSICAL_ADDRESS *Base)
{
    assert(final_count < 3 && Type == AllocateAddress);
    final_map[final_count].Type = MemoryType;
    final_map[final_count].PhysicalStart = *Base;
    final_map[final_count].NumberOfPages = Pages;
    final_count++;
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI add_memory(EFI_GCD_MEMORY_TYPE Type,
    EFI_PHYSICAL_ADDRESS Base, UINT64 Length, UINT64 Capabilities)
{
    assert(final_count < 3 && Type == EfiGcdMemoryTypeMemoryMappedIo);
    final_map[final_count].Type = EfiMemoryMappedIO;
    final_map[final_count].PhysicalStart = Base;
    final_map[final_count].NumberOfPages = Length / 4096;
    final_map[final_count].Attribute = Capabilities;
    final_count++;
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI set_attributes(EFI_PHYSICAL_ADDRESS Base, UINT64 Length, UINT64 Attributes)
{
    UINTN index;
    for (index = 0; index < final_count; index++) {
        if (final_map[index].PhysicalStart == Base) {
            final_map[index].Attribute = Attributes;
            return EFI_SUCCESS;
        }
    }
    return EFI_NOT_FOUND;
}
static EFI_STATUS EFIAPI create_event(UINT32 Type, EFI_TPL Tpl,
    EFI_EVENT_NOTIFY Notify, CONST VOID *Context, CONST EFI_GUID *Group, EFI_EVENT *Event)
{
    if (Group->Data1 == 1)
        virtual_notify = Notify;
    if (Group->Data1 == 2)
        exit_notify = Notify;
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI convert(UINTN Options, VOID **Address)
{
    UINTN index;
    UINT64 physical = (UINT64)(UINTN)*Address;
    for (index = 0; index < final_count; index++) {
        UINT64 bytes = final_map[index].NumberOfPages * 4096;
        if (physical >= final_map[index].PhysicalStart &&
            physical < final_map[index].PhysicalStart + bytes) {
            *Address = (VOID *)(UINTN)(physical - final_map[index].PhysicalStart +
                                      final_map[index].VirtualStart);
            converted_values[converted_count++] = (UINT64)(UINTN)*Address;
            return EFI_SUCCESS;
        }
    }
    return EFI_NOT_FOUND;
}
EFI_STATUS EFIAPI EfiConvertPointer(UINTN Options, VOID **Address)
{
    return convert(Options, Address);
}

extern EFI_STATUS EFIAPI OpenBootRuntimeInitialize(EFI_HANDLE, EFI_SYSTEM_TABLE *);
extern RETURN_STATUS EFIAPI OpenBootResetSystemLibConstructor(VOID);

static void initialize(void)
{
    static EFI_BOOT_SERVICES services;
    static EFI_DXE_SERVICES dxe_services;
    static EFI_RUNTIME_SERVICES runtime_services;
    UINTN index;
    memset(&services, 0, sizeof(services));
    memset(&dxe_services, 0, sizeof(dxe_services));
    memset(&runtime_services, 0, sizeof(runtime_services));
    services.AllocatePages = allocate_pages;
    services.CreateEventEx = create_event;
    dxe_services.AddMemorySpace = add_memory;
    dxe_services.SetMemorySpaceAttributes = set_attributes;
    runtime_services.ConvertPointer = convert;
    gBS = &services;
    gDS = &dxe_services;
    gRT = &runtime_services;
    memset(&handoff, 0, sizeof(handoff));
    handoff.Core.Signature = OPENBOOT_UEFI_HANDOFF_SIGNATURE;
    handoff.Core.Version = OPENBOOT_UEFI_HANDOFF_VERSION;
    handoff.Core.HeaderSize = sizeof(handoff.Core);
    handoff.Core.TotalSize = sizeof(handoff);
    handoff.Core.FirmwareBase = 0x100000000ULL;
    handoff.Core.FirmwareSize = 0x800000;
    handoff.Core.FvBase = handoff.Core.FirmwareBase + 0x20000;
    handoff.Core.FvSize = 0x7e0000;
    handoff.Core.SystemMemoryBase = handoff.Core.FirmwareBase;
    handoff.Core.SystemMemorySize = 0x4000000;
    handoff.Core.UefiMemoryBase = handoff.Core.FirmwareBase + 0x800000;
    handoff.Core.UefiMemorySize = 0x2000000;
    handoff.Core.StackBase = handoff.Core.UefiMemoryBase + 0x1000000;
    handoff.Core.StackSize = 0x10000;
    handoff.Core.Flags = OPENBOOT_HANDOFF_HAS_RESET;
    handoff.Runtime.Header.Type = OPENBOOT_EXT_RUNTIME;
    handoff.Runtime.Header.Size = sizeof(handoff.Runtime) + sizeof(handoff.Descriptors);
    handoff.Runtime.DescriptorCount = 3;
    for (index = 0; index < 3; index++) {
        handoff.Descriptors[index].NumberOfPages = index == 0 ? 4 : (index == 1 ? 2 : 1);
        handoff.Descriptors[index].Attribute = EFI_MEMORY_RUNTIME;
        handoff.Descriptors[index].VirtualStart = 0xffff800000000000ULL + index * 0x10000000ULL;
    }
    handoff.Descriptors[0].Type = EfiRuntimeServicesCode;
    handoff.Descriptors[0].PhysicalStart = 0x80000000;
    handoff.Descriptors[0].Attribute |= EFI_MEMORY_XP;
    handoff.Descriptors[1].Type = EfiRuntimeServicesData;
    handoff.Descriptors[1].PhysicalStart = 0x80010000;
    handoff.Descriptors[2].Type = EfiMemoryMappedIO;
    handoff.Descriptors[2].PhysicalStart = 0x500000000ULL;
    handoff.Descriptors[2].Attribute |= EFI_MEMORY_UC;
    for (index = 0; index < 3; index++) {
        handoff.Descriptors[index].VirtualStart += handoff.Descriptors[index].PhysicalStart;
        final_map[index].VirtualStart = handoff.Descriptors[index].VirtualStart;
    }
    handoff.Core.ResetHandler = handoff.Descriptors[0].PhysicalStart + 0x100;
    handoff.Core.ResetContext = handoff.Descriptors[1].PhysicalStart + 0x20;
    seal();
}

int main(void)
{
    UINT64 saved_physical;
    initialize();
    assert(OpenBootHandoffValidate(&handoff.Core) == EFI_SUCCESS);
    saved_physical = handoff.Descriptors[1].PhysicalStart;
    handoff.Descriptors[1].PhysicalStart = handoff.Descriptors[0].PhysicalStart;
    seal();
    assert(OpenBootHandoffValidate(&handoff.Core) == EFI_INVALID_PARAMETER);
    handoff.Descriptors[1].PhysicalStart = saved_physical;
    saved_physical = handoff.Descriptors[2].VirtualStart;
    handoff.Descriptors[2].VirtualStart = 0;
    seal();
    assert(OpenBootHandoffValidate(&handoff.Core) == EFI_INVALID_PARAMETER);
    handoff.Descriptors[2].VirtualStart = saved_physical;
    seal();
    assert(OpenBootHandoffValidate(&handoff.Core) == EFI_SUCCESS);

    assert(OpenBootRuntimeInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(final_count == 3 && exit_notify != NULL && virtual_notify == NULL);
    assert(final_map[0].Type == EfiRuntimeServicesCode && final_map[0].NumberOfPages == 4);
    assert(final_map[1].Type == EfiRuntimeServicesData && final_map[1].NumberOfPages == 2);
    assert(final_map[2].Type == EfiMemoryMappedIO && final_map[2].NumberOfPages == 1);
    assert((final_map[0].Attribute & EFI_MEMORY_XP) != 0);
    assert((final_map[2].Attribute & EFI_MEMORY_UC) != 0);

    assert(OpenBootResetSystemLibConstructor() == RETURN_SUCCESS);
    assert(virtual_notify != NULL);
    virtual_notify(NULL, NULL);
    assert(converted_count == 2);
    assert(converted_values[0] == handoff.Descriptors[1].VirtualStart + 0x20);
    assert(converted_values[1] == handoff.Descriptors[0].VirtualStart + 0x100);
    exit_notify(NULL, NULL);
    assert(OpenBootRuntimeInitialize(NULL, NULL) == EFI_ACCESS_DENIED);

    puts("OpenBoot runtime/ExitBootServices tests OK");
    return 0;
}
