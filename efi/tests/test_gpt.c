// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "openboot_gpt.h"
#include "openboot_fat32.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct partition_reader {
    FILE *file;
    uint64_t offset;
};

static int partition_read(void *context, uint64_t offset, void *buffer, size_t size)
{
    struct partition_reader *reader = context;
    if (fseek(reader->file, (long)(reader->offset + offset), SEEK_SET))
        return -1;
    return fread(buffer, 1, size, reader->file) == size ? 0 : -1;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    FILE *file = fopen(argv[1], "rb");
    assert(file);
    struct partition_reader disk = {.file = file, .offset = 0};
    struct openboot_gpt gpt;
    assert(openboot_gpt_mount(&gpt, &disk, partition_read, 512, 81919) == 0);
    struct openboot_gpt truncated;
    assert(openboot_gpt_mount(&truncated, &disk, partition_read, 512, 3) ==
           OPENBOOT_GPT_ERR_FORMAT);
    static const uint8_t esp_guid[16] = {0x28, 0xae, 0x12, 0xc1, 0x1f, 0xf2, 0xd2, 0x11,
                                         0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b};
    struct openboot_gpt_partition partition;
    assert(openboot_gpt_find_type(&gpt, esp_guid, &partition) == 0);
    assert(partition.first_lba == 2048);

    struct partition_reader reader = {.file = file, .offset = partition.first_lba * 512};
    struct openboot_fat32 fs;
    assert(openboot_fat32_mount(&fs, &reader, partition_read) == 0);
    struct openboot_fat32_file boot;
    assert(openboot_fat32_lookup(&fs, "/EFI/BOOT/BOOTAA64.EFI", &boot) == 0);
    static const char expected[] = "OpenBoot fake bootmgfw\n";
    char text[sizeof(expected)] = {0};
    assert(openboot_fat32_read(&fs, &boot, 0, text, sizeof(text) - 1) == sizeof(text) - 1);
    assert(!memcmp(text, expected, sizeof(expected)));

    puts("GPT ESP to FAT32 boot path OK");
    fclose(file);
    return 0;
}
