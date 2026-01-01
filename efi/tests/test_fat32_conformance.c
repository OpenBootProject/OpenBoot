// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#define _POSIX_C_SOURCE 200809L
#include <sys/types.h>

#include "openboot_fat32.h"
#include "fs_conformance.h"

#include <stdio.h>
#include <string.h>

/* The shared filesystem-independent suite, plus the read-amplification check, for FAT32. */

static unsigned long device_reads;

static int file_read(void *context, uint64_t offset, void *buffer, size_t size)
{
    FILE *file = context;
    device_reads++;
    if (fseeko(file, (off_t)offset, SEEK_SET))
        return -1;
    return fread(buffer, 1, size, file) == size ? 0 : -1;
}

static int op_lookup(void *fs, const char *path, void *file)
{
    return openboot_fat32_lookup(fs, path, file);
}

static int op_read(void *fs, const void *file, uint64_t offset, void *buffer, size_t size)
{
    return openboot_fat32_read(fs, file, offset, buffer, size);
}

static uint64_t op_size(const void *file)
{
    return ((const struct openboot_fat32_file *)file)->data_size;
}

static int op_is_directory(const void *file)
{
    return ((const struct openboot_fat32_file *)file)->directory;
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    FILE *image = fopen(argv[1], "rb");
    CHECK(image);
    static struct openboot_fat32 fs;
    CHECK(openboot_fat32_mount(&fs, image, file_read) == 0);
    struct fs_ops ops = {&fs, op_lookup, op_read, op_size, op_is_directory};
    fs_conformance_run(&ops);

    /* Sequential 512-byte reads of a 600000-byte file (1172 clusters of 512 bytes): the number of
     * device reads must stay at about one per request (+ a few FAT sectors), not grow quadratically because the
     * FAT chain is re-walked from the head (each step is a USB transfer on the target). */
    struct openboot_fat32_file file;
    CHECK(openboot_fat32_lookup(&fs, "/LIN_A.BIN", &file) == 0 && file.data_size == 600000);
    uint8_t buffer[512];
    device_reads = 0;
    for (uint64_t offset = 0; offset < file.data_size; offset += sizeof(buffer)) {
        int expected = file.data_size - offset < 512 ? (int)(file.data_size - offset) : 512;
        CHECK(openboot_fat32_read(&fs, &file, offset, buffer, sizeof(buffer)) == expected);
        for (int i = 0; i < expected; i++)
            CHECK(buffer[i] == (uint8_t)((offset + (uint64_t)i) * 11 + 3));
    }
    printf("LIN_A.BIN: 1172 clusters, %lu device reads\n", device_reads);
    CHECK(device_reads <= 1172 + 64); /* one read per request + a handful of FAT sectors */

    fclose(image);
    puts("FAT32 conformance tests OK");
    return 0;
}
