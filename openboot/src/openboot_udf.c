/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/* Bounded read-only UDF 1.02+ reader for Windows installation media. Supported:
 * type-1 partition maps, File/Extended File Entries, embedded data and
 * short/long allocation descriptors. Unsupported metadata/VAT paths fail
 * explicitly instead of returning bytes from the wrong extent. */

#ifdef RAW_USB_HOST

#include "openboot_udf.h"

#ifndef OPENBOOT_HOST_TEST
#pragma clang section text=".boot_exec.openboot_udf"
#endif
#if defined(OPENBOOT_HOST_TEST) && defined(OPENBOOT_UDF_TRACE)
#include <stdio.h>
#define UDF_DEBUG(...) fprintf(stderr, __VA_ARGS__)
#else
#define UDF_DEBUG(...)
#endif

#define UDF_SECTOR 2048
#define UDF_TAG_ANCHOR 2
#define UDF_TAG_PARTITION 5
#define UDF_TAG_LOGICAL_VOLUME 6
#define UDF_TAG_TERMINATING 8
#define UDF_TAG_FILE_SET 256
#define UDF_TAG_FILE_ENTRY 261
#define UDF_TAG_EXTENDED_FILE_ENTRY 266
#define UDF_FILE_TYPE_DIRECTORY 4
#define UDF_FILE_TYPE_REGULAR 5
#define UDF_EXTENT_LENGTH_MASK 0x3fffffffU

struct udf_address {
    uint32_t length;
    uint32_t block;
    uint16_t partition;
};

static uint16_t udf_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t udf_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t udf_le64(const uint8_t *p)
{
    return (uint64_t)udf_le32(p) | ((uint64_t)udf_le32(p + 4) << 32);
}

static struct udf_address udf_long_ad(const uint8_t *p)
{
    struct udf_address address;
    address.length = udf_le32(p) & UDF_EXTENT_LENGTH_MASK;
    address.block = udf_le32(p + 4);
    address.partition = udf_le16(p + 8);
    return address;
}

static int udf_valid_tag(const uint8_t *descriptor, uint16_t expected)
{
    if (udf_le16(descriptor) != expected)
        return 0;
    uint8_t sum = 0;
    for (uint32_t index = 0; index < 16; index++) {
        if (index != 4)
            sum = (uint8_t)(sum + descriptor[index]);
    }
    return sum == descriptor[4];
}

static int udf_map_block(struct openboot_udf *fs, uint16_t partition, uint32_t block,
                         uint64_t *byte_offset)
{
    if (partition >= fs->partition_count)
        return OPENBOOT_UDF_ERR_FORMAT;
    struct openboot_udf_partition *mapping = &fs->partitions[partition];
    if (block >= mapping->length)
        return OPENBOOT_UDF_ERR_FORMAT;
    uint64_t absolute = (uint64_t)mapping->start + block;
    if (absolute > UINT64_MAX / fs->block_size)
        return OPENBOOT_UDF_ERR_FORMAT;
    *byte_offset = absolute * fs->block_size;
    return 0;
}

static int udf_read_at(struct openboot_udf *fs, uint16_t partition, uint32_t block,
                       void *buffer, size_t size)
{
    uint64_t offset;
    int result = udf_map_block(fs, partition, block, &offset);
    if (result)
        return result;
    if (fs->read(fs->context, offset, buffer, size))
        return OPENBOOT_UDF_ERR_IO;
    return 0;
}

static int udf_load_file(struct openboot_udf *fs, struct udf_address address,
                         struct openboot_udf_file *file)
{
    uint8_t descriptor[UDF_SECTOR];
    int result = udf_read_at(fs, address.partition, address.block, descriptor, sizeof(descriptor));
    if (result)
        return result;
    uint16_t tag = udf_le16(descriptor);
    UDF_DEBUG("load_file partition=%u block=%u tag=%u checksum=%u\n", address.partition,
              address.block, tag, udf_valid_tag(descriptor, tag));
    if (tag != UDF_TAG_FILE_ENTRY && tag != UDF_TAG_EXTENDED_FILE_ENTRY)
        return OPENBOOT_UDF_ERR_FORMAT;
    if (!udf_valid_tag(descriptor, tag))
        return OPENBOOT_UDF_ERR_FORMAT;

    uint32_t base = tag == UDF_TAG_FILE_ENTRY ? 176 : 216;
    uint32_t ea_offset = tag == UDF_TAG_FILE_ENTRY ? 168 : 208;
    uint32_t ad_offset = ea_offset + 4;
    uint32_t extended_attributes = udf_le32(descriptor + ea_offset);
    uint32_t allocation_length = udf_le32(descriptor + ad_offset);
    if (base + extended_attributes > UDF_SECTOR ||
        base + extended_attributes + allocation_length > UDF_SECTOR)
        return OPENBOOT_UDF_ERR_UNSUPPORTED;

    file->information_length = udf_le64(descriptor + 56);
    file->embedded_offset = 0;
    file->extent_count = 0;
    file->partition = address.partition;
    file->file_type = descriptor[27];
    file->allocation_type = descriptor[34] & 7;
    UDF_DEBUG("  base=%u ea=%u ad=%u info=%llu alloc=%u type=%u\n", base,
              extended_attributes, allocation_length,
              (unsigned long long)file->information_length, file->allocation_type,
              file->file_type);

    const uint8_t *allocations = descriptor + base + extended_attributes;
    if (file->allocation_type == 3) {
        if (file->information_length > allocation_length)
            return OPENBOOT_UDF_ERR_FORMAT;
        uint64_t entry_offset;
        result = udf_map_block(fs, address.partition, address.block, &entry_offset);
        if (result)
            return result;
        file->embedded_offset = entry_offset + base + extended_attributes;
        return 0;
    }
    if (file->allocation_type > 2)
        return OPENBOOT_UDF_ERR_UNSUPPORTED;
    if (file->allocation_type == 2)
        return OPENBOOT_UDF_ERR_UNSUPPORTED;

    uint32_t descriptor_size = file->allocation_type == 0 ? 8 : 16;
    if (allocation_length % descriptor_size)
        return OPENBOOT_UDF_ERR_FORMAT;
    uint32_t count = allocation_length / descriptor_size;
    if (count > OPENBOOT_UDF_MAX_EXTENTS)
        return OPENBOOT_UDF_ERR_UNSUPPORTED;

    for (uint32_t index = 0; index < count; index++) {
        const uint8_t *entry = allocations + index * descriptor_size;
        uint32_t raw_length = udf_le32(entry);
        struct openboot_udf_extent *extent = &file->extents[file->extent_count];
        extent->length = raw_length & UDF_EXTENT_LENGTH_MASK;
        extent->block = udf_le32(entry + 4);
        extent->partition = file->allocation_type == 0 ? address.partition : udf_le16(entry + 8);
        extent->type = raw_length >> 30;
        if (extent->type == 3)
            return OPENBOOT_UDF_ERR_UNSUPPORTED;
        if (extent->length && extent->type == 0) {
            if (extent->partition >= fs->partition_count)
                return OPENBOOT_UDF_ERR_FORMAT;
            struct openboot_udf_partition *mapping = &fs->partitions[extent->partition];
            if (extent->block >= mapping->length)
                return OPENBOOT_UDF_ERR_FORMAT;
            uint64_t remaining = (uint64_t)(mapping->length - extent->block) * fs->block_size;
            if (extent->length > remaining)
                return OPENBOOT_UDF_ERR_FORMAT;
        }
        file->extent_count++;
    }
    UDF_DEBUG("  loaded extents=%u\n", file->extent_count);
    return 0;
}

int openboot_udf_read(struct openboot_udf *fs, const struct openboot_udf_file *file,
                      uint64_t offset, void *buffer, size_t size)
{
    if (!fs || !fs->read || !file || (!buffer && size))
        return OPENBOOT_UDF_ERR_ARGUMENT;
    if (offset >= file->information_length || !size)
        return 0;
    if (offset > UINT64_MAX - size)
        return OPENBOOT_UDF_ERR_ARGUMENT;
    if (size > file->information_length - offset)
        size = (size_t)(file->information_length - offset);
    if (size > 0x7fffffff)
        size = 0x7fffffff; /* documented short read: public result is signed int */

    uint8_t *output = buffer;
    size_t total = 0;
    if (file->allocation_type == 3) {
        if (file->embedded_offset > UINT64_MAX - offset)
            return OPENBOOT_UDF_ERR_FORMAT;
        if (fs->read(fs->context, file->embedded_offset + offset, output, size))
            return OPENBOOT_UDF_ERR_IO;
        return (int)size;
    }

    uint64_t position = offset;
    for (uint32_t index = 0; index < file->extent_count && total < size; index++) {
        const struct openboot_udf_extent *extent = &file->extents[index];
        if (position >= extent->length) {
            position -= extent->length;
            continue;
        }
        uint64_t extent_offset = position;
        position = 0;
        while (extent_offset < extent->length && total < size) {
            uint64_t available = extent->length - extent_offset;
            size_t chunk = size - total;
            if (chunk > available)
                chunk = (size_t)available;
            if (extent->type == 1 || extent->type == 2) {
                for (size_t byte = 0; byte < chunk; byte++)
                    output[total + byte] = 0;
            } else {
                uint64_t read_offset;
                int result = udf_map_block(fs, extent->partition, extent->block, &read_offset);
                if (result)
                    return result;
                if (read_offset > UINT64_MAX - extent_offset)
                    return OPENBOOT_UDF_ERR_FORMAT;
                read_offset += extent_offset;
                if (fs->read(fs->context, read_offset, output + total, chunk))
                    return OPENBOOT_UDF_ERR_IO;
            }
            extent_offset += chunk;
            total += chunk;
        }
    }
    if (total != size)
        return OPENBOOT_UDF_ERR_FORMAT;
    return (int)total;
}

static int udf_name_equal(const uint8_t *identifier, uint8_t length, const char *component,
                          size_t component_length)
{
    if (!length)
        return 0;
    if (identifier[0] == 8) {
        if (length != component_length + 1)
            return 0;
        for (size_t index = 0; index < component_length; index++) {
            uint8_t a = identifier[index + 1];
            uint8_t b = (uint8_t)component[index];
            if (a >= 'a' && a <= 'z')
                a -= 'a' - 'A';
            if (b >= 'a' && b <= 'z')
                b -= 'a' - 'A';
            if (a != b)
                return 0;
        }
        return 1;
    }
    if (identifier[0] == 16) {
        if (length != 1 + 2 * component_length)
            return 0;
        for (size_t index = 0; index < component_length; index++) {
            if (identifier[1 + 2 * index])
                return 0;
            uint8_t a = identifier[2 + 2 * index];
            uint8_t b = (uint8_t)component[index];
            if (a >= 'a' && a <= 'z')
                a -= 'a' - 'A';
            if (b >= 'a' && b <= 'z')
                b -= 'a' - 'A';
            if (a != b)
                return 0;
        }
        return 1;
    }
    return 0;
}

static int udf_find_in_directory(struct openboot_udf *fs,
                                 const struct openboot_udf_file *directory,
                                 const char *component, size_t component_length,
                                 struct openboot_udf_file *result_file)
{
    if (directory->file_type != UDF_FILE_TYPE_DIRECTORY)
        return OPENBOOT_UDF_ERR_NOT_FOUND;
    uint64_t offset = 0;
    while (offset < directory->information_length) {
        uint8_t header[38];
        int got = openboot_udf_read(fs, directory, offset, header, sizeof(header));
        if (got < 0)
            return got;
        if (got != sizeof(header))
            return OPENBOOT_UDF_ERR_FORMAT;
        /* Some CDIMAGE parent entries carry extra aligned padding not covered
         * by l_fi/l_iu. Accept only a bounded run followed by a valid FID tag. */
        for (uint32_t padding = 0; !udf_valid_tag(header, 257) && padding < 16; padding += 4) {
            offset += 4;
            got = openboot_udf_read(fs, directory, offset, header, sizeof(header));
            if (got < 0)
                return got;
            if (got != sizeof(header))
                return OPENBOOT_UDF_ERR_FORMAT;
        }
        if (!udf_valid_tag(header, 257))
            return OPENBOOT_UDF_ERR_FORMAT;

        uint8_t identifier_length = header[19];
        uint16_t implementation_length = udf_le16(header + 36);
        uint64_t record_length = 38ULL + identifier_length + implementation_length;
        record_length = (record_length + 3) & ~3ULL;
        if (record_length > 1024 || offset + record_length > directory->information_length)
            return OPENBOOT_UDF_ERR_UNSUPPORTED;
        uint8_t record[1024];
        got = openboot_udf_read(fs, directory, offset, record, (size_t)record_length);
        if (got < 0)
            return got;
        if (got != (int)record_length || __builtin_memcmp(record, header, sizeof(header)))
            return OPENBOOT_UDF_ERR_FORMAT;

        uint8_t characteristics = record[18];
        UDF_DEBUG("fid offset=%llu char=%#x lfi=%u iu=%u rec=%llu first=%#x\n",
                  (unsigned long long)offset, characteristics, identifier_length,
                  implementation_length, (unsigned long long)record_length,
                  record[38 + implementation_length]);
        if (!(characteristics & (0x04 | 0x08))) {
            const uint8_t *identifier = record + 38 + implementation_length;
            if (udf_name_equal(identifier, identifier_length, component, component_length)) {
                struct udf_address address = udf_long_ad(record + 20);
                return udf_load_file(fs, address, result_file);
            }
        }
        offset += record_length;
    }
    return OPENBOOT_UDF_ERR_NOT_FOUND;
}

int openboot_udf_lookup(struct openboot_udf *fs, const char *path, struct openboot_udf_file *file)
{
    if (!fs || !fs->read || !path || !file)
        return OPENBOOT_UDF_ERR_ARGUMENT;
    struct openboot_udf_file current = fs->root;
    const char *cursor = path;
    while (*cursor) {
        while (*cursor == '/')
            cursor++;
        if (!*cursor)
            break;
        const char *component = cursor;
        while (*cursor && *cursor != '/')
            cursor++;
        size_t length = (size_t)(cursor - component);
        if (length == 1 && component[0] == '.')
            continue;
        if (length == 2 && component[0] == '.' && component[1] == '.')
            return OPENBOOT_UDF_ERR_ARGUMENT;
        struct openboot_udf_file next;
        int result = udf_find_in_directory(fs, &current, component, length, &next);
        if (result)
            return result;
        current = next;
    }
    *file = current;
    return 0;
}

int openboot_udf_mount(struct openboot_udf *fs, void *context, openboot_udf_read_fn read)
{
    if (!fs || !read)
        return OPENBOOT_UDF_ERR_ARGUMENT;
    fs->context = context;
    fs->read = read;
    fs->block_size = UDF_SECTOR;
    fs->partition_count = 0;

    uint8_t descriptor[UDF_SECTOR];
    int found_nsr = 0;
    for (uint32_t sector = 16; sector < 32; sector++) {
        if (read(context, (uint64_t)sector * UDF_SECTOR, descriptor, UDF_SECTOR))
            return OPENBOOT_UDF_ERR_IO;
        if (!__builtin_memcmp(descriptor + 1, "NSR02", 5) ||
            !__builtin_memcmp(descriptor + 1, "NSR03", 5)) {
            found_nsr = 1;
            break;
        }
    }
    if (!found_nsr)
        return OPENBOOT_UDF_ERR_FORMAT;

    uint8_t anchor[512];
    if (read(context, 256ULL * UDF_SECTOR, anchor, sizeof(anchor)))
        return OPENBOOT_UDF_ERR_IO;
    if (!udf_valid_tag(anchor, UDF_TAG_ANCHOR))
        return OPENBOOT_UDF_ERR_FORMAT;
    uint32_t vds_length = udf_le32(anchor + 16);
    uint32_t vds_block = udf_le32(anchor + 20);
    if (!vds_length || vds_length % UDF_SECTOR || vds_length > 64 * UDF_SECTOR)
        return OPENBOOT_UDF_ERR_FORMAT;

    uint32_t pd_start[64];
    uint32_t pd_length[64];
    uint16_t pd_number[64];
    uint32_t pd_count = 0;
    uint8_t logical_volume[UDF_SECTOR];
    int found_lvd = 0;

    for (uint32_t offset = 0; offset < vds_length; offset += UDF_SECTOR) {
        uint64_t absolute = ((uint64_t)vds_block * UDF_SECTOR) + offset;
        if (read(context, absolute, descriptor, UDF_SECTOR))
            return OPENBOOT_UDF_ERR_IO;
        uint16_t tag = udf_le16(descriptor);
        if (tag == UDF_TAG_TERMINATING)
            break;
        if (tag == UDF_TAG_PARTITION && udf_valid_tag(descriptor, tag)) {
            uint16_t number = udf_le16(descriptor + 22);
            if (pd_count >= 64)
                return OPENBOOT_UDF_ERR_UNSUPPORTED;
            pd_number[pd_count] = number;
            pd_start[pd_count] = udf_le32(descriptor + 188);
            pd_length[pd_count] = udf_le32(descriptor + 192);
            pd_count++;
        } else if (tag == UDF_TAG_LOGICAL_VOLUME && udf_valid_tag(descriptor, tag)) {
            __builtin_memcpy(logical_volume, descriptor, UDF_SECTOR);
            found_lvd = 1;
        }
    }
    if (!found_lvd || udf_le32(logical_volume + 212) != UDF_SECTOR)
        return OPENBOOT_UDF_ERR_FORMAT;

    uint32_t map_count = udf_le32(logical_volume + 268);
    uint32_t map_length = udf_le32(logical_volume + 264);
    if (!map_count || map_count > OPENBOOT_UDF_MAX_PARTITIONS ||
        map_length > UDF_SECTOR - 440)
        return OPENBOOT_UDF_ERR_UNSUPPORTED;
    uint32_t map_end = 440 + map_length;
    uint32_t map_offset = 440;
    for (uint32_t index = 0; index < map_count; index++) {
        if (map_offset > map_end || map_end - map_offset < 2)
            return OPENBOOT_UDF_ERR_FORMAT;
        uint8_t type = logical_volume[map_offset];
        uint8_t length = logical_volume[map_offset + 1];
        if (type != 1 || length < 6)
            return OPENBOOT_UDF_ERR_UNSUPPORTED;
        if (map_end - map_offset < length)
            return OPENBOOT_UDF_ERR_FORMAT;
        uint16_t partition_number = udf_le16(logical_volume + map_offset + 4);
        uint32_t pd = 0;
        while (pd < pd_count && pd_number[pd] != partition_number)
            pd++;
        if (pd == pd_count)
            return OPENBOOT_UDF_ERR_FORMAT;
        fs->partitions[index].start = pd_start[pd];
        fs->partitions[index].length = pd_length[pd];
        fs->partitions[index].number = partition_number;
        map_offset += length;
    }
    if (map_offset != map_end)
        return OPENBOOT_UDF_ERR_FORMAT;
    fs->partition_count = map_count;

    struct udf_address fsd = udf_long_ad(logical_volume + 248);
    int result = udf_read_at(fs, fsd.partition, fsd.block, descriptor, UDF_SECTOR);
    if (result)
        return result;
    if (!udf_valid_tag(descriptor, UDF_TAG_FILE_SET))
        return OPENBOOT_UDF_ERR_FORMAT;
    struct udf_address root = udf_long_ad(descriptor + 400);
    return udf_load_file(fs, root, &fs->root);
}

int openboot_udf_volume_label(struct openboot_udf *fs, char *output, size_t capacity)
{
    if (!fs || !fs->read || !output || capacity < 2)
        return OPENBOOT_UDF_ERR_ARGUMENT;
    uint8_t anchor[512];
    if (fs->read(fs->context, 256ULL * UDF_SECTOR, anchor, sizeof(anchor)))
        return OPENBOOT_UDF_ERR_IO;
    if (!udf_valid_tag(anchor, UDF_TAG_ANCHOR))
        return OPENBOOT_UDF_ERR_FORMAT;
    uint32_t length = udf_le32(anchor + 16);
    uint32_t block = udf_le32(anchor + 20);
    if (!length || length % UDF_SECTOR || length > 64 * UDF_SECTOR)
        return OPENBOOT_UDF_ERR_FORMAT;
    uint8_t descriptor[UDF_SECTOR];
    for (uint32_t offset = 0; offset < length; offset += UDF_SECTOR) {
        uint64_t absolute = (uint64_t)block * UDF_SECTOR + offset;
        if (fs->read(fs->context, absolute, descriptor, sizeof(descriptor)))
            return OPENBOOT_UDF_ERR_IO;
        uint16_t tag = udf_le16(descriptor);
        if (tag == UDF_TAG_TERMINATING)
            break;
        if (tag != UDF_TAG_LOGICAL_VOLUME || !udf_valid_tag(descriptor, tag))
            continue;
        size_t count = 0;
        for (size_t index = 0; index < 64; index++) {
            uint16_t unit = udf_le16(descriptor + 64 + index * 2);
            if (!unit)
                break;
            if (count + 1 >= capacity)
                break;
            output[count++] = unit >= 0x20 && unit < 0x7f ? (char)unit : '?';
        }
        while (count && output[count - 1] == ' ')
            count--;
        output[count] = 0;
        if (count)
            return 0;
    }
    for (uint32_t sector = 16; sector < 32; sector++) {
        if (fs->read(fs->context, (uint64_t)sector * UDF_SECTOR, descriptor, sizeof(descriptor)))
            return OPENBOOT_UDF_ERR_IO;
        if ((udf_le16(descriptor) & 0xff) != 1)
            continue;
        size_t count = 0;
        while (count < 32 && count + 1 < capacity && descriptor[40 + count] &&
               descriptor[40 + count] != ' ') {
            output[count] = descriptor[40 + count] >= 0x20 && descriptor[40 + count] < 0x7f
                                ? descriptor[40 + count]
                                : '?';
            count++;
        }
        output[count] = 0;
        return 0;
    }
    return OPENBOOT_UDF_ERR_NOT_FOUND;
}

#endif
