/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef OPENBOOT_UDF_H
#define OPENBOOT_UDF_H

#include <stddef.h>
#include <stdint.h>

#define OPENBOOT_UDF_MAX_PARTITIONS 8
#define OPENBOOT_UDF_MAX_EXTENTS 64

#define OPENBOOT_UDF_ERR_IO (-1)
#define OPENBOOT_UDF_ERR_FORMAT (-2)
#define OPENBOOT_UDF_ERR_NOT_FOUND (-3)
#define OPENBOOT_UDF_ERR_UNSUPPORTED (-4)
#define OPENBOOT_UDF_ERR_ARGUMENT (-5)

typedef int (*openboot_udf_read_fn)(void *context, uint64_t offset, void *buffer, size_t size);

struct openboot_udf_extent {
    uint32_t length;
    uint32_t block;
    uint16_t partition;
    uint8_t type;
};

struct openboot_udf_file {
    uint64_t information_length;
    uint64_t embedded_offset;
    uint32_t extent_count;
    uint16_t partition;
    uint8_t file_type;
    uint8_t allocation_type;
    struct openboot_udf_extent extents[OPENBOOT_UDF_MAX_EXTENTS];
};

struct openboot_udf_partition {
    uint32_t start;
    uint32_t length;
    uint16_t number;
};

struct openboot_udf {
    void *context;
    openboot_udf_read_fn read;
    uint32_t block_size;
    uint32_t partition_count;
    struct openboot_udf_partition partitions[OPENBOOT_UDF_MAX_PARTITIONS];
    struct openboot_udf_file root;
};

int openboot_udf_mount(struct openboot_udf *fs, void *context, openboot_udf_read_fn read)
    __attribute__((visibility("hidden")));
int openboot_udf_lookup(struct openboot_udf *fs, const char *path, struct openboot_udf_file *file)
    __attribute__((visibility("hidden")));
int openboot_udf_read(struct openboot_udf *fs, const struct openboot_udf_file *file,
                      uint64_t offset, void *buffer, size_t size)
    __attribute__((visibility("hidden")));
int openboot_udf_volume_label(struct openboot_udf *fs, char *output, size_t capacity)
    __attribute__((visibility("hidden")));

#endif
