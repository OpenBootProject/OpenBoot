// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "openboot_udf.h"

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
    struct openboot_udf fs;
    int mount_result = openboot_udf_mount(&fs, file, file_read);
    fprintf(stderr, "UDF mount result=%d\n", mount_result);
    assert(mount_result == 0);

    struct openboot_udf_file directory;
    int directory_result = openboot_udf_lookup(&fs, "/EFI", &directory);
    fprintf(stderr, "UDF /EFI lookup result=%d type=%u extents=%u alloc=%u\n",
            directory_result, directory.file_type, directory.extent_count,
            directory.allocation_type);

    struct openboot_udf_file boot;
    int lookup_result = openboot_udf_lookup(&fs, "/efi/boot/bootaa64.efi", &boot);
    fprintf(stderr, "UDF bootmgfw lookup result=%d\n", lookup_result);
    assert(lookup_result == 0);
    assert(boot.file_type == 5 && boot.information_length > 4096);
    uint8_t pe[4096];
    assert(openboot_udf_read(&fs, &boot, 0, pe, sizeof(pe)) == sizeof(pe));
    assert(pe[0] == 'M' && pe[1] == 'Z');
    uint32_t pe_offset = pe[0x3c] | ((uint32_t)pe[0x3d] << 8) |
                         ((uint32_t)pe[0x3e] << 16) | ((uint32_t)pe[0x3f] << 24);
    assert(pe_offset + 24 < sizeof(pe));
    assert(!memcmp(pe + pe_offset, "PE\0\0", 4));
    assert(pe[pe_offset + 4] == 0x64 && pe[pe_offset + 5] == 0xaa);

    struct openboot_udf_file wim;
    assert(openboot_udf_lookup(&fs, "SOURCES/BOOT.WIM", &wim) == 0);
    assert(wim.information_length > 1024 * 1024);
    uint8_t signature[8];
    assert(openboot_udf_read(&fs, &wim, 0, signature, sizeof(signature)) == sizeof(signature));
    assert(!memcmp(signature, "MSWIM\0\0\0", 8));

    struct openboot_udf_file install;
    assert(openboot_udf_lookup(&fs, "/SOURCES/INSTALL.WIM", &install) == 0);
    assert(install.information_length > 0x100000000ULL);
    assert(openboot_udf_read(&fs, &install, 0, signature, sizeof(signature)) == sizeof(signature));
    assert(!memcmp(signature, "MSWIM\0\0\0", 8));
    assert(openboot_udf_read(&fs, &install, 0x100000000ULL, signature, sizeof(signature)) ==
           sizeof(signature));
    assert(openboot_udf_read(&fs, &install, install.information_length - sizeof(signature),
                             signature, sizeof(signature)) == sizeof(signature));

    printf("UDF Windows media OK: bootmgfw=%llu boot.wim=%llu install.wim=%llu bytes\n",
           (unsigned long long)boot.information_length,
           (unsigned long long)wim.information_length,
           (unsigned long long)install.information_length);
    fclose(file);
    return 0;
}
