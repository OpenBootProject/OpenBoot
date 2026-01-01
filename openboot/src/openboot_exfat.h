/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef OPENBOOT_EXFAT_H
#define OPENBOOT_EXFAT_H

#include <stddef.h>
#include <stdint.h>

#define OPENBOOT_EXFAT_ERR_IO (-1)
#define OPENBOOT_EXFAT_ERR_FORMAT (-2)
#define OPENBOOT_EXFAT_ERR_NOT_FOUND (-3)
#define OPENBOOT_EXFAT_ERR_UNSUPPORTED (-4)
#define OPENBOOT_EXFAT_ERR_ARGUMENT (-5)

typedef int (*openboot_exfat_read_fn)(void *context, uint64_t offset, void *buffer, size_t size);

struct openboot_exfat {
    void *context;
    openboot_exfat_read_fn read;
    uint32_t bytes_per_sector;
    uint32_t cluster_size;
    uint32_t cluster_count;
    uint32_t root_cluster;
    uint64_t fat_offset;
    uint64_t fat_bytes;
    uint64_t heap_offset;
    /* Read-ahead state: the last FAT sector and the last chain position, so that
     * sequential reads of a fragmented file stay linear instead of re-walking
     * the chain (every FAT step is a USB transfer). */
    uint64_t fat_cache_offset;
    uint8_t fat_cache_valid;
    uint8_t fat_cache[4096];
    uint8_t dir_buffer[4096]; /* directory scan window (kept off the small stack) */
    uint32_t chain_first;
    uint32_t chain_index;
    uint32_t chain_cluster;
};

struct openboot_exfat_file {
    uint32_t first_cluster;
    uint64_t data_size;
    uint64_t valid_size; /* bytes past this read as zero (exFAT ValidDataLength) */
    uint8_t directory;
    uint8_t no_fat_chain; /* clusters are contiguous from first_cluster */
};

int openboot_exfat_mount(struct openboot_exfat *fs, void *context, openboot_exfat_read_fn read)
    __attribute__((visibility("hidden")));
int openboot_exfat_lookup(struct openboot_exfat *fs, const char *path,
                          struct openboot_exfat_file *file)
    __attribute__((visibility("hidden")));
int openboot_exfat_read(struct openboot_exfat *fs, const struct openboot_exfat_file *file,
                        uint64_t offset, void *buffer, size_t size)
    __attribute__((visibility("hidden")));
int openboot_exfat_volume_label(struct openboot_exfat *fs, char *output, size_t capacity)
    __attribute__((visibility("hidden")));

#endif
