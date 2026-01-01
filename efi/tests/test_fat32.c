// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "openboot_fat32.h"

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
    struct openboot_fat32 fs;
    assert(openboot_fat32_mount(&fs, file, file_read) == 0);

    struct openboot_fat32_file boot;
    assert(openboot_fat32_lookup(&fs, "/efi/boot/bootaa64.efi", &boot) == 0);
    assert(!boot.directory);
    static const char expected[] = "OpenBoot fake bootmgfw\n";
    char text[sizeof(expected)] = {0};
    assert(openboot_fat32_read(&fs, &boot, 0, text, sizeof(text) - 1) == sizeof(text) - 1);
    assert(!memcmp(text, expected, sizeof(expected)));

    struct openboot_fat32_file wim;
    assert(openboot_fat32_lookup(&fs, "SOURCES/BOOT.WIM", &wim) == 0);
    assert(wim.data_size == 10000);
    uint8_t buffer[997];
    uint64_t offset = 0;
    while (offset < wim.data_size) {
        size_t chunk = wim.data_size - offset > sizeof(buffer) ? sizeof(buffer) : wim.data_size - offset;
        assert(openboot_fat32_read(&fs, &wim, offset, buffer, chunk) == (int)chunk);
        for (size_t index = 0; index < chunk; index++)
            assert(buffer[index] == (uint8_t)((offset + index) * 37 + 11));
        offset += chunk;
    }
    assert(openboot_fat32_read(&fs, &wim, offset, buffer, 1) == 0);

    const unsigned indices[] = {0, 37, 99};
    for (size_t index = 0; index < 3; index++) {
        char path[64];
        snprintf(path, sizeof(path), "/LONGNAME%03u.TXT", indices[index]);
        struct openboot_fat32_file long_file;
        assert(openboot_fat32_lookup(&fs, path, &long_file) == 0);
        uint8_t contents[512];
        assert(openboot_fat32_read(&fs, &long_file, 0, contents, sizeof(contents)) ==
               sizeof(contents));
        for (size_t byte = 0; byte < sizeof(contents); byte++)
            assert(contents[byte] == indices[index]);
    }
    struct openboot_fat32_file very_long;
    assert(openboot_fat32_lookup(&fs, "/VERY LONG BOOT FILE NAME.TXT", &very_long) == 0);
    assert(openboot_fat32_lookup(&fs, "/SOURCES/NOTFOUND.WIM", &wim) ==
           OPENBOOT_FAT32_ERR_NOT_FOUND);

    fclose(file);
    puts("FAT32 LFN and cluster-chain tests OK");
    return 0;
}
