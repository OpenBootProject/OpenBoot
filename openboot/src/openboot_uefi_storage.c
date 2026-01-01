/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/* Read-only UEFI BlockIo and SimpleFileSystem bindings over the bounded UDF
 * reader. Unsupported operations are null; implemented protocols use the exact
 * UEFI ABI and static handle storage. */

#ifdef RAW_USB_HOST

#include "openboot_uefi_storage.h"

#ifndef OPENBOOT_HOST_TEST
#pragma clang section text=".boot_exec.openboot_uefi_storage"
#define OPENBOOT_BTI __attribute__((target("branch-protection=bti"), noinline))
#else
#define OPENBOOT_BTI
#endif

static EFI_STATUS openboot_storage_status(int result)
{
    if (result == OPENBOOT_UDF_ERR_NOT_FOUND)
        return EFI_NOT_FOUND;
    if (result == OPENBOOT_UDF_ERR_IO)
        return EFI_DEVICE_ERROR;
    if (result == OPENBOOT_UDF_ERR_UNSUPPORTED)
        return EFI_UNSUPPORTED;
    if (result == OPENBOOT_UDF_ERR_FORMAT)
        return EFI_VOLUME_CORRUPTED;
    return EFI_INVALID_PARAMETER;
}

static int openboot_storage_guid_equal(const EFI_GUID *a, const EFI_GUID *b)
{
    const UINT8 *left = (const UINT8 *)a;
    const UINT8 *right = (const UINT8 *)b;
    for (UINTN index = 0; index < sizeof(EFI_GUID); index++) {
        if (left[index] != right[index])
            return 0;
    }
    return 1;
}

static int openboot_volume_lookup(struct openboot_uefi_volume *volume, const char *path,
                                  union openboot_uefi_file *file)
{
    if (volume->kind == OPENBOOT_UEFI_FS_UDF)
        return openboot_udf_lookup(&volume->fs.udf, path, &file->udf);
    if (volume->kind == OPENBOOT_UEFI_FS_FAT32)
        return openboot_fat32_lookup(&volume->fs.fat32, path, &file->fat32);
    if (volume->kind == OPENBOOT_UEFI_FS_EXFAT)
        return openboot_exfat_lookup(&volume->fs.exfat, path, &file->exfat);
    if (volume->kind == OPENBOOT_UEFI_FS_NTFS)
        return openboot_ntfs_lookup(&volume->fs.ntfs, path, &file->ntfs);
    return OPENBOOT_UDF_ERR_FORMAT;
}

static int openboot_file_read_at(struct openboot_uefi_volume *volume,
                                 const union openboot_uefi_file *file, uint64_t position,
                                 void *buffer, size_t size)
{
    if (volume->kind == OPENBOOT_UEFI_FS_UDF)
        return openboot_udf_read(&volume->fs.udf, &file->udf, position, buffer, size);
    if (volume->kind == OPENBOOT_UEFI_FS_FAT32)
        return openboot_fat32_read(&volume->fs.fat32, &file->fat32, position, buffer, size);
    if (volume->kind == OPENBOOT_UEFI_FS_EXFAT)
        return openboot_exfat_read(&volume->fs.exfat, &file->exfat, position, buffer, size);
    if (volume->kind == OPENBOOT_UEFI_FS_NTFS)
        return openboot_ntfs_read(&volume->fs.ntfs, &file->ntfs, position, buffer, size);
    return OPENBOOT_UDF_ERR_FORMAT;
}

static int openboot_file_directory(UINTN kind, const union openboot_uefi_file *file)
{
    if (kind == OPENBOOT_UEFI_FS_UDF)
        return file->udf.file_type == 4;
    if (kind == OPENBOOT_UEFI_FS_FAT32)
        return file->fat32.directory;
    if (kind == OPENBOOT_UEFI_FS_EXFAT)
        return file->exfat.directory;
    if (kind == OPENBOOT_UEFI_FS_NTFS)
        return file->ntfs.directory;
    return 0;
}

static int openboot_volume_read(struct openboot_uefi_file_handle *handle, void *buffer,
                                size_t size)
{
    return openboot_file_read_at(handle->volume, &handle->file, handle->position, buffer, size);
}

static UINT64 openboot_volume_file_size(struct openboot_uefi_file_handle *handle)
{
    if (handle->volume->kind == OPENBOOT_UEFI_FS_UDF)
        return handle->file.udf.information_length;
    if (handle->volume->kind == OPENBOOT_UEFI_FS_FAT32)
        return handle->file.fat32.data_size;
    if (handle->volume->kind == OPENBOOT_UEFI_FS_EXFAT)
        return handle->file.exfat.data_size;
    if (handle->volume->kind == OPENBOOT_UEFI_FS_NTFS)
        return handle->file.ntfs.data_size;
    return 0;
}

static int openboot_volume_is_directory(struct openboot_uefi_file_handle *handle)
{
    return openboot_file_directory(handle->volume->kind, &handle->file);
}

OPENBOOT_BTI static EFI_STATUS EFIAPI openboot_block_read_blocks(
    EFI_BLOCK_IO_PROTOCOL *This, UINT32 MediaId, EFI_LBA Lba, UINTN BufferSize, void *Buffer)
{
    struct openboot_uefi_block_device *device = (void *)This;
    if (!This)
        return EFI_INVALID_PARAMETER;
    if (MediaId != device->media.MediaId)
        return EFI_MEDIA_CHANGED;
    if (!device->media.MediaPresent)
        return EFI_NO_MEDIA;
    if (!Buffer && BufferSize)
        return EFI_INVALID_PARAMETER;
    if (!BufferSize)
        return EFI_SUCCESS;
    if (!device->media.BlockSize || BufferSize % device->media.BlockSize)
        return EFI_BAD_BUFFER_SIZE;
    EFI_LBA blocks = BufferSize / device->media.BlockSize;
    if (Lba > device->media.LastBlock || blocks - 1 > device->media.LastBlock - Lba)
        return EFI_INVALID_PARAMETER;
    if (Lba > UINT64_MAX / device->media.BlockSize)
        return EFI_INVALID_PARAMETER;
    uint64_t start = Lba * device->media.BlockSize;
    if (start > UINT64_MAX - BufferSize)
        return EFI_INVALID_PARAMETER;
    if (device->read(device->context, start, Buffer, BufferSize))
        return EFI_DEVICE_ERROR;
    return EFI_SUCCESS;
}

void openboot_uefi_block_device_init(struct openboot_uefi_block_device *device, void *context,
                                     openboot_storage_read_fn read, UINT32 block_size,
                                     EFI_LBA last_block, UINT8 removable)
{
    device->context = context;
    device->read = read;
    device->protocol.Revision = 1;
    device->protocol.Media = &device->media;
    device->protocol.Reset = 0;
    device->protocol.ReadBlocks = openboot_block_read_blocks;
    device->protocol.WriteBlocks = 0;
    device->protocol.FlushBlocks = 0;
    device->media.MediaId = 0;
    device->media.RemovableMedia = removable;
    device->media.MediaPresent = 1;
    device->media.LogicalPartition = 0;
    device->media.ReadOnly = 1;
    device->media.WriteCaching = 0;
    device->media.BlockSize = block_size;
    device->media.IoAlign = 1;
    device->media.LastBlock = last_block;
}

static struct openboot_uefi_file_handle *openboot_storage_handle(
    struct openboot_uefi_volume *volume)
{
    for (UINTN index = 0; index < OPENBOOT_UEFI_MAX_FILES; index++) {
        if (!volume->handles[index].used)
            return &volume->handles[index];
    }
    return 0;
}

static void openboot_storage_file_init(struct openboot_uefi_file_handle *handle,
                                       struct openboot_uefi_volume *volume);

OPENBOOT_BTI static EFI_STATUS EFIAPI openboot_file_get_info(EFI_FILE_PROTOCOL *This,
                                                              EFI_GUID *InformationType,
                                                              UINTN *BufferSize, void *Buffer)
{
    struct openboot_uefi_file_handle *handle = (void *)This;
    if (!This || !handle->used || !InformationType || !BufferSize)
        return EFI_INVALID_PARAMETER;
    EFI_GUID expected = EFI_FILE_INFO_ID;
    if (!openboot_storage_guid_equal(InformationType, &expected))
        return EFI_UNSUPPORTED;

    const UINTN required = sizeof(EFI_FILE_INFO) + 2;
    if (*BufferSize < required) {
        *BufferSize = required;
        return EFI_BUFFER_TOO_SMALL;
    }
    if (!Buffer)
        return EFI_INVALID_PARAMETER;
    UINT8 *bytes = Buffer;
    for (UINTN index = 0; index < required; index++)
        bytes[index] = 0;
    EFI_FILE_INFO *info = Buffer;
    info->Size = required;
    info->FileSize = openboot_volume_file_size(handle);
    /* Minimal implementation: PhysicalSize mirrors logical size rather than
     * claiming exact FAT-cluster/UDF-sparse allocation accounting. */
    info->PhysicalSize = info->FileSize;
    info->Attribute = EFI_FILE_ATTRIBUTE_READ_ONLY;
    if (openboot_volume_is_directory(handle))
        info->Attribute |= EFI_FILE_ATTRIBUTE_DIRECTORY;
    *BufferSize = required;
    return EFI_SUCCESS;
}

static void openboot_storage_file_init(struct openboot_uefi_file_handle *handle,
                                       struct openboot_uefi_volume *volume);

OPENBOOT_BTI static EFI_STATUS EFIAPI openboot_file_close(EFI_FILE_PROTOCOL *This)
{
    struct openboot_uefi_file_handle *handle = (void *)This;
    if (!This || !handle->used)
        return EFI_INVALID_PARAMETER;
    handle->used = 0;
    return EFI_SUCCESS;
}

OPENBOOT_BTI static EFI_STATUS EFIAPI openboot_file_read(EFI_FILE_PROTOCOL *This,
                                                          UINTN *BufferSize, void *Buffer)
{
    struct openboot_uefi_file_handle *handle = (void *)This;
    if (!This || !handle->used || !BufferSize || (!Buffer && *BufferSize))
        return EFI_INVALID_PARAMETER;
    if (openboot_volume_is_directory(handle))
        return EFI_UNSUPPORTED;
    int result = openboot_volume_read(handle, Buffer, *BufferSize);
    if (result < 0)
        return openboot_storage_status(result);
    handle->position += (UINTN)result;
    *BufferSize = (UINTN)result;
    return EFI_SUCCESS;
}

OPENBOOT_BTI static EFI_STATUS EFIAPI openboot_file_get_position(EFI_FILE_PROTOCOL *This,
                                                                  UINT64 *Position)
{
    struct openboot_uefi_file_handle *handle = (void *)This;
    if (!This || !handle->used || !Position)
        return EFI_INVALID_PARAMETER;
    *Position = handle->position;
    return EFI_SUCCESS;
}

OPENBOOT_BTI static EFI_STATUS EFIAPI openboot_file_set_position(EFI_FILE_PROTOCOL *This,
                                                                  UINT64 Position)
{
    struct openboot_uefi_file_handle *handle = (void *)This;
    if (!This || !handle->used || Position > openboot_volume_file_size(handle))
        return EFI_INVALID_PARAMETER;
    handle->position = Position;
    return EFI_SUCCESS;
}

static EFI_STATUS openboot_storage_path(struct openboot_uefi_file_handle *handle, CHAR16 *name,
                                        char *output)
{
    if (!name)
        return EFI_INVALID_PARAMETER;
    UINTN position = 0;
    UINTN base = 0;
    while (handle->path[base])
        base++;
    if (name[0] == '/' || name[0] == '\\') {
        output[position++] = '/';
        while (*name == '/' || *name == '\\')
            name++;
    } else {
        for (UINTN index = 0; index < base; index++) {
            if (position + 1 >= OPENBOOT_UEFI_PATH_MAX)
                return EFI_INVALID_PARAMETER;
            output[position++] = handle->path[index];
        }
        if (position && output[position - 1] != '/')
            output[position++] = '/';
    }
    while (*name) {
        if (*name > 127 || position + 1 >= OPENBOOT_UEFI_PATH_MAX)
            return EFI_INVALID_PARAMETER;
        CHAR16 c = *name++;
        output[position++] = c == '\\' ? '/' : (char)c;
    }
    output[position] = 0;

    char normalized[OPENBOOT_UEFI_PATH_MAX];
    UINTN normalized_length = 1;
    normalized[0] = '/';
    const char *cursor = output;
    while (*cursor) {
        while (*cursor == '/')
            cursor++;
        if (!*cursor)
            break;
        const char *component = cursor;
        while (*cursor && *cursor != '/')
            cursor++;
        UINTN length = (UINTN)(cursor - component);
        if (length == 1 && component[0] == '.')
            continue;
        if (length == 2 && component[0] == '.' && component[1] == '.') {
            if (normalized_length == 1)
                return EFI_INVALID_PARAMETER;
            while (normalized_length > 1 && normalized[normalized_length - 1] == '/')
                normalized_length--;
            while (normalized_length > 1 && normalized[normalized_length - 1] != '/')
                normalized_length--;
            continue;
        }
        if (normalized_length > 1 && normalized[normalized_length - 1] != '/')
            normalized[normalized_length++] = '/';
        if (normalized_length + length + 1 >= OPENBOOT_UEFI_PATH_MAX)
            return EFI_INVALID_PARAMETER;
        for (UINTN index = 0; index < length; index++)
            normalized[normalized_length++] = component[index];
    }
    normalized[normalized_length] = 0;
    for (UINTN index = 0; index <= normalized_length; index++)
        output[index] = normalized[index];
    return EFI_SUCCESS;
}

OPENBOOT_BTI static EFI_STATUS EFIAPI openboot_file_open(EFI_FILE_PROTOCOL *This,
                                                          EFI_FILE_PROTOCOL **NewHandle,
                                                          CHAR16 *FileName, UINT64 OpenMode,
                                                          UINT64 Attributes)
{
    struct openboot_uefi_file_handle *base = (void *)This;
    (void)Attributes;
    if (!This || !base->used || !NewHandle || !openboot_volume_is_directory(base))
        return EFI_INVALID_PARAMETER;
    *NewHandle = 0;
    if (OpenMode & (EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE))
        return EFI_WRITE_PROTECTED;
    if (OpenMode != EFI_FILE_MODE_READ)
        return EFI_INVALID_PARAMETER;

    struct openboot_uefi_file_handle *handle = openboot_storage_handle(base->volume);
    if (!handle)
        return EFI_OUT_OF_RESOURCES;
    char path[OPENBOOT_UEFI_PATH_MAX];
    EFI_STATUS status = openboot_storage_path(base, FileName, path);
    if (status != EFI_SUCCESS)
        return status;
    union openboot_uefi_file file;
    int result = openboot_volume_lookup(base->volume, path, &file);
    if (result)
        return openboot_storage_status(result);

    openboot_storage_file_init(handle, base->volume);
    handle->file = file;
    handle->position = 0;
    UINTN index = 0;
    while (path[index] && index + 1 < OPENBOOT_UEFI_PATH_MAX) {
        handle->path[index] = path[index];
        index++;
    }
    handle->path[index] = 0;
    *NewHandle = &handle->protocol;
    return EFI_SUCCESS;
}

static void openboot_storage_file_init(struct openboot_uefi_file_handle *handle,
                                       struct openboot_uefi_volume *volume)
{
    handle->volume = volume;
    handle->position = 0;
    handle->used = 1;
    handle->protocol.Revision = 1;
    handle->protocol.Open = openboot_file_open;
    handle->protocol.Close = openboot_file_close;
    handle->protocol.Delete = 0;
    handle->protocol.Read = openboot_file_read;
    handle->protocol.Write = 0;
    handle->protocol.GetPosition = openboot_file_get_position;
    handle->protocol.SetPosition = openboot_file_set_position;
    handle->protocol.GetInfo = openboot_file_get_info;
    handle->protocol.SetInfo = 0;
    handle->protocol.Flush = 0;
    handle->protocol.OpenEx = 0;
    handle->protocol.ReadEx = 0;
    handle->protocol.WriteEx = 0;
    handle->protocol.FlushEx = 0;
}

OPENBOOT_BTI static EFI_STATUS EFIAPI openboot_open_volume(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *This,
                                                            EFI_FILE_PROTOCOL **Root)
{
    struct openboot_uefi_volume *volume = (void *)This;
    if (!This || !Root)
        return EFI_INVALID_PARAMETER;
    if (volume->kind != OPENBOOT_UEFI_FS_UDF && volume->kind != OPENBOOT_UEFI_FS_FAT32 &&
        volume->kind != OPENBOOT_UEFI_FS_EXFAT && volume->kind != OPENBOOT_UEFI_FS_NTFS)
        return EFI_VOLUME_CORRUPTED;
    struct openboot_uefi_file_handle *handle = openboot_storage_handle(volume);
    if (!handle)
        return EFI_OUT_OF_RESOURCES;
    openboot_storage_file_init(handle, volume);
    if (volume->kind == OPENBOOT_UEFI_FS_UDF)
        handle->file.udf = volume->fs.udf.root;
    else if (volume->kind == OPENBOOT_UEFI_FS_FAT32) {
        handle->file.fat32.first_cluster = volume->fs.fat32.root_cluster;
        handle->file.fat32.data_size = 0;
        handle->file.fat32.directory = 1;
    } else {
        /* exFAT / NTFS: the root is whatever the filesystem's own lookup says "/" is */
        int result = openboot_volume_lookup(volume, "/", &handle->file);
        if (result) {
            handle->used = 0;
            return openboot_storage_status(result);
        }
    }
    handle->path[0] = '/';
    handle->path[1] = 0;
    *Root = &handle->protocol;
    return EFI_SUCCESS;
}

static void openboot_storage_volume_init(struct openboot_uefi_volume *volume, UINTN kind)
{
    volume->kind = kind;
    volume->simple_fs.Revision = 0;
    volume->simple_fs.OpenVolume = 0;
    for (UINTN index = 0; index < OPENBOOT_UEFI_MAX_FILES; index++)
        volume->handles[index].used = 0;
}

static int openboot_storage_volume_ready(struct openboot_uefi_volume *volume, int result)
{
    if (result)
        return result;
    volume->simple_fs.Revision = 1;
    volume->simple_fs.OpenVolume = openboot_open_volume;
    return 0;
}

int openboot_uefi_udf_mount(struct openboot_uefi_volume *volume, void *context,
                            openboot_storage_read_fn read)
{
    if (!volume || !read)
        return OPENBOOT_UDF_ERR_ARGUMENT;
    openboot_storage_volume_init(volume, OPENBOOT_UEFI_FS_UDF);
    return openboot_storage_volume_ready(volume, openboot_udf_mount(&volume->fs.udf, context, read));
}

int openboot_uefi_fat32_mount(struct openboot_uefi_volume *volume, void *context,
                              openboot_storage_read_fn read)
{
    if (!volume || !read)
        return OPENBOOT_FAT32_ERR_ARGUMENT;
    openboot_storage_volume_init(volume, OPENBOOT_UEFI_FS_FAT32);
    return openboot_storage_volume_ready(
        volume, openboot_fat32_mount(&volume->fs.fat32, context, read));
}

int openboot_uefi_exfat_mount(struct openboot_uefi_volume *volume, void *context,
                              openboot_storage_read_fn read)
{
    if (!volume || !read)
        return OPENBOOT_EXFAT_ERR_ARGUMENT;
    openboot_storage_volume_init(volume, OPENBOOT_UEFI_FS_EXFAT);
    return openboot_storage_volume_ready(
        volume, openboot_exfat_mount(&volume->fs.exfat, context, read));
}

int openboot_uefi_ntfs_mount(struct openboot_uefi_volume *volume, void *context,
                             openboot_storage_read_fn read)
{
    if (!volume || !read)
        return OPENBOOT_NTFS_ERR_ARGUMENT;
    openboot_storage_volume_init(volume, OPENBOOT_UEFI_FS_NTFS);
    return openboot_storage_volume_ready(
        volume, openboot_ntfs_mount(&volume->fs.ntfs, context, read));
}

int openboot_uefi_mount(struct openboot_uefi_volume *volume, UINTN kind, void *context,
                        openboot_storage_read_fn read)
{
    /* if-chain on purpose: a switch may compile to a jump table (`br` + rodata offsets) */
    if (kind == OPENBOOT_UEFI_FS_UDF)
        return openboot_uefi_udf_mount(volume, context, read);
    if (kind == OPENBOOT_UEFI_FS_FAT32)
        return openboot_uefi_fat32_mount(volume, context, read);
    if (kind == OPENBOOT_UEFI_FS_EXFAT)
        return openboot_uefi_exfat_mount(volume, context, read);
    if (kind == OPENBOOT_UEFI_FS_NTFS)
        return openboot_uefi_ntfs_mount(volume, context, read);
    return OPENBOOT_UDF_ERR_ARGUMENT;
}

void openboot_uefi_volume_reset(struct openboot_uefi_volume *volume)
{
    if (!volume)
        return;
    volume->kind = 0;
    volume->simple_fs.Revision = 0;
    volume->simple_fs.OpenVolume = 0;
    for (UINTN index = 0; index < OPENBOOT_UEFI_MAX_FILES; index++)
        volume->handles[index].used = 0;
}

int openboot_uefi_volume_find_file(struct openboot_uefi_volume *volume, const char *path)
{
    union openboot_uefi_file file;
    if (!volume || !path)
        return OPENBOOT_UDF_ERR_ARGUMENT;
    int result = openboot_volume_lookup(volume, path, &file);
    if (result)
        return result;
    return openboot_file_directory(volume->kind, &file) ? OPENBOOT_UDF_ERR_NOT_FOUND : 0;
}

int openboot_uefi_volume_stat(struct openboot_uefi_volume *volume, const char *path, uint64_t *size, int *directory)
{
    union openboot_uefi_file file;
    if (!volume || !path || !size || !directory)
        return OPENBOOT_UDF_ERR_ARGUMENT;
    int result = openboot_volume_lookup(volume, path, &file);
    if (result)
        return result;
    *directory = openboot_file_directory(volume->kind, &file);
    if (volume->kind == OPENBOOT_UEFI_FS_UDF)
        *size = file.udf.information_length;
    else if (volume->kind == OPENBOOT_UEFI_FS_FAT32)
        *size = file.fat32.data_size;
    else if (volume->kind == OPENBOOT_UEFI_FS_EXFAT)
        *size = file.exfat.data_size;
    else
        *size = file.ntfs.data_size;
    return 0;
}

int openboot_uefi_volume_read_file(struct openboot_uefi_volume *volume, const char *path,
                                   uint64_t offset, void *buffer, size_t size)
{
    union openboot_uefi_file file;
    if (!volume || !path || (!buffer && size))
        return OPENBOOT_UDF_ERR_ARGUMENT;
    int result = openboot_volume_lookup(volume, path, &file);
    if (result)
        return result;
    if (openboot_file_directory(volume->kind, &file))
        return OPENBOOT_UDF_ERR_ARGUMENT;
    return openboot_file_read_at(volume, &file, offset, buffer, size);
}

#endif
