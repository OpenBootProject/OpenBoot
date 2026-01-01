/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/*
 * Bounded read-only exFAT reader (Microsoft's published exFAT file system specification).
 *
 * Streams directory entry sets with no heap and no large stack buffers; verifies every
 * set checksum; honours NoFatChain (contiguous) files and directories, ValidDataLength
 * and 64-bit sizes. Names compare ASCII case-insensitively; the up-case table is not
 * loaded, so a name with non-ASCII characters never matches an ASCII query.
 */

#ifdef RAW_USB_HOST

#include "openboot_exfat.h"

#ifndef OPENBOOT_HOST_TEST
#pragma clang section text=".boot_exec.openboot_exfat"
#endif

#define EXFAT_EOC 0xfffffff8U
#define EXFAT_BAD 0xfffffff7U
#define EXFAT_CHAIN_END 1 /* internal: the FAT chain ended before the requested index */
#define EXFAT_MAX_CLUSTERS 0xfffffff5U
#define EXFAT_SET_MAX_SECONDARY 18

static uint16_t exfat_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t exfat_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t exfat_le64(const uint8_t *p)
{
    return (uint64_t)exfat_le32(p) | ((uint64_t)exfat_le32(p + 4) << 32);
}

int openboot_exfat_mount(struct openboot_exfat *fs, void *context, openboot_exfat_read_fn read)
{
    if (!fs || !read)
        return OPENBOOT_EXFAT_ERR_ARGUMENT;
    uint8_t boot[512];
    if (read(context, 0, boot, sizeof(boot)))
        return OPENBOOT_EXFAT_ERR_IO;
    static const uint8_t name[8] = {'E', 'X', 'F', 'A', 'T', ' ', ' ', ' '};
    for (unsigned index = 0; index < sizeof(name); index++) {
        if (boot[3 + index] != name[index])
            return OPENBOOT_EXFAT_ERR_FORMAT;
    }
    for (unsigned index = 11; index < 64; index++) {
        if (boot[index]) /* MustBeZero: this is how a FAT BPB is told from exFAT */
            return OPENBOOT_EXFAT_ERR_FORMAT;
    }
    if (boot[510] != 0x55 || boot[511] != 0xaa)
        return OPENBOOT_EXFAT_ERR_FORMAT;
    if ((exfat_le16(boot + 104) >> 8) != 1) /* major revision 1 is the only one defined */
        return OPENBOOT_EXFAT_ERR_UNSUPPORTED;

    uint32_t sector_shift = boot[108];
    uint32_t cluster_shift = boot[109];
    uint32_t fats = boot[110];
    if (sector_shift < 9 || sector_shift > 12 || cluster_shift > 25 - sector_shift ||
        (fats != 1 && fats != 2))
        return OPENBOOT_EXFAT_ERR_FORMAT;

    uint64_t bytes_per_sector = (uint64_t)1 << sector_shift;
    uint64_t volume_bytes = exfat_le64(boot + 72) << sector_shift;
    uint64_t fat_offset = (uint64_t)exfat_le32(boot + 80) * bytes_per_sector;
    uint64_t fat_bytes = (uint64_t)exfat_le32(boot + 84) * bytes_per_sector;
    uint64_t heap_offset = (uint64_t)exfat_le32(boot + 88) * bytes_per_sector;
    uint32_t cluster_count = exfat_le32(boot + 92);
    uint32_t root_cluster = exfat_le32(boot + 96);
    uint64_t cluster_size = bytes_per_sector << cluster_shift;
    if (!cluster_count || cluster_count > EXFAT_MAX_CLUSTERS || root_cluster < 2 ||
        root_cluster >= cluster_count + 2 || !fat_bytes || volume_bytes < bytes_per_sector ||
        (exfat_le64(boot + 72) >> (63 - sector_shift)))
        return OPENBOOT_EXFAT_ERR_FORMAT;
    /* FAT(s) must sit between the boot region and the heap, the heap inside the volume */
    if (fat_offset < 24 * bytes_per_sector || fat_offset + fats * fat_bytes > heap_offset ||
        fat_bytes < ((uint64_t)cluster_count + 2) * 4 ||
        heap_offset + (uint64_t)cluster_count * cluster_size > volume_bytes)
        return OPENBOOT_EXFAT_ERR_FORMAT;
    if (fats == 2 && (exfat_le16(boot + 106) & 1)) /* ActiveFat: the second FAT is current */
        fat_offset += fat_bytes;

    fs->context = context;
    fs->read = read;
    fs->bytes_per_sector = (uint32_t)bytes_per_sector;
    fs->cluster_size = (uint32_t)cluster_size;
    fs->cluster_count = cluster_count;
    fs->root_cluster = root_cluster;
    fs->fat_offset = fat_offset;
    fs->fat_bytes = fat_bytes;
    fs->heap_offset = heap_offset;
    fs->fat_cache_valid = 0;
    fs->fat_cache_offset = 0;
    fs->chain_first = 0;
    fs->chain_index = 0;
    fs->chain_cluster = 0;
    return 0;
}

/* Next cluster of a FAT chain: 0 with *next set, EXFAT_CHAIN_END at end-of-chain, or an error. */
static int exfat_fat_next(struct openboot_exfat *fs, uint32_t cluster, uint32_t *next)
{
    if (cluster < 2 || cluster >= fs->cluster_count + 2)
        return OPENBOOT_EXFAT_ERR_FORMAT;
    uint64_t relative = (uint64_t)cluster * 4;
    if (relative + 4 > fs->fat_bytes)
        return OPENBOOT_EXFAT_ERR_FORMAT;
    uint64_t sector = (relative / fs->bytes_per_sector) * fs->bytes_per_sector;
    uint64_t absolute = fs->fat_offset + sector;
    if (!fs->fat_cache_valid || fs->fat_cache_offset != absolute) {
        fs->fat_cache_valid = 0;
        if (fs->read(fs->context, absolute, fs->fat_cache, fs->bytes_per_sector))
            return OPENBOOT_EXFAT_ERR_IO;
        fs->fat_cache_offset = absolute;
        fs->fat_cache_valid = 1;
    }
    uint32_t entry = exfat_le32(fs->fat_cache + (relative - sector));
    if (entry >= EXFAT_EOC)
        return EXFAT_CHAIN_END;
    if (entry == EXFAT_BAD || entry < 2 || entry >= fs->cluster_count + 2)
        return OPENBOOT_EXFAT_ERR_FORMAT;
    *next = entry;
    return 0;
}

/*
 * The cluster holding byte range number `index` (in cluster units) of an object that starts
 * at `first`. Chained objects are walked from a remembered position, so sequential access
 * costs one FAT step per cluster, not a walk from the head each time.
 */
static int exfat_cluster_at(struct openboot_exfat *fs, uint32_t first, int no_fat_chain,
                            uint64_t index, uint32_t *cluster)
{
    if (first < 2 || first >= fs->cluster_count + 2)
        return OPENBOOT_EXFAT_ERR_FORMAT;
    if (index >= fs->cluster_count)
        return OPENBOOT_EXFAT_ERR_FORMAT;
    if (no_fat_chain) {
        if (index >= fs->cluster_count + 2 - first)
            return OPENBOOT_EXFAT_ERR_FORMAT;
        *cluster = first + (uint32_t)index;
        return 0;
    }
    uint32_t position = 0;
    uint32_t current = first;
    if (fs->chain_first == first && fs->chain_index <= index) {
        position = fs->chain_index;
        current = fs->chain_cluster;
    }
    while (position < index) {
        uint32_t next;
        int result = exfat_fat_next(fs, current, &next);
        if (result)
            return result;
        current = next;
        position++;
    }
    fs->chain_first = first;
    fs->chain_index = position;
    fs->chain_cluster = current;
    *cluster = current;
    return 0;
}

static uint64_t exfat_cluster_offset(struct openboot_exfat *fs, uint32_t cluster)
{
    return fs->heap_offset + (uint64_t)(cluster - 2) * fs->cluster_size;
}

static int exfat_ascii_equal(uint16_t unit, uint8_t c)
{
    if (unit > 127 || c > 127)
        return 0;
    if (unit >= 'a' && unit <= 'z')
        unit = (uint16_t)(unit - ('a' - 'A'));
    if (c >= 'a' && c <= 'z')
        c = (uint8_t)(c - ('a' - 'A'));
    return unit == c;
}

/* Streaming parser state for one directory entry set. */
struct exfat_set {
    uint8_t stage; /* 0 idle, 1 expect stream, 2 collecting names */
    uint8_t remaining; /* secondary entries still to come */
    uint8_t match; /* name equal so far */
    uint8_t flags;
    uint8_t name_length;
    uint8_t name_seen;
    uint16_t checksum; /* running */
    uint16_t expected; /* stored in the primary entry */
    uint16_t attributes;
    uint32_t first_cluster;
    uint64_t valid_size;
    uint64_t data_size;
};

static void exfat_set_sum(struct exfat_set *set, const uint8_t *entry, int primary)
{
    for (unsigned index = 0; index < 32; index++) {
        if (primary && (index == 2 || index == 3))
            continue;
        set->checksum = (uint16_t)(((set->checksum << 15) | (set->checksum >> 1)) + entry[index]);
    }
}

/*
 * Feed one 32-byte directory entry. Returns 1 when a complete, checksum-valid set whose name
 * equals `component` has just been seen (the result is in *set), -1 at the end-of-directory
 * marker, 0 to keep going.
 */
static int exfat_feed(struct exfat_set *set, const uint8_t *entry, const char *component,
                      size_t length)
{
    uint8_t type = entry[0];
    if (type == 0x00)
        return -1;
    if (!(type & 0x80)) { /* unused / deleted entry */
        set->stage = 0;
        return 0;
    }
    if (type == 0x85) {
        set->stage = 0;
        if (!entry[1] || entry[1] > EXFAT_SET_MAX_SECONDARY || entry[1] < 2)
            return 0;
        set->stage = 1;
        set->remaining = entry[1];
        set->match = 1;
        set->name_seen = 0;
        set->name_length = 0;
        set->checksum = 0;
        set->expected = exfat_le16(entry + 2);
        set->attributes = exfat_le16(entry + 4);
        exfat_set_sum(set, entry, 1);
        return 0;
    }
    if ((type & 0xc0) != 0xc0 || !set->stage) { /* some other primary entry, or stray secondary */
        set->stage = 0;
        return 0;
    }
    /* a secondary entry of the set being collected */
    exfat_set_sum(set, entry, 0);
    if (type == 0xc0 && set->stage == 1) {
        set->flags = entry[1];
        set->name_length = entry[3];
        set->valid_size = exfat_le64(entry + 8);
        set->first_cluster = exfat_le32(entry + 20);
        set->data_size = exfat_le64(entry + 24);
        if (!set->name_length || set->name_length != length)
            set->match = 0;
        set->stage = 2;
    } else if (type == 0xc1 && set->stage == 2) {
        for (unsigned unit = 0; unit < 15 && set->name_seen < set->name_length; unit++) {
            uint16_t value = exfat_le16(entry + 2 + unit * 2);
            if (set->match && !exfat_ascii_equal(value, (uint8_t)component[set->name_seen]))
                set->match = 0;
            set->name_seen++;
        }
    } else if (type < 0xe0) { /* unknown critical secondary: the set cannot be trusted */
        set->stage = 0;
        return 0;
    }
    if (--set->remaining)
        return 0;
    int complete = set->stage == 2 && set->name_seen == set->name_length &&
                   set->checksum == set->expected && set->match;
    set->stage = 0;
    return complete;
}

static int exfat_find_in_directory(struct openboot_exfat *fs, uint32_t first, int no_fat_chain,
                                   uint64_t size, int root, const char *component, size_t length,
                                   struct openboot_exfat_file *file)
{
    if (length > 255)
        return OPENBOOT_EXFAT_ERR_NOT_FOUND;
    struct exfat_set set;
    set.stage = 0;
    uint64_t clusters = root ? fs->cluster_count : (size + fs->cluster_size - 1) / fs->cluster_size;
    if (clusters > fs->cluster_count)
        clusters = fs->cluster_count;
    uint32_t chunk = fs->cluster_size < sizeof(fs->dir_buffer) ? fs->cluster_size
                                                                : (uint32_t)sizeof(fs->dir_buffer);
    for (uint64_t index = 0; index < clusters; index++) {
        uint32_t cluster;
        int result = exfat_cluster_at(fs, first, no_fat_chain, index, &cluster);
        if (result == EXFAT_CHAIN_END)
            break;
        if (result)
            return result;
        uint64_t base = exfat_cluster_offset(fs, cluster);
        for (uint32_t done = 0; done < fs->cluster_size; done += chunk) {
            if (fs->read(fs->context, base + done, fs->dir_buffer, chunk))
                return OPENBOOT_EXFAT_ERR_IO;
            for (uint32_t offset = 0; offset < chunk; offset += 32) {
                int state = exfat_feed(&set, fs->dir_buffer + offset, component, length);
                if (state < 0)
                    return OPENBOOT_EXFAT_ERR_NOT_FOUND;
                if (state == 0)
                    continue;
                if (set.valid_size > set.data_size)
                    return OPENBOOT_EXFAT_ERR_FORMAT;
                file->first_cluster = set.first_cluster;
                file->data_size = set.data_size;
                file->valid_size = set.valid_size;
                file->directory = (set.attributes & 0x10) != 0;
                file->no_fat_chain = (set.flags & 0x02) != 0;
                if (set.data_size) {
                    if (set.first_cluster < 2 || set.first_cluster >= fs->cluster_count + 2)
                        return OPENBOOT_EXFAT_ERR_FORMAT;
                    if (file->no_fat_chain &&
                        (set.data_size - 1) / fs->cluster_size >=
                            (uint64_t)fs->cluster_count + 2 - set.first_cluster)
                        return OPENBOOT_EXFAT_ERR_FORMAT;
                } else if (file->directory) {
                    return OPENBOOT_EXFAT_ERR_FORMAT;
                }
                return 0;
            }
        }
    }
    return OPENBOOT_EXFAT_ERR_NOT_FOUND;
}

int openboot_exfat_lookup(struct openboot_exfat *fs, const char *path,
                          struct openboot_exfat_file *file)
{
    if (!fs || !fs->read || !path || !file)
        return OPENBOOT_EXFAT_ERR_ARGUMENT;
    file->first_cluster = fs->root_cluster;
    file->data_size = 0;
    file->valid_size = 0;
    file->directory = 1;
    file->no_fat_chain = 0;
    int root = 1;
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
            return OPENBOOT_EXFAT_ERR_ARGUMENT;
        if (!file->directory)
            return OPENBOOT_EXFAT_ERR_NOT_FOUND;
        struct openboot_exfat_file parent = *file;
        int result = exfat_find_in_directory(fs, parent.first_cluster, parent.no_fat_chain,
                                             parent.data_size, root, component, length, file);
        if (result)
            return result;
        root = 0;
    }
    return 0;
}

int openboot_exfat_read(struct openboot_exfat *fs, const struct openboot_exfat_file *file,
                        uint64_t offset, void *buffer, size_t size)
{
    if (!fs || !fs->read || !file || (!buffer && size) || file->directory)
        return OPENBOOT_EXFAT_ERR_ARGUMENT;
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
        if (position >= file->valid_size) { /* beyond ValidDataLength: defined to read as zero */
            for (size_t index = 0; index < remaining; index++)
                output[total + index] = 0;
            total = size;
            break;
        }
        if (remaining > file->valid_size - position)
            remaining = file->valid_size - position;
        uint32_t cluster;
        uint64_t index = position / fs->cluster_size;
        int result = exfat_cluster_at(fs, file->first_cluster, file->no_fat_chain, index,
                                      &cluster);
        if (result == EXFAT_CHAIN_END)
            return OPENBOOT_EXFAT_ERR_FORMAT;
        if (result)
            return result;
        uint64_t within = position % fs->cluster_size;
        uint64_t run = fs->cluster_size - within;
        if (file->no_fat_chain) {
            uint64_t contiguous = ((uint64_t)fs->cluster_count + 2 - cluster) * fs->cluster_size;
            if (remaining > run)
                run = remaining < contiguous - within ? remaining : contiguous - within;
        } else {
            /* merge physically adjacent clusters into one device read */
            uint32_t current = cluster;
            while (run < remaining) {
                uint32_t next;
                result = exfat_fat_next(fs, current, &next);
                if (result == EXFAT_CHAIN_END)
                    break;
                if (result)
                    return result;
                if (next != current + 1)
                    break;
                current = next;
                index++;
                run += fs->cluster_size;
            }
            fs->chain_first = file->first_cluster;
            fs->chain_index = (uint32_t)index;
            fs->chain_cluster = current;
        }
        size_t chunk = run < remaining ? (size_t)run : (size_t)remaining;
        if (fs->read(fs->context, exfat_cluster_offset(fs, cluster) + within, output + total,
                     chunk))
            return OPENBOOT_EXFAT_ERR_IO;
        total += chunk;
    }
    return (int)total;
}

int openboot_exfat_volume_label(struct openboot_exfat *fs, char *output, size_t capacity)
{
    if (!fs || !fs->read || !output || capacity < 2)
        return OPENBOOT_EXFAT_ERR_ARGUMENT;
    uint32_t chunk = fs->cluster_size < sizeof(fs->dir_buffer) ? fs->cluster_size
                                                                : (uint32_t)sizeof(fs->dir_buffer);
    for (uint64_t index = 0; index < fs->cluster_count; index++) {
        uint32_t cluster;
        int result = exfat_cluster_at(fs, fs->root_cluster, 0, index, &cluster);
        if (result == EXFAT_CHAIN_END)
            break;
        if (result)
            return result;
        uint64_t base = exfat_cluster_offset(fs, cluster);
        for (uint32_t done = 0; done < fs->cluster_size; done += chunk) {
            if (fs->read(fs->context, base + done, fs->dir_buffer, chunk))
                return OPENBOOT_EXFAT_ERR_IO;
            for (uint32_t offset = 0; offset < chunk; offset += 32) {
                const uint8_t *entry = fs->dir_buffer + offset;
                if (!entry[0])
                    return OPENBOOT_EXFAT_ERR_NOT_FOUND;
                if (entry[0] != 0x83)
                    continue;
                uint32_t length = entry[1];
                if (length > 22)
                    return OPENBOOT_EXFAT_ERR_FORMAT;
                if (length > capacity - 1)
                    length = (uint32_t)capacity - 1;
                for (uint32_t unit = 0; unit < length; unit++) {
                    uint16_t value = exfat_le16(entry + 2 + unit * 2);
                    output[unit] = value >= 0x20 && value < 0x7f ? (char)value : '?';
                }
                output[length] = 0;
                return 0;
            }
        }
    }
    return OPENBOOT_EXFAT_ERR_NOT_FOUND;
}

#endif
