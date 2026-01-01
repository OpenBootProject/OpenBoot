// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#define _POSIX_C_SOURCE 200809L
#include <sys/types.h>

#include "openboot_uefi_storage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);   \
            exit(1);                                                                   \
        }                                                                              \
    } while (0)

/* The same bytes test_exfat.c checks, but through the UEFI SimpleFileSystem / File protocols a
 * PE image uses: Open, GetInfo (64-bit FileSize), SetPosition beyond 4 GiB, Read. */

static int file_read(void *context, uint64_t offset, void *buffer, size_t size)
{
    FILE *file = context;
    if (fseeko(file, (off_t)offset, SEEK_SET))
        return -1;
    return fread(buffer, 1, size, file) == size ? 0 : -1;
}

static uint8_t big_byte(uint64_t index)
{
    return (uint8_t)((index * 0x9E3779B97F4A7C15ull) >> 56);
}

static struct openboot_uefi_volume volume;

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    FILE *image = fopen(argv[1], "rb");
    CHECK(image);
    CHECK(openboot_uefi_exfat_mount(&volume, image, file_read) == 0);
    EFI_FILE_PROTOCOL *root = NULL, *file = NULL;
    CHECK(volume.simple_fs.OpenVolume(&volume.simple_fs, &root) == EFI_SUCCESS);
    CHECK(root->Open(root, &file, (CHAR16 *)u"big.bin", EFI_FILE_MODE_READ, 0) == EFI_SUCCESS);

    EFI_GUID info_id = EFI_FILE_INFO_ID;
    UINT8 info_buffer[256];
    UINTN info_size = sizeof(info_buffer);
    CHECK(file->GetInfo(file, &info_id, &info_size, info_buffer) == EFI_SUCCESS);
    EFI_FILE_INFO *info = (EFI_FILE_INFO *)info_buffer;
    const UINT64 four_gib = 1ull << 32;
    CHECK(info->FileSize == four_gib + 100000);
    CHECK(!(info->Attribute & EFI_FILE_ATTRIBUTE_DIRECTORY));

    CHECK(file->SetPosition(file, four_gib - 512) == EFI_SUCCESS);
    uint8_t buffer[1024];
    UINTN size = sizeof(buffer);
    CHECK(file->Read(file, &size, buffer) == EFI_SUCCESS && size == sizeof(buffer));
    for (unsigned i = 0; i < sizeof(buffer); i++)
        CHECK(buffer[i] == big_byte(four_gib - 512 + i));
    UINT64 position = 0;
    CHECK(file->GetPosition(file, &position) == EFI_SUCCESS && position == four_gib + 512);

    CHECK(file->SetPosition(file, four_gib + 4096) == EFI_SUCCESS);
    size = 4096;
    uint8_t window[4096];
    CHECK(file->Read(file, &size, window) == EFI_SUCCESS && size == sizeof(window));
    for (unsigned i = 0; i < sizeof(window); i++)
        CHECK(window[i] == big_byte(four_gib + 4096 + i));

    CHECK(file->SetPosition(file, info->FileSize) == EFI_SUCCESS);
    size = 16;
    CHECK(file->Read(file, &size, buffer) == EFI_SUCCESS && size == 0);
    CHECK(file->SetPosition(file, info->FileSize + 1) != EFI_SUCCESS);
    CHECK(file->Close(file) == EFI_SUCCESS);

    CHECK(root->Open(root, &file, (CHAR16 *)u"missing.bin", EFI_FILE_MODE_READ, 0) == EFI_NOT_FOUND);
    CHECK(root->Open(root, &file, (CHAR16 *)u"big.bin", EFI_FILE_MODE_WRITE, 0) ==
          EFI_WRITE_PROTECTED);
    CHECK(root->Close(root) == EFI_SUCCESS);
    fclose(image);
    puts("UEFI exFAT SimpleFileSystem tests OK");
    return 0;
}
