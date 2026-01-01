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
    struct openboot_uefi_fat32_volume volume;
    assert(openboot_uefi_fat32_mount(&volume, file, file_read) == 0);
    EFI_FILE_PROTOCOL *root = 0;
    assert(volume.simple_fs.OpenVolume(&volume.simple_fs, &root) == EFI_SUCCESS);

    EFI_FILE_PROTOCOL *boot = 0;
    assert(root->Open(root, &boot, (CHAR16 *)u"EFI\\BOOT\\BOOTAA64.EFI", EFI_FILE_MODE_READ, 0) ==
           EFI_SUCCESS);
    static const char expected[] = "OpenBoot fake bootmgfw\n";
    char text[sizeof(expected)] = {0};
    UINTN size = sizeof(text) - 1;
    assert(boot->Read(boot, &size, text) == EFI_SUCCESS);
    assert(size == sizeof(text) - 1 && !memcmp(text, expected, sizeof(expected)));
    UINT64 position = 0;
    assert(boot->GetPosition(boot, &position) == EFI_SUCCESS && position == size);
    assert(boot->SetPosition(boot, 0) == EFI_SUCCESS);
    assert(boot->Close(boot) == EFI_SUCCESS);
    assert(root->Close(root) == EFI_SUCCESS);
    fclose(file);
    puts("UEFI FAT32 SimpleFileSystem tests OK");
    return 0;
}
