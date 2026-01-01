/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef OPENBOOT_FAT32_H
#define OPENBOOT_FAT32_H

#include <stddef.h>
#include <stdint.h>

#define OPENBOOT_FAT32_ERR_IO (-1)
#define OPENBOOT_FAT32_ERR_FORMAT (-2)
#define OPENBOOT_FAT32_ERR_NOT_FOUND (-3)
#define OPENBOOT_FAT32_ERR_UNSUPPORTED (-4)
#define OPENBOOT_FAT32_ERR_ARGUMENT (-5)

typedef int (*openboot_fat32_read_fn)(void *context, uint64_t offset, void *buffer, size_t size);

struct openboot_fat32 {
    void *context;
    openboot_fat32_read_fn read;
    uint32_t bytes_per_sector;
    uint32_t sectors_per_cluster;
    uint32_t cluster_size;
    uint32_t cluster_count;
    uint32_t root_cluster;
    uint64_t fat_offset;
    uint64_t data_offset;
    /* Read-ahead state, so sequential reads stay linear: the last FAT sector fetched and the last
     * chain position reached (every FAT step used to be a device transfer, re-walked from the
     * head of the file on each read). */
    uint64_t fat_cache_offset;
    uint8_t fat_cache_valid;
    uint8_t fat_cache[4096];
    uint32_t chain_first;
    uint32_t chain_index;
    uint32_t chain_cluster;
};

struct openboot_fat32_file {
    uint32_t first_cluster;
    uint32_t data_size;
    uint8_t directory;
};

int openboot_fat32_mount(struct openboot_fat32 *fs, void *context, openboot_fat32_read_fn read)
    __attribute__((visibility("hidden")));
int openboot_fat32_lookup(struct openboot_fat32 *fs, const char *path,
                          struct openboot_fat32_file *file)
    __attribute__((visibility("hidden")));
int openboot_fat32_read(struct openboot_fat32 *fs, const struct openboot_fat32_file *file,
                        uint64_t offset, void *buffer, size_t size)
    __attribute__((visibility("hidden")));
int openboot_fat32_volume_label(struct openboot_fat32 *fs, char *output, size_t capacity)
    __attribute__((visibility("hidden")));

#endif
