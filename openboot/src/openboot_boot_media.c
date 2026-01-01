/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/* Find the boot volume on a block device regardless of how it was written. See the header. */

#ifdef RAW_USB_HOST

#include "openboot_boot_media.h"
#include "openboot_disk.h"

#ifndef OPENBOOT_HOST_TEST
#pragma clang section text=".boot_exec.openboot_boot_media"
/* Functions the filesystem drivers call through a pointer need a BTI landing pad; the
 * tail-call ban keeps the compiler from turning their final indirect call into a bare `br`. */
#define OPENBOOT_BTI __attribute__((target("branch-protection=bti"), noinline, disable_tail_calls))
#else
#define OPENBOOT_BTI
#endif

static int media_valid_block_size(uint32_t block_size)
{
    return block_size == 512 || block_size == 1024 || block_size == 2048 || block_size == 4096;
}

OPENBOOT_BTI int openboot_block_reader_read(void *context, uint64_t offset, void *buffer, size_t size)
{
    struct openboot_block_reader *reader = context;
    if (!reader || !reader->read || !reader->bounce || (!buffer && size) ||
        !media_valid_block_size(reader->block_size) || reader->max_transfer < reader->block_size ||
        reader->max_transfer % reader->block_size)
        return OPENBOOT_MEDIA_ERR_ARGUMENT;
    uint64_t block = reader->block_size;
    uint8_t *output = buffer;
    while (size) {
        uint64_t within = offset & (block - 1);
        if (!within && size >= block) {
            /* whole blocks straight into the destination, as many per transfer as allowed */
            size_t run = size - (size_t)(size & (block - 1));
            if (run > reader->max_transfer)
                run = reader->max_transfer;
            if (reader->read(reader->context, offset, output, run))
                return OPENBOOT_MEDIA_ERR_IO;
            offset += run;
            output += run;
            size -= run;
        } else {
            if (reader->read(reader->context, offset - within, reader->bounce, reader->block_size))
                return OPENBOOT_MEDIA_ERR_IO;
            size_t chunk = (size_t)(block - within);
            if (chunk > size)
                chunk = size;
            for (size_t index = 0; index < chunk; index++)
                output[index] = reader->bounce[within + index];
            offset += chunk;
            output += chunk;
            size -= chunk;
        }
    }
    return 0;
}

OPENBOOT_BTI int openboot_media_reader_read(void *context, uint64_t offset, void *buffer, size_t size)
{
    struct openboot_media_reader *window = context;
    if (!window || !window->read || (!buffer && size))
        return OPENBOOT_MEDIA_ERR_ARGUMENT;
    if (offset > window->length || size > window->length - offset ||
        offset > UINT64_MAX - window->offset)
        return OPENBOOT_MEDIA_ERR_IO; /* a filesystem must not read outside its partition */
    return window->read(window->context, window->offset + offset, buffer, size);
}

static uint16_t media_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t media_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static int media_name_is(const uint8_t *boot, const char *name)
{
    for (unsigned index = 0; index < 8; index++) {
        if (boot[3 + index] != (uint8_t)name[index])
            return 0;
    }
    return 1;
}

int openboot_media_detect_fs(void *context, openboot_storage_read_fn read)
{
    uint8_t boot[512];
    if (!read)
        return OPENBOOT_MEDIA_ERR_ARGUMENT;
    if (read(context, 0, boot, sizeof(boot)))
        return OPENBOOT_MEDIA_ERR_IO;
    if (boot[510] != 0x55 || boot[511] != 0xaa)
        return 0;
    if (media_name_is(boot, "EXFAT   "))
        return OPENBOOT_UEFI_FS_EXFAT;
    if (media_name_is(boot, "NTFS    "))
        return OPENBOOT_UEFI_FS_NTFS;
    /* FAT32 has no magic name that is reliable; recognise its BPB shape (FAT12/16 have a root
     * directory area or a 16-bit FAT size and are deliberately not claimed). */
    uint16_t bytes_per_sector = media_le16(boot + 11);
    uint8_t sectors_per_cluster = boot[13];
    if ((bytes_per_sector == 512 || bytes_per_sector == 1024 || bytes_per_sector == 2048 ||
         bytes_per_sector == 4096) &&
        sectors_per_cluster && !(sectors_per_cluster & (sectors_per_cluster - 1)) &&
        media_le16(boot + 14) && boot[16] && !media_le16(boot + 17) && !media_le16(boot + 22) &&
        media_le32(boot + 36))
        return OPENBOOT_UEFI_FS_FAT32;
    return 0;
}

/* 0: mounted and the boot file is there; NOT_FOUND: mounted, file absent; other: failure. */
static int media_try(struct openboot_uefi_volume *volume, struct openboot_media_reader *reader,
                     UINTN kind, const char *boot_path)
{
    int result = openboot_uefi_mount(volume, kind, reader, openboot_media_reader_read);
    if (result)
        return result;
    return openboot_uefi_volume_find_file(volume, boot_path);
}

int openboot_media_find_boot(struct openboot_uefi_volume *volume,
                             struct openboot_media_reader *reader, void *disk_context,
                             openboot_storage_read_fn disk_read, uint32_t block_size,
                             uint64_t block_count, const char *boot_path,
                             struct openboot_media_boot *info)
{
    if (!volume || !reader || !disk_read || !boot_path || !info || !block_count ||
        !media_valid_block_size(block_size) || block_count > UINT64_MAX / block_size)
        return OPENBOOT_MEDIA_ERR_ARGUMENT;
    uint64_t device_bytes = block_count * block_size;
    int remembered = 0;
    info->partition = 0;
    info->fs_kind = 0;
    info->layout = 0;
    info->first_lba = 0;
    for (unsigned byte = 0; byte < 16; byte++)
        info->esp[byte] = 0;

    /* 1. an ISO (or other UDF image) written to the device as-is */
    reader->context = disk_context;
    reader->read = disk_read;
    reader->offset = 0;
    reader->length = device_bytes;
    if (media_try(volume, reader, OPENBOOT_UEFI_FS_UDF, boot_path) == 0) {
        info->fs_kind = OPENBOOT_UEFI_FS_UDF;
        return 0;
    }

    /* 2. a filesystem with no partition table around it */
    int kind = openboot_media_detect_fs(reader, openboot_media_reader_read);
    if (kind > 0) {
        int result = media_try(volume, reader, (UINTN)kind, boot_path);
        if (result == 0) {
            info->fs_kind = (uint32_t)kind;
            return 0;
        }
        if (result != OPENBOOT_MEDIA_ERR_NOT_FOUND && !remembered)
            remembered = result;
    }

    /* 3. partitions, in table order */
    struct openboot_disk disk;
    if (openboot_disk_open(&disk, disk_context, disk_read, block_size, block_count) == 0) {
        struct openboot_disk_partition partition;
        while (openboot_disk_next(&disk, &partition) == 0) {
            reader->offset = partition.first_lba * block_size;
            reader->length = partition.block_count * block_size;
            kind = openboot_media_detect_fs(reader, openboot_media_reader_read);
            if (kind <= 0)
                continue; /* not a filesystem we can read (FAT12/16, ext4, swap, ...) */
            int result = media_try(volume, reader, (UINTN)kind, boot_path);
            if (result == 0) {
                info->partition = partition.index;
                info->fs_kind = (uint32_t)kind;
                info->layout = disk.is_gpt ? 2 : 1;
                info->first_lba = partition.first_lba;
                for (unsigned byte = 0; byte < 16; byte++)
                    info->esp[byte] = partition.unique_guid[byte];
                return 0;
            }
            if (result != OPENBOOT_MEDIA_ERR_NOT_FOUND && !remembered)
                remembered = result; /* recognised but unusable: keep looking, report if nothing else */
        }
    }
    openboot_uefi_volume_reset(volume);
    return remembered ? remembered : OPENBOOT_MEDIA_ERR_NOT_FOUND;
}

static void media_text(char *output, size_t capacity, const char *input)
{
    size_t index = 0;
    while (index + 1 < capacity && input[index]) {
        output[index] = input[index];
        index++;
    }
    output[index] = 0;
}

int openboot_media_describe(struct openboot_uefi_volume *volume,
                            const struct openboot_media_boot *info,
                            struct openboot_media_description *description)
{
    if (!volume || !info || !description)
        return OPENBOOT_MEDIA_ERR_ARGUMENT;
    description->volume[0] = 0;
    for (unsigned byte = 0; byte < 16; byte++)
        description->esp[byte] = info->esp[byte];
    int result = 0;
    switch (info->fs_kind) {
        case OPENBOOT_UEFI_FS_UDF:
            media_text(description->fs, sizeof(description->fs), "UDF");
            result = openboot_udf_volume_label(&volume->fs.udf, description->volume,
                                               sizeof(description->volume));
            break;
        case OPENBOOT_UEFI_FS_FAT32:
            media_text(description->fs, sizeof(description->fs), "FAT32");
            result = openboot_fat32_volume_label(&volume->fs.fat32, description->volume,
                                                 sizeof(description->volume));
            break;
        case OPENBOOT_UEFI_FS_EXFAT:
            media_text(description->fs, sizeof(description->fs), "exFAT");
            result = openboot_exfat_volume_label(&volume->fs.exfat, description->volume,
                                                 sizeof(description->volume));
            break;
        case OPENBOOT_UEFI_FS_NTFS:
            media_text(description->fs, sizeof(description->fs), "NTFS");
            result = openboot_ntfs_volume_label(&volume->fs.ntfs, description->volume,
                                                sizeof(description->volume));
            break;
        default:
            return OPENBOOT_MEDIA_ERR_FORMAT;
    }
    if (result || !description->volume[0])
        media_text(description->volume, sizeof(description->volume), "Unnamed volume");
    if (info->fs_kind == OPENBOOT_UEFI_FS_UDF)
        media_text(description->layout, sizeof(description->layout), "raw ISO");
    else if (!info->partition)
        media_text(description->layout, sizeof(description->layout), "whole device");
    else
        media_text(description->layout, sizeof(description->layout), info->layout == 2 ? "GPT" : "MBR");

    uint8_t header[256];
    int got = openboot_uefi_volume_read_file(volume, "/EFI/BOOT/BOOTAA64.EFI", 0, header,
                                             sizeof(header));
    uint32_t pe = got == sizeof(header) ? media_le32(header + 0x3c) : 0;
    if (got == sizeof(header) && header[0] == 'M' && header[1] == 'Z' && pe + 6 <= sizeof(header) &&
        header[pe] == 'P' && header[pe + 1] == 'E' && !header[pe + 2] && !header[pe + 3] &&
        media_le16(header + pe + 4) == 0xaa64) {
        if (!openboot_uefi_volume_find_file(volume, "/SOURCES/BOOT.WIM") &&
            !openboot_uefi_volume_find_file(volume, "/SOURCES/INSTALL.WIM"))
            media_text(description->payload, sizeof(description->payload),
                       "Windows install · AArch64 BOOTAA64.EFI");
        else
            media_text(description->payload, sizeof(description->payload),
                       "AArch64 BOOTAA64.EFI");
    } else {
        media_text(description->payload, sizeof(description->payload),
                   "Missing/invalid AArch64 BOOTAA64.EFI");
    }
    return 0;
}

#endif
