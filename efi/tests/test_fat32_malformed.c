// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "openboot_fat32.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct overlay {
    FILE *file;
    struct openboot_fat32 *fs;
    uint32_t cycle_cluster;
    int capacity;
};

static int overlay_read(void *context, uint64_t offset, void *buffer, size_t size)
{
    struct overlay *overlay = context;
    if (fseek(overlay->file, (long)offset, SEEK_SET))
        return -1;
    if (fread(buffer, 1, size, overlay->file) != size)
        return -1;
    if (overlay->capacity && offset == 0) {
        uint8_t *boot = buffer;
        boot[36] = 1;
        boot[37] = boot[38] = boot[39] = 0;
    }
    if (overlay->cycle_cluster && overlay->fs) {
        /* the FAT is read a sector at a time: poison the entry wherever a read covers it */
        uint64_t entry_offset = overlay->fs->fat_offset + (uint64_t)overlay->cycle_cluster * 4;
        if (entry_offset >= offset && entry_offset + 4 <= offset + size) {
            uint8_t *entry = (uint8_t *)buffer + (entry_offset - offset);
            entry[0] = overlay->cycle_cluster & 0xff;
            entry[1] = (overlay->cycle_cluster >> 8) & 0xff;
            entry[2] = (overlay->cycle_cluster >> 16) & 0xff;
            entry[3] = (overlay->cycle_cluster >> 24) & 0x0f;
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    struct overlay overlay = {.file = fopen(argv[1], "rb")};
    assert(overlay.file);
    struct openboot_fat32 fs;
    overlay.fs = &fs;
    overlay.capacity = !strcmp(argv[2], "capacity");
    assert(openboot_fat32_mount(&fs, &overlay, overlay_read) ==
           (overlay.capacity ? OPENBOOT_FAT32_ERR_FORMAT : 0));
    if (overlay.capacity) {
        puts("FAT capacity rejection OK");
        return 0;
    }

    if (!strcmp(argv[2], "lfn")) {
        struct openboot_fat32_file file;
        assert(openboot_fat32_lookup(&fs, "/VERY LONG BOOT FILE NAME.TXT", &file) ==
               OPENBOOT_FAT32_ERR_NOT_FOUND);
        puts("Malformed LFN rejection OK");
        return 0;
    }

    assert(!strcmp(argv[2], "cycle"));
    struct openboot_fat32_file file;
    assert(openboot_fat32_lookup(&fs, "/SOURCES/BOOT.WIM", &file) == 0);
    overlay.cycle_cluster = file.first_cluster; /* the chain now loops on its first cluster */
    uint8_t buffer[997];
    /* A loop inside the claimed size just repeats data: bounded, memory-safe, terminates. */
    uint64_t offset = 0;
    for (unsigned step = 0; step < 100 && offset < file.data_size; step++) {
        int got = openboot_fat32_read(&fs, &file, offset, buffer, sizeof(buffer));
        assert(got > 0);
        offset += (uint64_t)got;
    }
    assert(offset == file.data_size);
    /* A chain cannot hold more clusters than the volume has: a claimed size beyond that on a
     * looping chain is rejected instead of being walked for ~2^32 steps. */
    file.data_size = 4ull * fs.cluster_count * fs.cluster_size;
    int cycle_result = openboot_fat32_read(&fs, &file, 2ull * fs.cluster_count * fs.cluster_size,
                                           buffer, sizeof(buffer));
    fprintf(stderr, "cycle result=%d\n", cycle_result);
    assert(cycle_result == OPENBOOT_FAT32_ERR_FORMAT);
    puts("FAT cycle rejection OK");
    return 0;
}
