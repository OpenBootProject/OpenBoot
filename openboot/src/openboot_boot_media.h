/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef OPENBOOT_BOOT_MEDIA_H
#define OPENBOOT_BOOT_MEDIA_H

#include <stddef.h>
#include <stdint.h>

#include "openboot_uefi_storage.h"

/*
 * Finding the boot volume on a block device, whatever tool wrote it (Rufus, Windows media
 * creation tool, dd of an ISO, a hand-made stick): the device is probed as one raw UDF image
 * (ISO written as-is), then as one bare filesystem, then partition by partition in table
 * order (MBR or GPT). A partition is mounted by what its boot sector says it is (FAT32, exFAT,
 * NTFS), never by its partition type, because 0x07 / "basic data" is exFAT and NTFS alike.
 * The first volume that holds the requested boot file wins.
 */

#define OPENBOOT_MEDIA_ERR_IO (-1)
#define OPENBOOT_MEDIA_ERR_FORMAT (-2)
#define OPENBOOT_MEDIA_ERR_NOT_FOUND (-3)
#define OPENBOOT_MEDIA_ERR_UNSUPPORTED (-4)
#define OPENBOOT_MEDIA_ERR_ARGUMENT (-5)

/* Aligned-only device reads -> arbitrary byte reads. Whole aligned runs go straight to the
 * destination in transfers of up to max_transfer bytes; only ragged head/tail blocks use bounce. */
struct openboot_block_reader {
    void *context;
    openboot_storage_read_fn read; /* offset and size are multiples of block_size */
    uint32_t block_size;
    uint32_t max_transfer; /* multiple of block_size, at least block_size */
    uint8_t *bounce; /* at least block_size bytes */
};

/* A window onto the device: reads are relative to `offset` and bounded by `length`. The mounted
 * volume keeps a pointer to this object, so it must outlive the volume. */
struct openboot_media_reader {
    void *context;
    openboot_storage_read_fn read;
    uint64_t offset;
    uint64_t length;
};

struct openboot_media_boot {
    uint32_t partition; /* 0 = the whole device, otherwise 1-based position in the table */
    uint32_t fs_kind; /* OPENBOOT_UEFI_FS_* */
    uint32_t layout; /* 0 = whole device, 1 = MBR, 2 = GPT */
    uint64_t first_lba;
    uint8_t esp[16]; /* GPT partition unique GUID (table byte order) of the volume found; all zero when it has none (MBR, whole device, ISO) */
};

struct openboot_media_description {
    char volume[64];
    char fs[16];
    char layout[16];
    char payload[96];
    uint8_t esp[16]; /* openboot_media_boot.esp, passed on so the menu can name this medium */
};

int openboot_block_reader_read(void *context, uint64_t offset, void *buffer, size_t size)
    __attribute__((visibility("hidden")));
int openboot_media_reader_read(void *context, uint64_t offset, void *buffer, size_t size)
    __attribute__((visibility("hidden")));

/* What the boot sector at the start of this window says: OPENBOOT_UEFI_FS_FAT32 / _EXFAT /
 * _NTFS, 0 when it is none of them, negative on a read error. */
int openboot_media_detect_fs(void *context, openboot_storage_read_fn read)
    __attribute__((visibility("hidden")));

/*
 * Mount the first volume on the device that contains `boot_path` as a regular file.
 * `reader` becomes the volume's storage context and must stay valid. `disk_read` takes
 * arbitrary byte offsets (wrap aligned-only devices in an openboot_block_reader).
 * Returns 0 with `volume` mounted and `info` filled, NOT_FOUND if no volume has the file, or
 * the first mount error met if a recognised filesystem was unusable and nothing else worked.
 */
int openboot_media_find_boot(struct openboot_uefi_volume *volume,
                             struct openboot_media_reader *reader, void *disk_context,
                             openboot_storage_read_fn disk_read, uint32_t block_size,
                             uint64_t block_count, const char *boot_path,
                             struct openboot_media_boot *info)
    __attribute__((visibility("hidden")));
int openboot_media_describe(struct openboot_uefi_volume *volume,
                            const struct openboot_media_boot *info,
                            struct openboot_media_description *description)
    __attribute__((visibility("hidden")));

#endif
