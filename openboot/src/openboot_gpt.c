/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/* CRC-validated read-only GPT parser: finds partitions by type or enumerates them all.
 * Stack use is bounded (<= ~1 KiB): the entry array is CRC-checked in 512-byte windows. */

#ifdef RAW_USB_HOST

#include "openboot_gpt.h"

#ifndef OPENBOOT_HOST_TEST
#pragma clang section text=".boot_exec.openboot_gpt"
#endif

#define GPT_MAX_ENTRY_BYTES 16384
#define GPT_WINDOW 512

static uint32_t gpt_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t gpt_le64(const uint8_t *p)
{
    return (uint64_t)gpt_le32(p) | ((uint64_t)gpt_le32(p + 4) << 32);
}

/* CRC-32 (IEEE 802.3, reflected), the one UEFI specifies for GPT. `state` starts at
 * 0xffffffff and the caller inverts the final value; bitwise so it needs no table. */
static uint32_t gpt_crc32_update(uint32_t state, const uint8_t *data, size_t length)
{
    for (size_t index = 0; index < length; index++) {
        state ^= data[index];
        for (unsigned bit = 0; bit < 8; bit++)
            state = (state >> 1) ^ (0xedb88320u & (0u - (state & 1u)));
    }
    return state;
}

int openboot_gpt_mount(struct openboot_gpt *gpt, void *context, openboot_gpt_read_fn read,
                       uint32_t bytes_per_sector, uint64_t last_lba)
{
    if (!gpt || !read || (bytes_per_sector != 512 && bytes_per_sector != 1024 &&
                          bytes_per_sector != 2048 && bytes_per_sector != 4096) ||
        last_lba < 3)
        return OPENBOOT_GPT_ERR_ARGUMENT;

    uint8_t window[GPT_WINDOW];
    if (read(context, 0, window, 512))
        return OPENBOOT_GPT_ERR_IO;
    if (window[510] != 0x55 || window[511] != 0xaa || window[446 + 4] != 0xee)
        return OPENBOOT_GPT_ERR_FORMAT;

    uint8_t header[GPT_WINDOW];
    if (read(context, bytes_per_sector, header, sizeof(header)))
        return OPENBOOT_GPT_ERR_IO;
    if (__builtin_memcmp(header, "EFI PART", 8))
        return OPENBOOT_GPT_ERR_FORMAT;
    uint32_t header_size = gpt_le32(header + 12);
    if (header_size < 92 || header_size > sizeof(header) || header_size > bytes_per_sector)
        return OPENBOOT_GPT_ERR_FORMAT;
    uint32_t expected_crc = gpt_le32(header + 16);
    header[16] = header[17] = header[18] = header[19] = 0;
    if (~gpt_crc32_update(0xffffffffu, header, header_size) != expected_crc)
        return OPENBOOT_GPT_ERR_FORMAT;

    if (gpt_le64(header + 24) != 1 || gpt_le64(header + 32) > last_lba)
        return OPENBOOT_GPT_ERR_FORMAT;
    /* UEFI GPT header: 56 DiskGUID[16], 72 PartitionEntryLBA, 80 NumberOfPartitionEntries,
     * 84 SizeOfPartitionEntry, 88 PartitionEntryArrayCRC32 */
    uint64_t entries_lba = gpt_le64(header + 72);
    uint32_t count = gpt_le32(header + 80);
    uint32_t entry_size = gpt_le32(header + 84);
    uint32_t entries_crc = gpt_le32(header + 88);
    if (!count || count > 128 || entry_size < 128 || entry_size > 1024 ||
        (entry_size & (entry_size - 1)) || count * entry_size > GPT_MAX_ENTRY_BYTES ||
        entries_lba >= last_lba)
        return OPENBOOT_GPT_ERR_UNSUPPORTED;
    if (entries_lba > UINT64_MAX / bytes_per_sector)
        return OPENBOOT_GPT_ERR_FORMAT;

    uint32_t entries_size = count * entry_size;
    uint64_t entry_sectors = ((uint64_t)entries_size + bytes_per_sector - 1) / bytes_per_sector;
    if (!entry_sectors || entries_lba > last_lba || entry_sectors - 1 > last_lba - entries_lba)
        return OPENBOOT_GPT_ERR_FORMAT;
    uint64_t base = entries_lba * bytes_per_sector;
    uint32_t state = 0xffffffffu;
    for (uint32_t done = 0; done < entries_size; done += GPT_WINDOW) {
        uint32_t chunk = entries_size - done < GPT_WINDOW ? entries_size - done : GPT_WINDOW;
        if (read(context, base + done, window, chunk))
            return OPENBOOT_GPT_ERR_IO;
        state = gpt_crc32_update(state, window, chunk);
    }
    if (~state != entries_crc)
        return OPENBOOT_GPT_ERR_FORMAT;

    gpt->context = context;
    gpt->read = read;
    gpt->bytes_per_sector = bytes_per_sector;
    gpt->last_lba = last_lba;
    gpt->entries_lba = entries_lba;
    gpt->entry_count = count;
    gpt->entry_size = entry_size;
    return 0;
}

int openboot_gpt_next(struct openboot_gpt *gpt, uint32_t *cursor,
                      struct openboot_gpt_partition *partition)
{
    if (!gpt || !gpt->read || !cursor || !partition)
        return OPENBOOT_GPT_ERR_ARGUMENT;
    uint8_t entry[128];
    while (*cursor < gpt->entry_count) {
        uint32_t index = (*cursor)++;
        uint64_t relative = (uint64_t)index * gpt->entry_size;
        uint64_t base = gpt->entries_lba * gpt->bytes_per_sector;
        if (base > UINT64_MAX - relative)
            return OPENBOOT_GPT_ERR_FORMAT;
        if (gpt->read(gpt->context, base + relative, entry, sizeof(entry)))
            return OPENBOOT_GPT_ERR_IO;
        int empty = 1;
        for (size_t byte = 0; byte < 16; byte++) {
            if (entry[byte]) {
                empty = 0;
                break;
            }
        }
        if (empty)
            continue;
        uint64_t first = gpt_le64(entry + 32);
        uint64_t last = gpt_le64(entry + 40);
        if (first > last || last > gpt->last_lba)
            return OPENBOOT_GPT_ERR_FORMAT; /* cursor already moved on: the caller may continue */
        for (size_t byte = 0; byte < 16; byte++) {
            partition->type_guid[byte] = entry[byte];
            partition->unique_guid[byte] = entry[16 + byte];
        }
        partition->first_lba = first;
        partition->last_lba = last;
        partition->attributes = gpt_le64(entry + 48);
        return 0;
    }
    return OPENBOOT_GPT_ERR_NOT_FOUND;
}

int openboot_gpt_find_type(struct openboot_gpt *gpt, const uint8_t type_guid[16],
                           struct openboot_gpt_partition *partition)
{
    if (!gpt || !gpt->read || !type_guid || !partition)
        return OPENBOOT_GPT_ERR_ARGUMENT;
    uint32_t cursor = 0;
    for (;;) {
        int result = openboot_gpt_next(gpt, &cursor, partition);
        if (result == 0 && !__builtin_memcmp(partition->type_guid, type_guid, 16))
            return 0;
        if (result == OPENBOOT_GPT_ERR_NOT_FOUND || result == OPENBOOT_GPT_ERR_IO ||
            result == OPENBOOT_GPT_ERR_ARGUMENT)
            return result;
        /* a non-matching or damaged entry: keep looking */
    }
}

#endif
