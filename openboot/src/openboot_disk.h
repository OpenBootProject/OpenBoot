/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef OPENBOOT_DISK_H
#define OPENBOOT_DISK_H

#include <stddef.h>
#include <stdint.h>

#include "openboot_gpt.h"

#define OPENBOOT_DISK_ERR_IO (-1)
#define OPENBOOT_DISK_ERR_FORMAT (-2)
#define OPENBOOT_DISK_ERR_NOT_FOUND (-3)
#define OPENBOOT_DISK_ERR_ARGUMENT (-5)

typedef int (*openboot_disk_read_fn)(void *context, uint64_t offset, void *buffer, size_t size);

/* Partition enumeration over MBR (four primary entries) or GPT (CRC-validated), in table order.
 * Extended/logical MBR partitions are not followed. */
struct openboot_disk {
    void *context;
    openboot_disk_read_fn read;
    uint32_t block_size;
    uint64_t block_count;
    uint8_t is_gpt;
    uint8_t slot; /* next MBR entry */
    uint32_t cursor; /* next GPT entry */
    uint8_t mbr[64]; /* the four MBR entries */
    struct openboot_gpt gpt;
};

struct openboot_disk_partition {
    uint32_t index; /* 1-based position in the partition table (skipped entries still count) */
    uint64_t first_lba;
    uint64_t block_count;
    uint8_t mbr_type; /* 0 for GPT entries */
    uint8_t unique_guid[16]; /* GPT: the partition's unique GUID in table byte order; all zero for MBR */
};

int openboot_disk_open(struct openboot_disk *disk, void *context, openboot_disk_read_fn read,
                       uint32_t block_size, uint64_t block_count)
    __attribute__((visibility("hidden")));
/* 0 with *partition filled, NOT_FOUND after the last one. Unusable entries are skipped. */
int openboot_disk_next(struct openboot_disk *disk, struct openboot_disk_partition *partition)
    __attribute__((visibility("hidden")));

#endif
