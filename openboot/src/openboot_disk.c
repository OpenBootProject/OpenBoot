/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/* Partition enumeration: GPT when the protective MBR says so, else the four MBR entries. */

#ifdef RAW_USB_HOST

#include "openboot_disk.h"

#ifndef OPENBOOT_HOST_TEST
#pragma clang section text=".boot_exec.openboot_disk"
#endif

static uint32_t disk_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

int openboot_disk_open(struct openboot_disk *disk, void *context, openboot_disk_read_fn read,
                       uint32_t block_size, uint64_t block_count)
{
    if (!disk || !read || block_count < 4 ||
        (block_size != 512 && block_size != 1024 && block_size != 2048 && block_size != 4096))
        return OPENBOOT_DISK_ERR_ARGUMENT;
    uint8_t sector[512];
    if (read(context, 0, sector, sizeof(sector)))
        return OPENBOOT_DISK_ERR_IO;
    if (sector[510] != 0x55 || sector[511] != 0xaa)
        return OPENBOOT_DISK_ERR_FORMAT;
    disk->context = context;
    disk->read = read;
    disk->block_size = block_size;
    disk->block_count = block_count;
    disk->slot = 0;
    disk->cursor = 0;
    disk->is_gpt = 0;
    for (unsigned index = 0; index < 64; index++)
        disk->mbr[index] = sector[446 + index];
    for (unsigned slot = 0; slot < 4; slot++) {
        if (disk->mbr[slot * 16 + 4] == 0xee)
            disk->is_gpt = 1;
    }
    if (disk->is_gpt) {
        /* A protective MBR promises a GPT; if it does not verify, trust nothing on the disk. */
        int result = openboot_gpt_mount(&disk->gpt, context, read, block_size, block_count - 1);
        if (result)
            return result == OPENBOOT_GPT_ERR_IO ? OPENBOOT_DISK_ERR_IO : OPENBOOT_DISK_ERR_FORMAT;
    }
    return 0;
}

int openboot_disk_next(struct openboot_disk *disk, struct openboot_disk_partition *partition)
{
    if (!disk || !disk->read || !partition)
        return OPENBOOT_DISK_ERR_ARGUMENT;
    if (disk->is_gpt) {
        for (;;) {
            struct openboot_gpt_partition entry;
            int result = openboot_gpt_next(&disk->gpt, &disk->cursor, &entry);
            if (result == OPENBOOT_GPT_ERR_NOT_FOUND)
                return OPENBOOT_DISK_ERR_NOT_FOUND;
            if (result == OPENBOOT_GPT_ERR_FORMAT)
                continue; /* damaged entry: skip it, the cursor has moved on */
            if (result)
                return OPENBOOT_DISK_ERR_IO;
            partition->index = disk->cursor;
            partition->first_lba = entry.first_lba;
            partition->block_count = entry.last_lba - entry.first_lba + 1;
            partition->mbr_type = 0;
            for (unsigned byte = 0; byte < 16; byte++)
                partition->unique_guid[byte] = entry.unique_guid[byte];
            return 0;
        }
    }
    while (disk->slot < 4) {
        const uint8_t *entry = disk->mbr + 16 * disk->slot++;
        uint8_t type = entry[4];
        uint64_t start = disk_le32(entry + 8);
        uint64_t count = disk_le32(entry + 12);
        if (!type || !count || !start || type == 0xee || type == 0x05 || type == 0x0f ||
            type == 0x85)
            continue;
        if (start >= disk->block_count || count > disk->block_count - start)
            continue; /* points outside the device */
        partition->index = disk->slot;
        partition->first_lba = start;
        partition->block_count = count;
        partition->mbr_type = type;
        for (unsigned byte = 0; byte < 16; byte++)
            partition->unique_guid[byte] = 0;
        return 0;
    }
    return OPENBOOT_DISK_ERR_NOT_FOUND;
}

#endif
