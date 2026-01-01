/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef OPENBOOT_UEFI_STORAGE_H
#define OPENBOOT_UEFI_STORAGE_H

#include "openboot_exfat.h"
#include "openboot_fat32.h"
#include "openboot_ntfs.h"
#include "openboot_udf.h"
#include "../../efi/include/efi.h"

#define OPENBOOT_UEFI_MAX_FILES 16
#define OPENBOOT_UEFI_PATH_MAX 512
#define OPENBOOT_UEFI_FS_UDF 1
#define OPENBOOT_UEFI_FS_FAT32 2
#define OPENBOOT_UEFI_FS_EXFAT 3
#define OPENBOOT_UEFI_FS_NTFS 4

typedef int (*openboot_storage_read_fn)(void *context, uint64_t offset, void *buffer,
                                        size_t size);

struct openboot_uefi_block_device {
    EFI_BLOCK_IO_PROTOCOL protocol;
    EFI_BLOCK_IO_MEDIA media;
    void *context;
    openboot_storage_read_fn read;
};

union openboot_uefi_file {
    struct openboot_udf_file udf;
    struct openboot_fat32_file fat32;
    struct openboot_exfat_file exfat;
    struct openboot_ntfs_file ntfs;
};

struct openboot_uefi_volume;

struct openboot_uefi_file_handle {
    EFI_FILE_PROTOCOL protocol;
    struct openboot_uefi_volume *volume;
    union openboot_uefi_file file;
    UINT64 position;
    char path[OPENBOOT_UEFI_PATH_MAX];
    int used;
};

struct openboot_uefi_volume {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL simple_fs;
    UINTN kind;
    union {
        struct openboot_udf udf;
        struct openboot_fat32 fat32;
        struct openboot_exfat exfat;
        struct openboot_ntfs ntfs;
    } fs;
    struct openboot_uefi_file_handle handles[OPENBOOT_UEFI_MAX_FILES];
};

#define openboot_uefi_udf_volume openboot_uefi_volume
#define openboot_uefi_fat32_volume openboot_uefi_volume

void openboot_uefi_block_device_init(struct openboot_uefi_block_device *device, void *context,
                                     openboot_storage_read_fn read, UINT32 block_size,
                                     EFI_LBA last_block, UINT8 removable)
    __attribute__((visibility("hidden")));
int openboot_uefi_udf_mount(struct openboot_uefi_udf_volume *volume, void *context,
                            openboot_storage_read_fn read) __attribute__((visibility("hidden")));
int openboot_uefi_fat32_mount(struct openboot_uefi_fat32_volume *volume, void *context,
                              openboot_storage_read_fn read) __attribute__((visibility("hidden")));

int openboot_uefi_exfat_mount(struct openboot_uefi_volume *volume, void *context,
                              openboot_storage_read_fn read) __attribute__((visibility("hidden")));
int openboot_uefi_ntfs_mount(struct openboot_uefi_volume *volume, void *context,
                             openboot_storage_read_fn read) __attribute__((visibility("hidden")));
/* Mount by filesystem kind (OPENBOOT_UEFI_FS_*). */
int openboot_uefi_mount(struct openboot_uefi_volume *volume, UINTN kind, void *context,
                        openboot_storage_read_fn read) __attribute__((visibility("hidden")));
/* Forget a (partially) mounted volume. */
void openboot_uefi_volume_reset(struct openboot_uefi_volume *volume)
    __attribute__((visibility("hidden")));
/* 0 if `path` names a regular file, NOT_FOUND if it does not exist or is a directory. */
int openboot_uefi_volume_find_file(struct openboot_uefi_volume *volume, const char *path)
    __attribute__((visibility("hidden")));
/* Size and kind of the file or directory `path` names: 0, or a negative error when it does not exist. */
int openboot_uefi_volume_stat(struct openboot_uefi_volume *volume, const char *path, uint64_t *size, int *directory)
    __attribute__((visibility("hidden")));
/* Read from a file by path: bytes read (>= 0) or a negative error. */
int openboot_uefi_volume_read_file(struct openboot_uefi_volume *volume, const char *path,
                                   uint64_t offset, void *buffer, size_t size)
    __attribute__((visibility("hidden")));

#endif
