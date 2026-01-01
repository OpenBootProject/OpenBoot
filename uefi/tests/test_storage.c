// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <assert.h>
#include "device_path_check.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <PiDxe.h>
#include <Library/OpenBootHandoffLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/BlockIo.h>

EFI_BOOT_SERVICES *gBS;
EFI_GUID gEfiBlockIoProtocolGuid = {0x964e5b21, 0x6459, 0x11d2,
                                    {0x8e, 0x39, 0, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
EFI_GUID gEfiDevicePathProtocolGuid = {0x09576e91, 0x6d3f, 0x11d2,
                                       {0x8e, 0x39, 0, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};

static OPENBOOT_UEFI_HANDOFF handoff;
static unsigned char disk[32 * 512];
static unsigned calls;
static unsigned chunks[8];
static INT32 callback_result;
static EFI_BLOCK_IO_PROTOCOL *installed;

VOID *EFIAPI ZeroMem(VOID *Buffer, UINTN Length)
{
    return memset(Buffer, 0, Length);
}

CONST OPENBOOT_UEFI_HANDOFF *EFIAPI OpenBootHandoffGet(VOID)
{
    return &handoff;
}

VOID EFIAPI OpenBootHandoffSet(IN CONST OPENBOOT_UEFI_HANDOFF *Handoff)
{
}

static EFI_STATUS EFIAPI install(EFI_HANDLE *Handle, ...)
{
    va_list args;
    EFI_GUID *guid;
    VOID *interface;

    (void)Handle;
    va_start(args, Handle);
    guid = va_arg(args, EFI_GUID *);
    interface = va_arg(args, VOID *);
    if (guid->Data1 == 0x964e5b21)
        installed = interface;
    for (EFI_GUID *g = guid; g != NULL; g = va_arg(args, EFI_GUID *)) {
        VOID *i = (g == guid) ? interface : va_arg(args, VOID *);
        if (g->Data1 == DEVICE_PATH_GUID_DATA1)
            check_device_path(i);
    }
    va_end(args);
    return EFI_SUCCESS;
}

static INT32 EFIAPI read_blocks(VOID *Context, UINT64 Lba, UINTN Count, VOID *Buffer)
{
    (void)Context;
    assert(calls < 8);
    chunks[calls++] = Count;
    if (callback_result != OPENBOOT_STORAGE_SUCCESS)
        return callback_result;
    if (Lba >= 32 || Count > 32 - Lba)
        return OPENBOOT_STORAGE_BAD_ARGUMENT;
    memcpy(Buffer, disk + Lba * 512, Count * 512);
    return OPENBOOT_STORAGE_SUCCESS;
}

static void initialize(void)
{
    static EFI_BOOT_SERVICES services;
    memset(&services, 0, sizeof(services));
    services.InstallMultipleProtocolInterfaces = install;
    gBS = &services;
    memset(&handoff, 0, sizeof(handoff));
    handoff.Flags = OPENBOOT_HANDOFF_HAS_STORAGE;
    handoff.StorageRead = (UINT64)(uintptr_t)read_blocks;
    handoff.StorageBlockCount = 32;
    handoff.StorageMaxTransferBlocks = 3;
    handoff.StorageBlockSize = 512;
    handoff.StorageMediaId = 7;
    handoff.StorageFlags = OPENBOOT_STORAGE_REMOVABLE | OPENBOOT_STORAGE_READ_ONLY;
    for (unsigned i = 0; i < sizeof(disk); i++)
        disk[i] = (unsigned char)(i * 17 + 3);
    calls = 0;
    memset(chunks, 0, sizeof(chunks));
    callback_result = OPENBOOT_STORAGE_SUCCESS;
    installed = NULL;
}

extern EFI_STATUS EFIAPI OpenBootStorageInitialize(EFI_HANDLE, EFI_SYSTEM_TABLE *);
extern EFI_STATUS EFIAPI OpenBootStorageReadBlocks(EFI_BLOCK_IO_PROTOCOL *, UINT32,
                                                    EFI_LBA, UINTN, VOID *);
extern EFI_STATUS EFIAPI OpenBootStorageWriteBlocks(EFI_BLOCK_IO_PROTOCOL *, UINT32,
                                                     EFI_LBA, UINTN, VOID *);
extern EFI_STATUS EFIAPI OpenBootStorageReset(EFI_BLOCK_IO_PROTOCOL *, BOOLEAN);

int main(void)
{
    unsigned char out[8 * 512];

    initialize();
    assert(OpenBootStorageInitialize(NULL, NULL) == EFI_SUCCESS);
    assert(installed != NULL);
    assert(installed->Media->LastBlock == 31);
    assert(installed->Media->BlockSize == 512);
    memset(out, 0, sizeof(out));
    assert(OpenBootStorageReadBlocks(installed, 7, 2, sizeof(out), out) == EFI_SUCCESS);
    assert(calls == 3 && chunks[0] == 3 && chunks[1] == 3 && chunks[2] == 2);
    assert(memcmp(out, disk + 2 * 512, sizeof(out)) == 0);

    assert(OpenBootStorageReadBlocks(installed, 7, 2, 1, out) == EFI_BAD_BUFFER_SIZE);
    assert(OpenBootStorageReadBlocks(installed, 7, 2, sizeof(out), NULL) == EFI_INVALID_PARAMETER);
    assert(OpenBootStorageReadBlocks(installed, 7, 31, sizeof(out), out) == EFI_INVALID_PARAMETER);
    assert(OpenBootStorageReadBlocks(installed, 6, 2, sizeof(out), out) == EFI_MEDIA_CHANGED);
    assert(OpenBootStorageReadBlocks(installed, 7, 2, 0, NULL) == EFI_SUCCESS);
    assert(OpenBootStorageWriteBlocks(installed, 7, 2, 512, out) == EFI_WRITE_PROTECTED);
    assert(OpenBootStorageReset(installed, FALSE) == EFI_UNSUPPORTED);

    callback_result = OPENBOOT_STORAGE_NO_MEDIA;
    assert(OpenBootStorageReadBlocks(installed, 7, 2, sizeof(out), out) == EFI_NO_MEDIA);
    assert(OpenBootStorageReadBlocks(installed, 7, 2, sizeof(out), out) == EFI_NO_MEDIA);

    initialize();
    assert(OpenBootStorageInitialize(NULL, NULL) == EFI_SUCCESS);
    callback_result = OPENBOOT_STORAGE_MEDIA_CHANGED;
    assert(OpenBootStorageReadBlocks(installed, 7, 2, sizeof(out), out) == EFI_MEDIA_CHANGED);
    callback_result = OPENBOOT_STORAGE_IO_ERROR;
    assert(OpenBootStorageReadBlocks(installed, 7, 2, sizeof(out), out) == EFI_DEVICE_ERROR);

    puts("OpenBoot storage tests OK");
    return 0;
}
