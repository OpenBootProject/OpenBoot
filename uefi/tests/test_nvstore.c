// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <PiDxe.h>
#include <Guid/NvVarStoreFormatted.h>
#include <Guid/SystemNvDataGuid.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/OpenBootQspiLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/VariableFlashInfoLib.h>
#include <Protocol/FirmwareVolumeBlock.h>
#include "qspi_mock.h"

EFI_BOOT_SERVICES *gBS;
EFI_GUID gEfiFirmwareVolumeBlockProtocolGuid = {0x8f644fa9, 0xe850, 0x4db1, {0x9c, 0xe2, 0xb, 0x44, 0x69, 0x8e, 0x8d, 0xa4}};
EFI_GUID gEfiEventVirtualAddressChangeGuid;
EFI_GUID gEfiSystemNvDataFvGuid = {0x56fdc2a5, 0x7e34, 0x4e4f, {0x8c, 0x85, 0x2b, 0x7a, 0x24, 0x48, 0x84, 0x24}};
EFI_GUID gEfiAuthenticatedVariableGuid = {0xaaf32c78, 0x947b, 0x439a, {0xa1, 0x80, 0x2e, 0x14, 0x4e, 0xc3, 0x77, 0x92}};

static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_NVSTORE_EXTENSION Ext;
} handoff;
static EFI_FIRMWARE_VOLUME_BLOCK_PROTOCOL *fvb;
static UINT64 cache_base;
static UINT32 variable_store_size;
static EFI_EVENT_NOTIFY virtual_notify;
static VOID *allocations[8];
static UINTN allocation_count;

static void release_allocations(void)
{
    UINTN index;
    for (index = 0; index < allocation_count; index++)
        free(allocations[index]);
    allocation_count = 0;
}

static void track_allocation(VOID *memory)
{
    assert(memory != NULL && allocation_count < 8);
    allocations[allocation_count++] = memory;
}

VOID *EFIAPI ZeroMem(VOID *Buffer, UINTN Length) { return memset(Buffer, 0, Length); }
VOID *EFIAPI CopyMem(VOID *Dest, CONST VOID *Src, UINTN Length) { return memmove(Dest, Src, Length); }
VOID *EFIAPI SetMem(VOID *Buffer, UINTN Length, UINT8 Value) { return memset(Buffer, Value, Length); }
BOOLEAN EFIAPI CompareGuid(CONST GUID *a, CONST GUID *b) { return memcmp(a, b, sizeof(GUID)) == 0; }
GUID *EFIAPI CopyGuid(GUID *dest, CONST GUID *src) { return memcpy(dest, src, sizeof(GUID)); }
UINTN EFIAPI MicroSecondDelay(UINTN MicroSeconds) { return MicroSeconds; }
UINT16 EFIAPI CalculateSum16(CONST UINT16 *Buffer, UINTN Length)
{
    UINT16 sum = 0;
    UINTN index;
    for (index = 0; index < Length / 2; index++)
        sum = (UINT16)(sum + Buffer[index]);
    return sum;
}
UINT16 EFIAPI CalculateCheckSum16(CONST UINT16 *Buffer, UINTN Length)
{
    return (UINT16)(0x10000 - CalculateSum16(Buffer, Length));
}
VOID *EFIAPI AllocateRuntimeCopyPool(UINTN Size, CONST VOID *Buffer)
{
    VOID *copy = malloc(Size);
    assert(copy != NULL);
    memcpy(copy, Buffer, Size);
    track_allocation(copy);
    return copy;
}
VOID *EFIAPI AllocateRuntimePages(UINTN Pages)
{
    VOID *memory = calloc(Pages, 4096);
    assert(memory != NULL);
    track_allocation(memory);
    return memory;
}
RETURN_STATUS TestPcdSet64(UINT64 Value) { cache_base = Value; return RETURN_SUCCESS; }
RETURN_STATUS TestPcdSet32(UINT32 Value) { variable_store_size = Value; return RETURN_SUCCESS; }
UINT64 TestPcdGet64(VOID) { return cache_base; }
CONST OPENBOOT_UEFI_HANDOFF *EFIAPI OpenBootHandoffGet(VOID) { return &handoff.Core; }
VOID EFIAPI OpenBootHandoffSet(IN CONST OPENBOOT_UEFI_HANDOFF *Handoff) {}
EFI_STATUS EFIAPI EfiConvertPointer(UINTN Options, VOID **Address) { return EFI_SUCCESS; }
static EFI_STATUS EFIAPI install(EFI_HANDLE *Handle, ...)
{
    va_list args;
    EFI_GUID *guid;
    VOID *interface;
    va_start(args, Handle);
    guid = va_arg(args, EFI_GUID *);
    interface = va_arg(args, VOID *);
    if (guid->Data1 == gEfiFirmwareVolumeBlockProtocolGuid.Data1)
        fvb = interface;
    va_end(args);
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI create_event(UINT32 Type, EFI_TPL Tpl,
    EFI_EVENT_NOTIFY Notify, CONST VOID *Context, CONST EFI_GUID *Group, EFI_EVENT *Event)
{
    virtual_notify = Notify;
    return EFI_SUCCESS;
}

extern EFI_STATUS EFIAPI OpenBootNvStoreInitialize(EFI_HANDLE, EFI_SYSTEM_TABLE *);

static void initialize(UINT32 flags)
{
    static EFI_BOOT_SERVICES services;
    release_allocations();
    memset(&services, 0, sizeof(services));
    services.InstallMultipleProtocolInterfaces = install;
    services.CreateEventEx = create_event;
    gBS = &services;
    QspiMockReset();
    memset(&handoff, 0, sizeof(handoff));
    handoff.Core.TotalSize = sizeof(handoff);
    handoff.Ext.Header.Type = OPENBOOT_EXT_NVSTORE;
    handoff.Ext.Header.Size = sizeof(handoff.Ext);
    handoff.Ext.ControllerPBase = QspiMockPBase();
    handoff.Ext.ControllerCBase = QspiMockCBase();
    handoff.Ext.VariableBase = 0x10000;
    handoff.Ext.VariableSize = 0x10000;
    handoff.Ext.FtwWorkingBase = 0x20000;
    handoff.Ext.FtwWorkingSize = 0x1000;
    handoff.Ext.FtwSpareBase = 0x21000;
    handoff.Ext.FtwSpareSize = 0x10000;
    handoff.Ext.EraseSize = 0x1000;
    handoff.Ext.Flags = flags;
    handoff.Ext.JedecId = 0xC88317;
    handoff.Ext.SectorCount = 2048;
    handoff.Ext.PageSize = 256;
    handoff.Ext.BlockEraseSize = 0x10000;
    if ((flags & OPENBOOT_NVSTORE_CLOCK_CONFIGURED) != 0) {
        handoff.Ext.NclkHz = 405000000;
        handoff.Ext.SpiClockPeriodNs = 25;
        handoff.Ext.SpiClockHz = 40000000;
    }
    fvb = NULL;
    cache_base = 0;
    variable_store_size = 0x10000;
    assert(OpenBootNvStoreInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(fvb != NULL && cache_base != 0 && variable_store_size == handoff.Ext.VariableSize);
}

int main(void)
{
    UINT8 data[4096];
    UINT8 output[4096];
    UINT8 before[16];
    EFI_PHYSICAL_ADDRESS address;
    UINT64 length;
    UINTN bytes;
    UINTN blocks;
    UINTN index;
    UINT32 transactions;
    EFI_STATUS status;

    initialize(OPENBOOT_NVSTORE_WRITE_ENABLE);
    bytes = 16;
    assert(fvb->Read(fvb, 0, 0, &bytes, output) == EFI_SUCCESS);
    for (index = 0; index < bytes; index++)
        assert(output[index] == 0xff);
    bytes = 1;
    transactions = QspiMockTransactionCount();
    assert(fvb->Write(fvb, 0, 0, &bytes, data) == EFI_WRITE_PROTECTED);
    assert(fvb->EraseBlocks(fvb, 0, 1, EFI_LBA_LIST_TERMINATOR) == EFI_WRITE_PROTECTED);
    assert(QspiMockTransactionCount() == transactions);

    initialize(OPENBOOT_NVSTORE_WRITE_ENABLE | OPENBOOT_NVSTORE_CLOCK_CONFIGURED);
    assert(QspiMockClockDivider() == 8);
    assert(*(UINT32 *)(QspiMockFlash() + handoff.Ext.VariableBase + 40) == EFI_FVH_SIGNATURE);
    assert(fvb->GetPhysicalAddress(fvb, &address) == EFI_SUCCESS && address == cache_base);
    assert(fvb->GetBlockSize(fvb, 0, &bytes, &blocks) == EFI_SUCCESS);
    assert(bytes == 0x1000 && blocks == 33);
    bytes = 4;
    assert(fvb->Read(fvb, 0, 40, &bytes, output) == EFI_SUCCESS);
    assert(*(UINT32 *)output == EFI_FVH_SIGNATURE);

    for (index = 0; index < sizeof(data); index++)
        data[index] = (UINT8)(index * 7 + 3);
    bytes = 300;
    assert(fvb->Write(fvb, 1, 16, &bytes, data) == EFI_SUCCESS && bytes == 300);
    assert(memcmp(QspiMockFlash() + handoff.Ext.VariableBase + 0x1010, data, 300) == 0);
    assert(memcmp((VOID *)(UINTN)(cache_base + 0x1010), data, 300) == 0);

    bytes = sizeof(data);
    assert(fvb->Write(fvb, 1, 0xffc, &bytes, data) == EFI_BAD_BUFFER_SIZE && bytes == 4);
    assert(QspiMockFlash()[handoff.Ext.VariableBase + 0x2000] == 0xff);
    transactions = QspiMockTransactionCount();
    bytes = 1;
    assert(fvb->Write(fvb, 33, 0, &bytes, data) == EFI_INVALID_PARAMETER);
    assert(fvb->EraseBlocks(fvb, 1, 1, 33, 1, EFI_LBA_LIST_TERMINATOR) == EFI_INVALID_PARAMETER);
    assert(QspiMockTransactionCount() == transactions);
    assert(fvb->EraseBlocks(fvb, 1, 1, EFI_LBA_LIST_TERMINATOR) == EFI_SUCCESS);
    for (index = 0; index < 0x1000; index++) {
        assert(QspiMockFlash()[handoff.Ext.VariableBase + 0x1000 + index] == 0xff);
        assert(*(UINT8 *)(UINTN)(cache_base + 0x1000 + index) == 0xff);
    }

    memcpy(before, (VOID *)(UINTN)(cache_base + 0x2000), sizeof(before));
    QspiMockSetCompletionTimeout(TRUE);
    bytes = 16;
    status = fvb->Write(fvb, 2, 0, &bytes, data);
    assert(status == EFI_TIMEOUT);
    assert(memcmp(before, (VOID *)(UINTN)(cache_base + 0x2000), sizeof(before)) == 0);

    assert(GetVariableFlashNvStorageInfo(&address, &length) == EFI_SUCCESS);
    assert(address == cache_base && length == handoff.Ext.VariableSize);
    assert(GetVariableFlashFtwWorkingInfo(&address, &length) == EFI_SUCCESS);
    assert(address == cache_base + handoff.Ext.VariableSize && length == handoff.Ext.FtwWorkingSize);
    assert(GetVariableFlashFtwSpareInfo(&address, &length) == EFI_SUCCESS);
    assert(address == cache_base + handoff.Ext.VariableSize + handoff.Ext.FtwWorkingSize);
    assert(length == handoff.Ext.FtwSpareSize);
    virtual_notify(NULL, NULL);
    release_allocations();

    puts("OpenBoot NV store tests OK");
    return 0;
}
