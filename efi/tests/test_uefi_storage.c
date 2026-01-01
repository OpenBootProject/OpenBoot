// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "openboot_uefi_storage.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int file_read(void *context, uint64_t offset, void *buffer, size_t size)
{
    FILE *file = context;
    if (fseek(file, (long)offset, SEEK_SET))
        return -1;
    return fread(buffer, 1, size, file) == size ? 0 : -1;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    FILE *file = fopen(argv[1], "rb");
    assert(file);
    assert(!fseek(file, 0, SEEK_END));
    uint64_t bytes = (uint64_t)ftell(file);
    assert(!fseek(file, 0, SEEK_SET));

    struct openboot_uefi_block_device block;
    openboot_uefi_block_device_init(&block, file, file_read, 2048, bytes / 2048 - 1, 1);
    uint8_t sector[2048];
    assert(block.protocol.ReadBlocks(&block.protocol, 0, 256, sizeof(sector), sector) == EFI_SUCCESS);
    assert(sector[0] == 2 && sector[1] == 0);
    assert(block.protocol.ReadBlocks(&block.protocol, 0, 256, 123, sector) ==
           EFI_BAD_BUFFER_SIZE);
    assert(block.protocol.ReadBlocks(&block.protocol, 1, 256, sizeof(sector), sector) ==
           EFI_MEDIA_CHANGED);
    assert(block.protocol.ReadBlocks(&block.protocol, 1, 256, sizeof(sector), 0) ==
           EFI_MEDIA_CHANGED);
    block.media.MediaPresent = 0;
    assert(block.protocol.ReadBlocks(&block.protocol, 0, 256, sizeof(sector), sector) ==
           EFI_NO_MEDIA);
    assert(block.protocol.ReadBlocks(&block.protocol, 0, 256, sizeof(sector), 0) ==
           EFI_NO_MEDIA);
    block.media.MediaPresent = 1;

    struct openboot_uefi_udf_volume volume;
    assert(openboot_uefi_udf_mount(&volume, file, file_read) == 0);
    EFI_FILE_PROTOCOL *root = 0;
    assert(volume.simple_fs.OpenVolume(&volume.simple_fs, &root) == EFI_SUCCESS);
    assert(root);

    EFI_FILE_PROTOCOL *boot = 0;
    assert(root->Open(root, &boot, (CHAR16 *)u"EFI\\BOOT\\BOOTAA64.EFI", EFI_FILE_MODE_READ, 0) ==
           EFI_SUCCESS);
    assert(boot);
    assert(boot->GetInfo);
    EFI_GUID info_guid = EFI_FILE_INFO_ID;
    UINTN info_size = 0;
    assert(boot->GetInfo(boot, &info_guid, &info_size, 0) == EFI_BUFFER_TOO_SMALL);
    assert(info_size == sizeof(EFI_FILE_INFO) + 2);
    UINT8 info_bytes[sizeof(EFI_FILE_INFO) + 2];
    memset(info_bytes, 0xa5, sizeof(info_bytes));
    assert(boot->GetInfo(boot, &info_guid, &info_size, info_bytes) == EFI_SUCCESS);
    EFI_FILE_INFO *info = (void *)info_bytes;
    assert(info->Size == sizeof(info_bytes));
    assert(info->FileSize == 3120648 && info->PhysicalSize == 3120648);
    assert(info->Attribute == EFI_FILE_ATTRIBUTE_READ_ONLY);
    assert(info_bytes[sizeof(info_bytes) - 2] == 0 && info_bytes[sizeof(info_bytes) - 1] == 0);

    uint8_t pe[4096];
    UINTN size = sizeof(pe);
    assert(boot->Read(boot, &size, pe) == EFI_SUCCESS);
    assert(size == sizeof(pe));
    assert(pe[0] == 'M' && pe[1] == 'Z');
    UINT64 position = 0;
    assert(boot->GetPosition(boot, &position) == EFI_SUCCESS && position == sizeof(pe));
    assert(boot->SetPosition(boot, 0) == EFI_SUCCESS);
    assert(boot->SetPosition(boot, UINT64_MAX) == EFI_INVALID_PARAMETER);
    size = 2;
    assert(boot->Read(boot, &size, pe) == EFI_SUCCESS && size == 2);
    assert(boot->Close(boot) == EFI_SUCCESS);
    assert(boot->Close(boot) == EFI_INVALID_PARAMETER);

    boot = (void *)1;
    assert(root->Open(root, &boot, (CHAR16 *)u"SOURCES\\NOTFOUND.WIM", EFI_FILE_MODE_READ, 0) ==
           EFI_NOT_FOUND);
    assert(boot == 0);

    EFI_FILE_PROTOCOL *efi_directory = 0;
    assert(root->Open(root, &efi_directory, (CHAR16 *)u"EFI", EFI_FILE_MODE_READ, 0) ==
           EFI_SUCCESS);
    assert(efi_directory->Open(efi_directory, &boot,
                               (CHAR16 *)u"BOOT\\..\\BOOT\\BOOTAA64.EFI",
                               EFI_FILE_MODE_READ, 0) == EFI_SUCCESS);
    assert(boot->Close(boot) == EFI_SUCCESS);
    assert(efi_directory->Close(efi_directory) == EFI_SUCCESS);
    assert(root->Open(root, &boot, (CHAR16 *)u"..\\..\\EFI\\BOOT\\BOOTAA64.EFI",
                      EFI_FILE_MODE_READ, 0) == EFI_INVALID_PARAMETER);
    assert(root->Open(root, &boot, (CHAR16 *)u"EFI\\BOOT\\BOOTAA64.EFI",
                      EFI_FILE_MODE_WRITE, 0) == EFI_WRITE_PROTECTED);
    assert(root->Open(root, &boot, (CHAR16 *)u"EFI\\é", EFI_FILE_MODE_READ, 0) ==
           EFI_INVALID_PARAMETER);

    EFI_FILE_PROTOCOL *handles[OPENBOOT_UEFI_MAX_FILES];
    handles[0] = root;
    for (UINTN index = 1; index < OPENBOOT_UEFI_MAX_FILES; index++)
        assert(root->Open(root, &handles[index], (CHAR16 *)u"EFI\\BOOT\\BOOTAA64.EFI",
                          EFI_FILE_MODE_READ, 0) == EFI_SUCCESS);
    EFI_FILE_PROTOCOL *extra = (void *)1;
    assert(root->Open(root, &extra, (CHAR16 *)u"EFI\\BOOT\\BOOTAA64.EFI", EFI_FILE_MODE_READ, 0) ==
           EFI_OUT_OF_RESOURCES);
    assert(extra == 0);
    assert(handles[1]->Close(handles[1]) == EFI_SUCCESS);
    assert(root->Open(root, &handles[1], (CHAR16 *)u"EFI\\BOOT\\BOOTAA64.EFI",
                      EFI_FILE_MODE_READ, 0) == EFI_SUCCESS);
    for (UINTN index = 0; index < OPENBOOT_UEFI_MAX_FILES; index++)
        assert(handles[index]->Close(handles[index]) == EFI_SUCCESS);
    fclose(file);
    puts("UEFI storage protocol tests OK");
    return 0;
}
