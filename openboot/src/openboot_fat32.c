/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/* Bounded read-only FAT32 reader with short names and LFN support. */

#ifdef RAW_USB_HOST

#include "openboot_fat32.h"

#ifndef OPENBOOT_HOST_TEST
#pragma clang section text=".boot_exec.openboot_fat32"
#endif

#define FAT32_EOC 0x0ffffff8U
#define FAT32_BAD 0x0ffffff7U

static uint16_t fat_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t fat_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static int fat_cluster_offset(struct openboot_fat32 *fs, uint32_t cluster, uint64_t *offset)
{
    if (cluster < 2 || cluster >= fs->cluster_count + 2)
        return OPENBOOT_FAT32_ERR_FORMAT;
    uint64_t relative = (uint64_t)(cluster - 2) * fs->cluster_size;
    if (relative > UINT64_MAX - fs->data_offset)
        return OPENBOOT_FAT32_ERR_FORMAT;
    *offset = fs->data_offset + relative;
    return 0;
}

static int fat_next_cluster(struct openboot_fat32 *fs, uint32_t cluster, uint32_t *next)
{
    if (cluster < 2 || cluster >= fs->cluster_count + 2)
        return OPENBOOT_FAT32_ERR_FORMAT;
    uint64_t relative = (uint64_t)cluster * 4;
    uint64_t sector = (relative / fs->bytes_per_sector) * fs->bytes_per_sector;
    uint64_t absolute = fs->fat_offset + sector;
    if (!fs->fat_cache_valid || fs->fat_cache_offset != absolute) {
        fs->fat_cache_valid = 0;
        if (fs->read(fs->context, absolute, fs->fat_cache, fs->bytes_per_sector))
            return OPENBOOT_FAT32_ERR_IO;
        fs->fat_cache_offset = absolute;
        fs->fat_cache_valid = 1;
    }
    *next = fat_le32(fs->fat_cache + (relative - sector)) & 0x0fffffffU;
    if (*next == FAT32_BAD || (*next && *next < 2))
        return OPENBOOT_FAT32_ERR_FORMAT;
    return 0;
}

/* Cluster number of cluster `index` of the chain starting at `first`, resuming from the last
 * position reached so sequential access costs one FAT step per cluster. A chain claiming more
 * clusters than the volume has is a loop: FORMAT. A chain that ends early: FORMAT as well. */
static int fat_chain_cluster(struct openboot_fat32 *fs, uint32_t first, uint64_t index,
                             uint32_t *cluster)
{
    if (first < 2 || first >= fs->cluster_count + 2 || index >= fs->cluster_count)
        return OPENBOOT_FAT32_ERR_FORMAT;
    uint32_t position = 0;
    uint32_t current = first;
    if (fs->chain_first == first && fs->chain_index <= index) {
        position = fs->chain_index;
        current = fs->chain_cluster;
    }
    while (position < index) {
        uint32_t next;
        int result = fat_next_cluster(fs, current, &next);
        if (result)
            return result;
        if (next >= FAT32_EOC)
            return OPENBOOT_FAT32_ERR_FORMAT;
        current = next;
        position++;
    }
    fs->chain_first = first;
    fs->chain_index = position;
    fs->chain_cluster = current;
    *cluster = current;
    return 0;
}

int openboot_fat32_mount(struct openboot_fat32 *fs, void *context, openboot_fat32_read_fn read)
{
    if (!fs || !read)
        return OPENBOOT_FAT32_ERR_ARGUMENT;
    uint8_t boot[512];
    if (read(context, 0, boot, sizeof(boot)))
        return OPENBOOT_FAT32_ERR_IO;
    if (boot[510] != 0x55 || boot[511] != 0xaa)
        return OPENBOOT_FAT32_ERR_FORMAT;

    uint32_t bytes_per_sector = fat_le16(boot + 11);
    uint32_t sectors_per_cluster = boot[13];
    uint32_t reserved = fat_le16(boot + 14);
    uint32_t fats = boot[16];
    uint32_t total = fat_le16(boot + 19);
    uint32_t fat_size = fat_le32(boot + 36);
    uint32_t root_cluster = fat_le32(boot + 44);
    if (!total)
        total = fat_le32(boot + 32);
    if ((bytes_per_sector != 512 && bytes_per_sector != 1024 && bytes_per_sector != 2048 &&
         bytes_per_sector != 4096) ||
        !sectors_per_cluster || (sectors_per_cluster & (sectors_per_cluster - 1)) ||
        !reserved || !fats || !fat_size || fat_le16(boot + 17) || fat_le16(boot + 22))
        return OPENBOOT_FAT32_ERR_FORMAT;

    uint64_t fat_sectors = (uint64_t)fats * fat_size;
    uint64_t data_sector = (uint64_t)reserved + fat_sectors;
    if (data_sector >= total || sectors_per_cluster > UINT32_MAX / bytes_per_sector)
        return OPENBOOT_FAT32_ERR_FORMAT;
    uint64_t data_sectors = total - data_sector;
    uint32_t cluster_count = (uint32_t)(data_sectors / sectors_per_cluster);
    if (!cluster_count || root_cluster < 2 || root_cluster >= cluster_count + 2)
        return OPENBOOT_FAT32_ERR_FORMAT;
    uint64_t required_fat_bytes = (uint64_t)(cluster_count + 2) * 4;
    uint64_t available_fat_bytes = (uint64_t)fat_size * bytes_per_sector;
    if (available_fat_bytes < required_fat_bytes)
        return OPENBOOT_FAT32_ERR_FORMAT;

    fs->context = context;
    fs->read = read;
    fs->bytes_per_sector = bytes_per_sector;
    fs->sectors_per_cluster = sectors_per_cluster;
    fs->cluster_size = sectors_per_cluster * bytes_per_sector;
    fs->cluster_count = cluster_count;
    fs->root_cluster = root_cluster;
    fs->fat_offset = (uint64_t)reserved * bytes_per_sector;
    fs->data_offset = data_sector * bytes_per_sector;
    fs->fat_cache_valid = 0;
    fs->fat_cache_offset = 0;
    fs->chain_first = 0;
    fs->chain_index = 0;
    fs->chain_cluster = 0;
    return 0;
}

static int fat_ascii_equal(uint8_t a, uint8_t b)
{
    if (a >= 'a' && a <= 'z')
        a -= 'a' - 'A';
    if (b >= 'a' && b <= 'z')
        b -= 'a' - 'A';
    return a == b;
}

static int fat_short_equal(const uint8_t *entry, const char *component, size_t length)
{
    char name[13];
    size_t position = 0;
    for (size_t index = 0; index < 8 && entry[index] != ' '; index++)
        name[position++] = entry[index];
    if (entry[8] != ' ') {
        name[position++] = '.';
        for (size_t index = 8; index < 11 && entry[index] != ' '; index++)
            name[position++] = entry[index];
    }
    if (position != length)
        return 0;
    for (size_t index = 0; index < length; index++) {
        if (!fat_ascii_equal(name[index], (uint8_t)component[index]))
            return 0;
    }
    return 1;
}

static uint8_t fat_lfn_checksum(const uint8_t *short_name)
{
    uint8_t sum = 0;
    for (size_t index = 0; index < 11; index++)
        sum = (uint8_t)((sum >> 1) | (sum << 7)) + short_name[index];
    return sum;
}

struct fat_lfn_state {
    uint16_t name[256];
    uint8_t expected;
    uint8_t checksum;
};

static void fat_lfn_reset(struct fat_lfn_state *state)
{
    state->expected = 0;
}

static void fat_lfn_add(struct fat_lfn_state *state, const uint8_t *entry)
{
    uint8_t sequence = entry[0] & 0x1f;
    if (!sequence || sequence > 20 || (entry[0] & 0xa0) || entry[12] || fat_le16(entry + 26)) {
        fat_lfn_reset(state);
        return;
    }
    if (entry[0] & 0x40) {
        state->expected = sequence;
        state->checksum = entry[13];
        for (size_t index = 0; index < 256; index++)
            state->name[index] = 0;
    } else if (!state->expected || sequence != state->expected - 1 ||
               state->checksum != entry[13]) {
        fat_lfn_reset(state);
        return;
    } else {
        state->expected = sequence;
    }
    static const uint8_t offsets[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
    for (size_t index = 0; index < 13; index++)
        state->name[(sequence - 1) * 13 + index] = fat_le16(entry + offsets[index]);
}

static int fat_lfn_equal(struct fat_lfn_state *state, const uint8_t *entry,
                         const char *component, size_t length)
{
    if (state->expected != 1 || state->checksum != fat_lfn_checksum(entry))
        return 0;
    size_t actual = 0;
    while (actual < 255 && state->name[actual] && state->name[actual] != 0xffff)
        actual++;
    if (actual != length)
        return 0;
    for (size_t index = 0; index < length; index++) {
        if (state->name[index] > 127 ||
            !fat_ascii_equal((uint8_t)state->name[index], (uint8_t)component[index]))
            return 0;
    }
    return 1;
}

static int fat_find_in_directory(struct openboot_fat32 *fs, uint32_t start_cluster,
                                 const char *component, size_t component_length,
                                 struct openboot_fat32_file *file)
{
    struct fat_lfn_state lfn;
    lfn.expected = 0;
    uint32_t cluster = start_cluster;
    for (uint32_t chain = 0; chain <= fs->cluster_count; chain++) {
        uint64_t cluster_offset;
        int result = fat_cluster_offset(fs, cluster, &cluster_offset);
        if (result)
            return result;
        for (uint32_t sector = 0; sector < fs->sectors_per_cluster; sector++) {
            uint8_t data[4096];
            if (fs->read(fs->context, cluster_offset + (uint64_t)sector * fs->bytes_per_sector,
                         data, fs->bytes_per_sector))
                return OPENBOOT_FAT32_ERR_IO;
            for (uint32_t offset = 0; offset < fs->bytes_per_sector; offset += 32) {
                const uint8_t *entry = data + offset;
                if (!entry[0])
                    return OPENBOOT_FAT32_ERR_NOT_FOUND;
                if (entry[0] == 0xe5) {
                    fat_lfn_reset(&lfn);
                    continue;
                }
                if (entry[11] == 0x0f) {
                    fat_lfn_add(&lfn, entry);
                    continue;
                }
                if (entry[11] & 0x08) {
                    fat_lfn_reset(&lfn);
                    continue;
                }
                if (entry[0] == '.') {
                    fat_lfn_reset(&lfn);
                    continue;
                }
                int match = fat_lfn_equal(&lfn, entry, component, component_length) ||
                            fat_short_equal(entry, component, component_length);
                fat_lfn_reset(&lfn);
                if (match) {
                    file->first_cluster = ((uint32_t)fat_le16(entry + 20) << 16) |
                                          fat_le16(entry + 26);
                    file->data_size = fat_le32(entry + 28);
                    file->directory = (entry[11] & 0x10) != 0;
                    if (file->directory && file->first_cluster < 2)
                        return OPENBOOT_FAT32_ERR_FORMAT;
                    return 0;
                }
            }
        }
        uint32_t next;
        result = fat_next_cluster(fs, cluster, &next);
        if (result)
            return result;
        if (next >= FAT32_EOC)
            break;
        cluster = next;
    }
    return OPENBOOT_FAT32_ERR_NOT_FOUND;
}

int openboot_fat32_lookup(struct openboot_fat32 *fs, const char *path,
                          struct openboot_fat32_file *file)
{
    if (!fs || !fs->read || !path || !file)
        return OPENBOOT_FAT32_ERR_ARGUMENT;
    file->first_cluster = fs->root_cluster;
    file->data_size = 0;
    file->directory = 1;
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
            return OPENBOOT_FAT32_ERR_ARGUMENT;
        if (!file->directory)
            return OPENBOOT_FAT32_ERR_NOT_FOUND;
        int result = fat_find_in_directory(fs, file->first_cluster, component, length, file);
        if (result)
            return result;
    }
    return 0;
}

int openboot_fat32_read(struct openboot_fat32 *fs, const struct openboot_fat32_file *file,
                        uint64_t offset, void *buffer, size_t size)
{
    if (!fs || !fs->read || !file || (!buffer && size) || file->directory)
        return OPENBOOT_FAT32_ERR_ARGUMENT;
    if (offset >= file->data_size || !size)
        return 0;
    if (size > file->data_size - offset)
        size = (size_t)(file->data_size - offset);
    if (size > 0x7fffffff)
        size = 0x7fffffff; /* documented short read: public result is signed int */

    uint8_t *output = buffer;
    size_t total = 0;
    while (total < size) {
        uint64_t position = offset + total;
        uint64_t remaining = size - total;
        uint64_t index = position / fs->cluster_size;
        uint64_t within = position % fs->cluster_size;
        uint32_t cluster;
        int result = fat_chain_cluster(fs, file->first_cluster, index, &cluster);
        if (result)
            return result;
        /* merge physically adjacent clusters into a single device read */
        uint64_t run = fs->cluster_size - within;
        uint32_t current = cluster;
        while (run < remaining) {
            uint32_t next;
            result = fat_next_cluster(fs, current, &next);
            if (result)
                return result;
            if (next >= FAT32_EOC || next != current + 1)
                break;
            current = next;
            index++;
            run += fs->cluster_size;
        }
        fs->chain_first = file->first_cluster;
        fs->chain_index = (uint32_t)index;
        fs->chain_cluster = current;
        uint64_t cluster_offset;
        result = fat_cluster_offset(fs, cluster, &cluster_offset);
        if (result)
            return result;
        size_t chunk = run < remaining ? (size_t)run : (size_t)remaining;
        if (fs->read(fs->context, cluster_offset + within, output + total, chunk))
            return OPENBOOT_FAT32_ERR_IO;
        total += chunk;
    }
    return (int)total;
}

int openboot_fat32_volume_label(struct openboot_fat32 *fs, char *output, size_t capacity)
{
    if (!fs || !fs->read || !output || capacity < 12)
        return OPENBOOT_FAT32_ERR_ARGUMENT;
    uint32_t cluster = fs->root_cluster;
    for (uint32_t chain = 0; chain <= fs->cluster_count; chain++) {
        uint64_t cluster_offset;
        int result = fat_cluster_offset(fs, cluster, &cluster_offset);
        if (result)
            return result;
        for (uint32_t sector = 0; sector < fs->sectors_per_cluster; sector++) {
            uint8_t data[4096];
            if (fs->read(fs->context, cluster_offset + (uint64_t)sector * fs->bytes_per_sector,
                         data, fs->bytes_per_sector))
                return OPENBOOT_FAT32_ERR_IO;
            for (uint32_t offset = 0; offset < fs->bytes_per_sector; offset += 32) {
                const uint8_t *entry = data + offset;
                if (!entry[0])
                    return OPENBOOT_FAT32_ERR_NOT_FOUND;
                if (entry[0] == 0xe5 || entry[11] == 0x0f)
                    continue;
                if (entry[11] != 0x08)
                    continue;
                size_t length = 11;
                while (length && entry[length - 1] == ' ')
                    length--;
                if (!length)
                    return OPENBOOT_FAT32_ERR_FORMAT;
                if (length > capacity - 1)
                    length = capacity - 1;
                for (size_t index = 0; index < length; index++)
                    output[index] = entry[index] >= 0x20 && entry[index] < 0x7f ? entry[index] : '?';
                output[length] = 0;
                return 0;
            }
        }
        uint32_t next;
        result = fat_next_cluster(fs, cluster, &next);
        if (result)
            return result;
        if (next >= FAT32_EOC)
            break;
        cluster = next;
    }
    return OPENBOOT_FAT32_ERR_NOT_FOUND;
}

#endif
