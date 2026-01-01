/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/*
 * Bounded read-only NTFS reader: mounts a volume, resolves a path, reads the unnamed $DATA
 * stream of a file. Written from the public NTFS on-disk format description.
 *
 *  - $MFT's own runlist is copied (bounded) at mount; every other file is reached by record
 *    number through it.
 *  - Directories are searched by a flat scan of $INDEX_ROOT plus every in-use $INDEX_ALLOCATION
 *    block (no B-tree descent, so no collation rules are needed).
 *  - Data runs are decoded lazily through a cursor, so a sequential read of a large fragmented
 *    file costs a decode step per run, not a walk from the start per call.
 *  - Every loop is bounded by validated geometry; malformed metadata ends in an error.
 *  - No function-pointer tables, no recursion, no big stack arrays: all scratch space is inside
 *    struct openboot_ntfs.
 */

#ifdef RAW_USB_HOST

#include "openboot_ntfs.h"

#ifndef OPENBOOT_HOST_TEST
#pragma clang section text=".boot_exec.openboot_ntfs"
#endif

#define NTFS_FILE_ROOT 5U
#define NTFS_REF_MASK 0x0000ffffffffffffULL
#define NTFS_HOLE UINT64_MAX /* LCN of a sparse run */
#define NTFS_NO_EXTENT 0xffffffffU
#define NTFS_MAX_CLUSTER 0x200000U /* 2 MiB, the largest cluster NTFS supports */
#define NTFS_MAX_NAME 255
#define NTFS_MAX_COMPONENTS 128
#define NTFS_MAX_INDEX_BLOCKS 0x100000ULL

#define NTFS_ATTR_LIST 0x20U
#define NTFS_ATTR_FILE_NAME 0x30U
#define NTFS_ATTR_DATA 0x80U
#define NTFS_ATTR_INDEX_ROOT 0x90U
#define NTFS_ATTR_INDEX_ALLOCATION 0xa0U
#define NTFS_ATTR_BITMAP 0xb0U
#define NTFS_ATTR_END 0xffffffffU

#define NTFS_FLAG_COMPRESSED 0x0001U
#define NTFS_FLAG_ENCRYPTED 0x4000U

static const uint16_t ntfs_i30[4] = {'$', 'I', '3', '0'};

static uint16_t ntfs_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t ntfs_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t ntfs_le64(const uint8_t *p)
{
    return (uint64_t)ntfs_le32(p) | ((uint64_t)ntfs_le32(p + 4) << 32);
}

static uint32_t ntfs_fold(uint32_t c)
{
    return c >= 'a' && c <= 'z' ? c - ('a' - 'A') : c;
}

/* UTF-16LE name of `chars` units against an ASCII query of the same length. Names with
 * any non-ASCII unit never match: only ASCII is case-folded. */
static int ntfs_name_equal(const uint8_t *name, uint32_t chars, const char *query,
                           size_t length)
{
    if (chars != length)
        return 0;
    for (uint32_t index = 0; index < chars; index++) {
        uint32_t unit = ntfs_le16(name + 2 * index);
        uint32_t wanted = (uint8_t)query[index];
        if (unit > 0x7f || wanted > 0x7f || ntfs_fold(unit) != ntfs_fold(wanted))
            return 0;
    }
    return 1;
}

/* ---- multi-sector (update sequence) protection ------------------------------------------ */

/* `size` is a multiple of 512: NTFS protects every 512-byte block, whatever the sector size. */
static int ntfs_fixups(uint8_t *data, uint32_t size, uint32_t offset, uint32_t count,
                       uint32_t minimum)
{
    if (count != size / 512 + 1 || offset < minimum || (offset & 1) || offset + count * 2 > 510)
        return OPENBOOT_NTFS_ERR_FORMAT;
    uint32_t sequence = ntfs_le16(data + offset);
    for (uint32_t index = 1; index < count; index++) {
        uint8_t *tail = data + index * 512 - 2;
        if (ntfs_le16(tail) != sequence)
            return OPENBOOT_NTFS_ERR_FORMAT;
        tail[0] = data[offset + index * 2];
        tail[1] = data[offset + index * 2 + 1];
    }
    return 0;
}

/* ---- MFT records ------------------------------------------------------------------------ */

/* Map a byte offset inside $MFT's data to the device through the copied runs. */
static int ntfs_map_mft(const struct openboot_ntfs *fs, uint64_t offset, uint64_t *device,
                        uint64_t *available)
{
    uint64_t vcn = offset >> fs->cluster_shift;
    uint64_t within = offset & (fs->cluster_size - 1);
    for (uint32_t index = 0; index < fs->mft_run_count; index++) {
        const struct openboot_ntfs_run *run = &fs->mft_runs[index];
        if (vcn < run->vcn || vcn - run->vcn >= run->length)
            continue;
        uint64_t into = vcn - run->vcn;
        *device = ((run->lcn + into) << fs->cluster_shift) + within;
        *available = ((run->length - into) << fs->cluster_shift) - within;
        return 0;
    }
    return OPENBOOT_NTFS_ERR_FORMAT;
}

/* Validate the record just read into fs->record and undo its fixups. */
static int ntfs_record_check(struct openboot_ntfs *fs, uint64_t number, uint64_t base)
{
    uint8_t *record = fs->record;
    if (record[0] != 'F' || record[1] != 'I' || record[2] != 'L' || record[3] != 'E')
        return OPENBOOT_NTFS_ERR_FORMAT;
    uint32_t usa_offset = ntfs_le16(record + 4);
    uint32_t usa_count = ntfs_le16(record + 6);
    if (ntfs_fixups(record, fs->record_size, usa_offset, usa_count, 0x2a))
        return OPENBOOT_NTFS_ERR_FORMAT;
    uint32_t first = ntfs_le16(record + 0x14);
    uint32_t flags = ntfs_le16(record + 0x16);
    uint32_t used = ntfs_le32(record + 0x18);
    uint32_t allocated = ntfs_le32(record + 0x1c);
    uint64_t reference = ntfs_le64(record + 0x20);
    if (!(flags & 1) || allocated > fs->record_size || used > allocated ||
        first < usa_offset + usa_count * 2 || (first & 7) || first + 4 > used)
        return OPENBOOT_NTFS_ERR_FORMAT;
    if (number == base ? reference != 0 : (reference & NTFS_REF_MASK) != base)
        return OPENBOOT_NTFS_ERR_FORMAT;
    fs->record_used = used;
    fs->record_number = number;
    fs->record_base = base;
    fs->record_valid = 1;
    return 0;
}

/* Load MFT record `number` (a base record when number == base, otherwise an extension record
 * of `base`) into fs->record. Remembers the last record, so repeated loads are free. */
static int ntfs_load_record(struct openboot_ntfs *fs, uint64_t number, uint64_t base)
{
    if (fs->record_valid && fs->record_number == number && fs->record_base == base)
        return 0;
    fs->record_valid = 0;
    if (number >= fs->mft_records)
        return OPENBOOT_NTFS_ERR_FORMAT;
    uint64_t offset = number * fs->record_size;
    uint32_t done = 0;
    while (done < fs->record_size) {
        uint64_t device, available;
        if (ntfs_map_mft(fs, offset + done, &device, &available))
            return OPENBOOT_NTFS_ERR_FORMAT;
        uint32_t chunk = fs->record_size - done;
        if (available < chunk)
            chunk = (uint32_t)available;
        if (fs->read(fs->context, device, fs->record + done, chunk))
            return OPENBOOT_NTFS_ERR_IO;
        done += chunk;
    }
    return ntfs_record_check(fs, number, base);
}

/* ---- attributes -------------------------------------------------------------------------- */

/* Advance *offset to the next attribute of fs->record (the first when *offset is 0), checking
 * its header against the record. 1 = found, 0 = end of attributes, negative = malformed. */
static int ntfs_attr_next(const struct openboot_ntfs *fs, uint32_t *offset)
{
    const uint8_t *record = fs->record;
    uint32_t used = fs->record_used;
    uint32_t at = *offset ? *offset + ntfs_le32(record + *offset + 4)
                          : ntfs_le16(record + 0x14);
    if (at > used || used - at < 4)
        return OPENBOOT_NTFS_ERR_FORMAT;
    if (ntfs_le32(record + at) == NTFS_ATTR_END)
        return 0;
    if (used - at < 0x18)
        return OPENBOOT_NTFS_ERR_FORMAT;
    uint32_t length = ntfs_le32(record + at + 4);
    uint32_t nonresident = record[at + 8];
    uint32_t name_length = record[at + 9];
    uint32_t name_offset = ntfs_le16(record + at + 10);
    uint32_t header = nonresident ? 0x40 : 0x18;
    if (length < header || (length & 7) || length > used - at || nonresident > 1)
        return OPENBOOT_NTFS_ERR_FORMAT;
    if (nonresident) {
        uint32_t pairs = ntfs_le16(record + at + 0x20);
        if (pairs < 0x40 || pairs > length)
            return OPENBOOT_NTFS_ERR_FORMAT;
    } else {
        uint32_t value_length = ntfs_le32(record + at + 0x10);
        uint32_t value_offset = ntfs_le16(record + at + 0x14);
        if (value_offset < 0x18 || value_offset > length || value_length > length - value_offset)
            return OPENBOOT_NTFS_ERR_FORMAT;
    }
    if (name_length && (name_offset < header || name_offset + name_length * 2 > length))
        return OPENBOOT_NTFS_ERR_FORMAT;
    *offset = at;
    return 1;
}

static int ntfs_attr_named(const struct openboot_ntfs *fs, uint32_t offset, uint32_t type,
                           const uint16_t *name, uint32_t name_length)
{
    const uint8_t *attribute = fs->record + offset;
    if (ntfs_le32(attribute) != type || attribute[9] != name_length)
        return 0;
    const uint8_t *text = attribute + ntfs_le16(attribute + 10);
    for (uint32_t index = 0; index < name_length; index++) {
        if (ntfs_fold(ntfs_le16(text + index * 2)) != ntfs_fold(name[index]))
            return 0;
    }
    return 1;
}

/* Find attribute type/name in fs->record. A non-resident attribute must start at `vcn`
 * (its extent); a resident one matches regardless. */
static int ntfs_attr_find(const struct openboot_ntfs *fs, uint32_t type, const uint16_t *name,
                          uint32_t name_length, uint64_t vcn, uint32_t *offset)
{
    uint32_t at = 0;
    for (;;) {
        int result = ntfs_attr_next(fs, &at);
        if (result < 0)
            return result;
        if (!result)
            return OPENBOOT_NTFS_ERR_NOT_FOUND;
        if (!ntfs_attr_named(fs, at, type, name, name_length))
            continue;
        if (fs->record[at + 8] && ntfs_le64(fs->record + at + 0x10) != vcn)
            continue;
        *offset = at;
        return 0;
    }
}

/* ---- data runs ---------------------------------------------------------------------------- */

/* Decode the mapping pair at data[*position] (the list ends at `end`). Returns 1 with a run
 * (lcn == NTFS_HOLE for a sparse run), 0 at the end of the list, negative on malformed data.
 * Real runs must lie inside the volume; zero-length runs are rejected. */
static int ntfs_decode_run(const struct openboot_ntfs *fs, const uint8_t *data,
                           uint32_t *position, uint32_t end, uint64_t *previous,
                           uint64_t *length, uint64_t *lcn)
{
    if (*position >= end || !data[*position])
        return 0;
    uint32_t header = data[*position];
    uint32_t length_size = header & 0x0f;
    uint32_t offset_size = header >> 4;
    if (!length_size || length_size > 8 || offset_size > 8 ||
        end - *position - 1 < length_size + offset_size)
        return OPENBOOT_NTFS_ERR_FORMAT;
    const uint8_t *field = data + *position + 1;
    uint64_t count = 0;
    for (uint32_t index = 0; index < length_size; index++)
        count |= (uint64_t)field[index] << (8 * index);
    if (!count || count > (UINT64_MAX >> fs->cluster_shift))
        return OPENBOOT_NTFS_ERR_FORMAT;
    field += length_size;
    if (!offset_size) {
        *lcn = NTFS_HOLE;
    } else {
        uint64_t raw = 0;
        for (uint32_t index = 0; index < offset_size; index++)
            raw |= (uint64_t)field[index] << (8 * index);
        int negative = (field[offset_size - 1] & 0x80) != 0;
        if (negative && offset_size < 8)
            raw |= UINT64_MAX << (8 * offset_size);
        uint64_t absolute;
        if (negative) {
            uint64_t magnitude = ~raw + 1;
            if (magnitude > *previous)
                return OPENBOOT_NTFS_ERR_FORMAT;
            absolute = *previous - magnitude;
        } else {
            if (raw > UINT64_MAX - *previous)
                return OPENBOOT_NTFS_ERR_FORMAT;
            absolute = *previous + raw;
        }
        if (absolute >= fs->total_clusters || count > fs->total_clusters - absolute)
            return OPENBOOT_NTFS_ERR_FORMAT;
        *previous = absolute;
        *lcn = absolute;
    }
    *length = count;
    *position += 1 + length_size + offset_size;
    return 1;
}

/* Point the cursor of `stream` at the start of its extent number `extent`. */
static int ntfs_cursor_start(struct openboot_ntfs *fs, struct openboot_ntfs_stream *stream,
                             uint32_t extent)
{
    stream->cursor_extent = NTFS_NO_EXTENT;
    stream->run_length = 0;
    uint64_t record = stream->extent_record[extent];
    int result = ntfs_load_record(fs, record, stream->base);
    if (result)
        return result;
    uint32_t offset;
    result = ntfs_attr_find(fs, stream->type, stream->name, stream->name_length,
                            stream->extent_vcn[extent], &offset);
    if (result)
        return result == OPENBOOT_NTFS_ERR_NOT_FOUND ? OPENBOOT_NTFS_ERR_FORMAT : result;
    const uint8_t *attribute = fs->record + offset;
    if (!attribute[8])
        return OPENBOOT_NTFS_ERR_FORMAT;
    uint64_t end_vcn = ntfs_le64(attribute + 0x18) + 1; /* highest_vcn is -1 when empty */
    if (end_vcn < stream->extent_vcn[extent] || end_vcn > (UINT64_MAX >> fs->cluster_shift))
        return OPENBOOT_NTFS_ERR_FORMAT;
    stream->cursor_offset = offset + ntfs_le16(attribute + 0x20);
    stream->cursor_end = offset + ntfs_le32(attribute + 4);
    stream->cursor_record = record;
    stream->cursor_end_vcn = end_vcn;
    stream->run_vcn = stream->extent_vcn[extent];
    stream->prev_lcn = 0;
    stream->cursor_extent = extent;
    return 0;
}

static void ntfs_run_result(const struct openboot_ntfs_stream *stream, uint64_t vcn,
                            uint64_t *lcn, uint64_t *remaining)
{
    *lcn = stream->run_lcn == NTFS_HOLE ? NTFS_HOLE : stream->run_lcn + (vcn - stream->run_vcn);
    *remaining = stream->run_vcn + stream->run_length - vcn;
}

/* Find the run holding cluster `vcn` of a non-resident stream. Forward movement inside one
 * extent continues from the cursor; anything else restarts at the extent that contains vcn. */
static int ntfs_stream_locate(struct openboot_ntfs *fs, struct openboot_ntfs_stream *stream,
                              uint64_t vcn, uint64_t *lcn, uint64_t *remaining)
{
    if (stream->run_length && vcn >= stream->run_vcn &&
        vcn - stream->run_vcn < stream->run_length) {
        ntfs_run_result(stream, vcn, lcn, remaining);
        return 0;
    }
    uint32_t extent = 0;
    for (uint32_t index = 1; index < stream->extent_count; index++) {
        if (stream->extent_vcn[index] > vcn)
            break;
        extent = index;
    }
    int result = 0;
    if (stream->cursor_extent != extent || vcn < stream->run_vcn)
        result = ntfs_cursor_start(fs, stream, extent);
    while (!result) {
        uint64_t next = stream->run_vcn + stream->run_length;
        result = ntfs_load_record(fs, stream->cursor_record, stream->base);
        if (result)
            break;
        if (stream->cursor_end > fs->record_used) {
            result = OPENBOOT_NTFS_ERR_FORMAT;
            break;
        }
        uint64_t length, run_lcn;
        int decoded = ntfs_decode_run(fs, fs->record, &stream->cursor_offset, stream->cursor_end,
                                      &stream->prev_lcn, &length, &run_lcn);
        if (decoded < 0) {
            result = decoded;
            break;
        }
        if (!decoded || next > stream->cursor_end_vcn ||
            length > stream->cursor_end_vcn - next) {
            result = OPENBOOT_NTFS_ERR_FORMAT; /* runs end before the data does */
            break;
        }
        stream->run_vcn = next;
        stream->run_length = length;
        stream->run_lcn = run_lcn;
        if (vcn - next < length) {
            ntfs_run_result(stream, vcn, lcn, remaining);
            return 0;
        }
    }
    stream->cursor_extent = NTFS_NO_EXTENT;
    stream->run_length = 0;
    return result;
}

/* ---- attribute streams --------------------------------------------------------------------- */

/* Fill the extent table of `stream` from the resident $ATTRIBUTE_LIST at `list` in fs->record:
 * one (starting VCN, MFT record) pair per list entry of the stream's type and name. */
static int ntfs_collect_extents(const struct openboot_ntfs *fs,
                                struct openboot_ntfs_stream *stream, uint32_t list)
{
    const uint8_t *attribute = fs->record + list;
    if (attribute[8])
        return OPENBOOT_NTFS_ERR_UNSUPPORTED; /* non-resident list */
    const uint8_t *value = attribute + ntfs_le16(attribute + 0x14);
    uint32_t length = ntfs_le32(attribute + 0x10);
    uint32_t position = 0;
    stream->extent_count = 0;
    while (length - position >= 0x1a) {
        const uint8_t *entry = value + position;
        uint32_t entry_length = ntfs_le16(entry + 4);
        uint32_t name_length = entry[6];
        uint32_t name_offset = entry[7];
        if (entry_length < 0x1a || entry_length > length - position ||
            (name_length && (name_offset < 0x1a || name_offset + name_length * 2 > entry_length)))
            return OPENBOOT_NTFS_ERR_FORMAT;
        int match = ntfs_le32(entry) == stream->type && name_length == stream->name_length;
        for (uint32_t index = 0; match && index < name_length; index++)
            match = ntfs_fold(ntfs_le16(entry + name_offset + index * 2)) ==
                    ntfs_fold(stream->name[index]);
        if (match) {
            uint64_t vcn = ntfs_le64(entry + 8);
            uint32_t count = stream->extent_count;
            if (count ? vcn <= stream->extent_vcn[count - 1] : vcn != 0)
                return OPENBOOT_NTFS_ERR_FORMAT; /* extents must ascend from VCN 0 */
            if (count == OPENBOOT_NTFS_EXTENTS)
                return OPENBOOT_NTFS_ERR_UNSUPPORTED; /* too fragmented for the bounded table */
            stream->extent_vcn[count] = vcn;
            stream->extent_record[count] = ntfs_le64(entry + 0x10) & NTFS_REF_MASK;
            stream->extent_count = count + 1;
        }
        position += entry_length;
    }
    return 0;
}

/* Open attribute type/name of base record `base` (resident or not). NOT_FOUND when absent.
 * A non-resident attribute whose runlist continues in extension records is described by the
 * base record's resident $ATTRIBUTE_LIST; anything fancier (non-resident list, more extents
 * than the table holds) is UNSUPPORTED. */
static int ntfs_stream_open(struct openboot_ntfs *fs, struct openboot_ntfs_stream *stream,
                            uint64_t base, uint32_t type, const uint16_t *name,
                            uint32_t name_length)
{
    stream->open = 0;
    if (name_length > 4)
        return OPENBOOT_NTFS_ERR_ARGUMENT;
    int result = ntfs_load_record(fs, base, base);
    if (result)
        return result;
    stream->type = type;
    stream->base = base;
    stream->name_length = (uint8_t)name_length;
    for (uint32_t index = 0; index < name_length; index++)
        stream->name[index] = name[index];
    stream->extent_count = 0;
    stream->cursor_extent = NTFS_NO_EXTENT;
    stream->run_length = 0;

    uint32_t at = 0, found = 0, list = 0;
    int have_found = 0, have_list = 0;
    while ((result = ntfs_attr_next(fs, &at)) > 0) {
        if (ntfs_le32(fs->record + at) == NTFS_ATTR_LIST && !fs->record[at + 9]) {
            have_list = 1;
            list = at;
        } else if (!have_found && ntfs_attr_named(fs, at, type, name, name_length)) {
            have_found = 1;
            found = at;
        }
    }
    if (result < 0)
        return result;
    if (have_found && !fs->record[found + 8]) {
        stream->extent_count = 1;
        stream->extent_vcn[0] = 0;
        stream->extent_record[0] = base;
    } else if (have_list) {
        result = ntfs_collect_extents(fs, stream, list);
        if (result)
            return result;
    }
    if (!stream->extent_count) {
        if (!have_found)
            return OPENBOOT_NTFS_ERR_NOT_FOUND;
        stream->extent_count = 1;
        stream->extent_vcn[0] = 0;
        stream->extent_record[0] = base;
    }

    /* the first extent carries the sizes (and a resident attribute is only ever in one) */
    result = ntfs_load_record(fs, stream->extent_record[0], base);
    if (result)
        return result;
    uint32_t offset;
    result = ntfs_attr_find(fs, type, name, name_length, 0, &offset);
    if (result)
        return result == OPENBOOT_NTFS_ERR_NOT_FOUND ? OPENBOOT_NTFS_ERR_FORMAT : result;
    const uint8_t *attribute = fs->record + offset;
    if (ntfs_le16(attribute + 0x0c) & (NTFS_FLAG_COMPRESSED | NTFS_FLAG_ENCRYPTED))
        return OPENBOOT_NTFS_ERR_UNSUPPORTED;
    if (!attribute[8]) {
        if (stream->extent_count != 1)
            return OPENBOOT_NTFS_ERR_FORMAT;
        stream->resident = 1;
        stream->record = stream->extent_record[0];
        stream->value_offset = offset + ntfs_le16(attribute + 0x14);
        stream->size = ntfs_le32(attribute + 0x10);
        stream->allocated_size = stream->initialized_size = stream->size;
        stream->open = 1;
        return 0;
    }
    stream->resident = 0;
    uint64_t end_vcn = ntfs_le64(attribute + 0x18) + 1;
    uint64_t allocated = ntfs_le64(attribute + 0x28);
    uint64_t size = ntfs_le64(attribute + 0x30);
    uint64_t initialized = ntfs_le64(attribute + 0x38);
    if (end_vcn > (UINT64_MAX >> fs->cluster_shift) || size > allocated)
        return OPENBOOT_NTFS_ERR_FORMAT;
    if (initialized > size)
        initialized = size;
    if (stream->extent_count == 1) {
        /* a lone extent must hold every cluster: nothing else could describe the rest */
        uint64_t needed = (allocated >> fs->cluster_shift) +
                          ((allocated & (fs->cluster_size - 1)) != 0);
        if (end_vcn < needed)
            return OPENBOOT_NTFS_ERR_FORMAT;
    }
    stream->allocated_size = allocated;
    stream->size = size;
    stream->initialized_size = initialized;
    stream->open = 1;
    return 0;
}

/* Read `size` bytes at `offset` of an open stream (the caller keeps offset+size <= size).
 * Bytes past the initialized size and sparse runs read as zero. */
static int ntfs_stream_read(struct openboot_ntfs *fs, struct openboot_ntfs_stream *stream,
                            uint64_t offset, uint8_t *output, size_t size)
{
    if (offset > stream->size || (uint64_t)size > stream->size - offset)
        return OPENBOOT_NTFS_ERR_ARGUMENT;
    if (stream->resident) {
        int result = ntfs_load_record(fs, stream->record, stream->base);
        if (result)
            return result;
        if (stream->value_offset > fs->record_used ||
            stream->size > fs->record_used - stream->value_offset)
            return OPENBOOT_NTFS_ERR_FORMAT;
        __builtin_memcpy(output, fs->record + stream->value_offset + offset, size);
        return 0;
    }
    size_t done = 0;
    while (done < size) {
        uint64_t position = offset + done;
        size_t want = size - done;
        if (position >= stream->initialized_size) {
            __builtin_memset(output + done, 0, want);
            break;
        }
        if ((uint64_t)want > stream->initialized_size - position)
            want = (size_t)(stream->initialized_size - position);
        uint64_t lcn, remaining;
        int result = ntfs_stream_locate(fs, stream, position >> fs->cluster_shift, &lcn,
                                        &remaining);
        if (result)
            return result;
        uint64_t within = position & (fs->cluster_size - 1);
        uint64_t span = (remaining << fs->cluster_shift) - within;
        size_t chunk = (uint64_t)want < span ? want : (size_t)span;
        if (lcn == NTFS_HOLE) {
            __builtin_memset(output + done, 0, chunk);
        } else if (fs->read(fs->context, (lcn << fs->cluster_shift) + within, output + done,
                            chunk)) {
            return OPENBOOT_NTFS_ERR_IO;
        }
        done += chunk;
    }
    return 0;
}

/* ---- mount ---------------------------------------------------------------------------------- */

/* Boot-sector size encoding: positive = clusters, negative = 2^-n bytes. */
static int ntfs_decode_size(int value, uint32_t cluster_size, uint32_t *size)
{
    if (value > 0) {
        *size = cluster_size * (uint32_t)value;
        return 0;
    }
    if (value < -16 || !value)
        return OPENBOOT_NTFS_ERR_FORMAT;
    *size = 1U << -value;
    return 0;
}

static int ntfs_power_of_two(uint32_t value)
{
    return value && !(value & (value - 1));
}

/* Read $MFT's record 0 straight from the boot-sector LCN and copy its $DATA runlist. */
static int ntfs_mount_mft(struct openboot_ntfs *fs, uint64_t offset)
{
    if (fs->read(fs->context, offset, fs->record, fs->record_size))
        return OPENBOOT_NTFS_ERR_IO;
    int result = ntfs_record_check(fs, 0, 0);
    if (result)
        return result;
    uint32_t at;
    result = ntfs_attr_find(fs, NTFS_ATTR_DATA, 0, 0, 0, &at);
    if (result)
        return result == OPENBOOT_NTFS_ERR_NOT_FOUND ? OPENBOOT_NTFS_ERR_FORMAT : result;
    const uint8_t *attribute = fs->record + at;
    if (!attribute[8] || (ntfs_le16(attribute + 0x0c) & (NTFS_FLAG_COMPRESSED | NTFS_FLAG_ENCRYPTED)))
        return OPENBOOT_NTFS_ERR_FORMAT;
    uint64_t end_vcn = ntfs_le64(attribute + 0x18) + 1;
    uint64_t allocated = ntfs_le64(attribute + 0x28);
    uint64_t size = ntfs_le64(attribute + 0x30);
    if (end_vcn > (UINT64_MAX >> fs->cluster_shift) || size > allocated ||
        size < (uint64_t)6 * fs->record_size)
        return OPENBOOT_NTFS_ERR_FORMAT;
    uint32_t position = at + ntfs_le16(attribute + 0x20);
    uint32_t end = at + ntfs_le32(attribute + 4);
    uint64_t vcn = 0, previous = 0, length, lcn;
    fs->mft_run_count = 0;
    while ((result = ntfs_decode_run(fs, fs->record, &position, end, &previous, &length,
                                     &lcn)) > 0) {
        if (lcn == NTFS_HOLE || length > end_vcn - vcn)
            return OPENBOOT_NTFS_ERR_FORMAT;
        if (fs->mft_run_count == OPENBOOT_NTFS_MFT_RUNS)
            return OPENBOOT_NTFS_ERR_UNSUPPORTED; /* too fragmented for the bounded copy */
        struct openboot_ntfs_run *run = &fs->mft_runs[fs->mft_run_count++];
        run->vcn = vcn;
        run->length = length;
        run->lcn = lcn;
        vcn += length;
    }
    if (result < 0)
        return result;
    uint64_t needed = (size >> fs->cluster_shift) + ((size & (fs->cluster_size - 1)) != 0);
    if (vcn < needed)
        return OPENBOOT_NTFS_ERR_UNSUPPORTED; /* the rest of $MFT is in extension records */
    fs->mft_size = size;
    fs->mft_records = size / fs->record_size;
    return 0;
}

int openboot_ntfs_mount(struct openboot_ntfs *fs, void *context, openboot_ntfs_read_fn read)
{
    if (!fs || !read)
        return OPENBOOT_NTFS_ERR_ARGUMENT;
    __builtin_memset(fs, 0, sizeof(*fs));
    fs->context = context;
    uint8_t *boot = fs->record;
    if (read(context, 0, boot, 512))
        return OPENBOOT_NTFS_ERR_IO;
    if (__builtin_memcmp(boot + 3, "NTFS    ", 8) || boot[510] != 0x55 || boot[511] != 0xaa)
        return OPENBOOT_NTFS_ERR_FORMAT;

    uint32_t bytes_per_sector = ntfs_le16(boot + 11);
    uint32_t sectors_raw = boot[13];
    uint64_t total_sectors = ntfs_le64(boot + 0x28);
    uint64_t mft_lcn = ntfs_le64(boot + 0x30);
    int record_value = (int8_t)boot[0x40];
    int index_value = (int8_t)boot[0x44];
    if ((bytes_per_sector != 512 && bytes_per_sector != 1024 && bytes_per_sector != 2048 &&
         bytes_per_sector != 4096) ||
        !sectors_raw)
        return OPENBOOT_NTFS_ERR_FORMAT;
    uint32_t sectors_per_cluster;
    if (sectors_raw <= 0x80) {
        if (!ntfs_power_of_two(sectors_raw))
            return OPENBOOT_NTFS_ERR_FORMAT;
        sectors_per_cluster = sectors_raw;
    } else {
        uint32_t shift = 256 - sectors_raw; /* 2^shift sectors */
        if (shift > 12)
            return OPENBOOT_NTFS_ERR_FORMAT;
        sectors_per_cluster = 1U << shift;
    }
    uint32_t cluster_size = bytes_per_sector * sectors_per_cluster;
    if (cluster_size > NTFS_MAX_CLUSTER)
        return OPENBOOT_NTFS_ERR_FORMAT;
    if (!total_sectors || total_sectors > UINT64_MAX / bytes_per_sector - 1)
        return OPENBOOT_NTFS_ERR_FORMAT;
    /* total_sectors does not count the backup boot sector in the last cluster */
    uint64_t total_clusters = (total_sectors + 1) / sectors_per_cluster;
    if (!total_clusters || mft_lcn >= total_clusters)
        return OPENBOOT_NTFS_ERR_FORMAT;

    uint32_t record_size, index_size;
    if (ntfs_decode_size(record_value, cluster_size, &record_size) ||
        ntfs_decode_size(index_value, cluster_size, &index_size))
        return OPENBOOT_NTFS_ERR_FORMAT;
    if (record_size != 1024 && record_size != 4096)
        return ntfs_power_of_two(record_size) && record_size >= 512 && record_size <= 65536
                   ? OPENBOOT_NTFS_ERR_UNSUPPORTED
                   : OPENBOOT_NTFS_ERR_FORMAT;
    if (!ntfs_power_of_two(index_size) || index_size < 512)
        return OPENBOOT_NTFS_ERR_FORMAT;
    if (index_size > 4096)
        return OPENBOOT_NTFS_ERR_UNSUPPORTED;

    fs->bytes_per_sector = bytes_per_sector;
    fs->cluster_size = cluster_size;
    fs->cluster_shift = 0;
    while ((1U << fs->cluster_shift) < cluster_size)
        fs->cluster_shift++;
    fs->record_size = record_size;
    fs->index_size = index_size;
    fs->total_clusters = total_clusters;
    fs->read = read;
    uint64_t mft_offset = mft_lcn << fs->cluster_shift;
    int result = 0;
    if (mft_offset + record_size > (total_sectors + 1) * bytes_per_sector)
        result = OPENBOOT_NTFS_ERR_FORMAT;
    if (!result)
        result = ntfs_mount_mft(fs, mft_offset);
    if (!result) {
        fs->record_valid = 0;
        result = ntfs_load_record(fs, NTFS_FILE_ROOT, NTFS_FILE_ROOT);
    }
    if (!result && !(fs->record[0x16] & 2))
        result = OPENBOOT_NTFS_ERR_FORMAT; /* record 5 must be the root directory */
    if (result)
        fs->read = 0;
    return result;
}

/* ---- directories ------------------------------------------------------------------------------ */

/* Scan the index entries node[start, end) for a $FILE_NAME equal to `name`. 1 = found
 * (*reference is the 48-bit MFT record number), 0 = not here, negative = malformed. */
static int ntfs_scan_entries(const uint8_t *node, uint32_t start, uint32_t end,
                             const char *name, size_t length, uint64_t *reference)
{
    uint32_t position = start;
    while (position < end) {
        if (end - position < 0x10)
            return OPENBOOT_NTFS_ERR_FORMAT;
        const uint8_t *entry = node + position;
        uint32_t entry_length = ntfs_le16(entry + 8);
        uint32_t key_length = ntfs_le16(entry + 10);
        uint32_t flags = ntfs_le16(entry + 12);
        if (entry_length < 0x10 || (entry_length & 7) || entry_length > end - position)
            return OPENBOOT_NTFS_ERR_FORMAT;
        if (key_length) { /* the last entry of a node has no key */
            if (key_length < 0x42 || key_length > entry_length - 0x10)
                return OPENBOOT_NTFS_ERR_FORMAT;
            const uint8_t *key = entry + 0x10;
            uint32_t chars = key[0x40];
            if (0x42 + chars * 2 > key_length)
                return OPENBOOT_NTFS_ERR_FORMAT;
            if (ntfs_name_equal(key + 0x42, chars, name, length)) {
                *reference = ntfs_le64(entry) & NTFS_REF_MASK;
                return 1;
            }
        }
        if (flags & 2)
            break;
        position += entry_length;
    }
    return 0;
}

/* Is index block number `block` marked in use by the directory's $BITMAP? The bitmap is read
 * through a small window so a long directory costs one device read per 512 blocks. */
static int ntfs_block_in_use(struct openboot_ntfs *fs, uint64_t block)
{
    struct openboot_ntfs_stream *bitmap = &fs->index_bitmap;
    uint64_t byte = block >> 3;
    if (byte >= bitmap->size)
        return 0;
    if (!fs->bitmap_valid || byte < fs->bitmap_base ||
        byte - fs->bitmap_base >= fs->bitmap_length) {
        uint64_t base = byte & ~(uint64_t)(OPENBOOT_NTFS_BITMAP_WINDOW - 1);
        uint64_t length = bitmap->size - base;
        if (length > OPENBOOT_NTFS_BITMAP_WINDOW)
            length = OPENBOOT_NTFS_BITMAP_WINDOW;
        fs->bitmap_valid = 0;
        int result = ntfs_stream_read(fs, bitmap, base, fs->bitmap, (size_t)length);
        if (result)
            return result;
        fs->bitmap_base = base;
        fs->bitmap_length = (uint32_t)length;
        fs->bitmap_valid = 1;
    }
    return (fs->bitmap[byte - fs->bitmap_base] >> (block & 7)) & 1;
}

/* Find `name` in directory record `dir`: $INDEX_ROOT first, then every in-use index block. */
static int ntfs_dir_find(struct openboot_ntfs *fs, uint64_t dir, const char *name,
                         size_t length, uint64_t *child)
{
    int result = ntfs_load_record(fs, dir, dir);
    if (result)
        return result;
    if (!(fs->record[0x16] & 2))
        return OPENBOOT_NTFS_ERR_NOT_FOUND;

    int has_blocks = 1;
    result = ntfs_stream_open(fs, &fs->index_alloc, dir, NTFS_ATTR_INDEX_ALLOCATION, ntfs_i30, 4);
    if (result == OPENBOOT_NTFS_ERR_NOT_FOUND)
        has_blocks = 0;
    else if (result)
        return result;
    if (has_blocks && fs->index_alloc.resident)
        return OPENBOOT_NTFS_ERR_FORMAT;

    result = ntfs_load_record(fs, dir, dir);
    if (result)
        return result;
    uint32_t at;
    result = ntfs_attr_find(fs, NTFS_ATTR_INDEX_ROOT, ntfs_i30, 4, 0, &at);
    if (result)
        return result == OPENBOOT_NTFS_ERR_NOT_FOUND ? OPENBOOT_NTFS_ERR_FORMAT : result;
    const uint8_t *attribute = fs->record + at;
    if (attribute[8])
        return OPENBOOT_NTFS_ERR_FORMAT;
    const uint8_t *root = attribute + ntfs_le16(attribute + 0x14);
    uint32_t root_length = ntfs_le32(attribute + 0x10);
    if (root_length < 0x20 || ntfs_le32(root) != NTFS_ATTR_FILE_NAME)
        return OPENBOOT_NTFS_ERR_FORMAT;
    uint32_t block_size = ntfs_le32(root + 8);
    uint32_t entries = ntfs_le32(root + 0x10);
    uint32_t total = ntfs_le32(root + 0x14);
    if (entries < 0x10 || (entries & 7) || total < entries || total > root_length - 0x10)
        return OPENBOOT_NTFS_ERR_FORMAT;
    result = ntfs_scan_entries(root, 0x10 + entries, 0x10 + total, name, length, child);
    if (result)
        return result > 0 ? 0 : result;
    if (!has_blocks)
        return OPENBOOT_NTFS_ERR_NOT_FOUND;

    if (!ntfs_power_of_two(block_size) || block_size < 512)
        return OPENBOOT_NTFS_ERR_FORMAT;
    if (block_size > OPENBOOT_NTFS_BUFFER)
        return OPENBOOT_NTFS_ERR_UNSUPPORTED;
    result = ntfs_stream_open(fs, &fs->index_bitmap, dir, NTFS_ATTR_BITMAP, ntfs_i30, 4);
    if (result)
        return result == OPENBOOT_NTFS_ERR_NOT_FOUND ? OPENBOOT_NTFS_ERR_FORMAT : result;
    fs->bitmap_valid = 0;
    uint64_t blocks = fs->index_alloc.size / block_size;
    if (blocks > fs->index_bitmap.size * 8)
        blocks = fs->index_bitmap.size * 8; /* a block without a bitmap bit is not in use */
    if (blocks > NTFS_MAX_INDEX_BLOCKS)
        return OPENBOOT_NTFS_ERR_FORMAT;
    for (uint64_t block = 0; block < blocks; block++) {
        result = ntfs_block_in_use(fs, block);
        if (result < 0)
            return result;
        if (!result)
            continue;
        uint8_t *data = fs->index_block;
        result = ntfs_stream_read(fs, &fs->index_alloc, block * block_size, data, block_size);
        if (result)
            return result;
        if (data[0] != 'I' || data[1] != 'N' || data[2] != 'D' || data[3] != 'X')
            return OPENBOOT_NTFS_ERR_FORMAT;
        if (ntfs_fixups(data, block_size, ntfs_le16(data + 4), ntfs_le16(data + 6), 0x28))
            return OPENBOOT_NTFS_ERR_FORMAT;
        entries = ntfs_le32(data + 0x18);
        total = ntfs_le32(data + 0x1c);
        if (entries < 0x10 || (entries & 7) || total < entries || total > block_size - 0x18)
            return OPENBOOT_NTFS_ERR_FORMAT;
        result = ntfs_scan_entries(data, 0x18 + entries, 0x18 + total, name, length, child);
        if (result)
            return result > 0 ? 0 : result;
    }
    return OPENBOOT_NTFS_ERR_NOT_FOUND;
}

/* ---- files ------------------------------------------------------------------------------------- */

/* Make fs->file the unnamed $DATA of base record `number` (cached by record number). */
static int ntfs_open_file(struct openboot_ntfs *fs, uint64_t number)
{
    if (fs->file.open && fs->file.base == number)
        return 0;
    fs->file.open = 0;
    int result = ntfs_load_record(fs, number, number);
    if (result)
        return result;
    if (fs->record[0x16] & 2)
        return OPENBOOT_NTFS_ERR_ARGUMENT;
    result = ntfs_stream_open(fs, &fs->file, number, NTFS_ATTR_DATA, 0, 0);
    if (result == OPENBOOT_NTFS_ERR_NOT_FOUND) {
        /* no unnamed $DATA at all: an empty file */
        fs->file.base = number;
        fs->file.type = NTFS_ATTR_DATA;
        fs->file.name_length = 0;
        fs->file.resident = 1;
        fs->file.record = number;
        fs->file.value_offset = 0;
        fs->file.size = fs->file.allocated_size = fs->file.initialized_size = 0;
        fs->file.extent_count = 1;
        fs->file.cursor_extent = NTFS_NO_EXTENT;
        fs->file.run_length = 0;
        fs->file.open = 1;
        return 0;
    }
    return result;
}

int openboot_ntfs_lookup(struct openboot_ntfs *fs, const char *path,
                         struct openboot_ntfs_file *file)
{
    if (!fs || !fs->read || !path || !file)
        return OPENBOOT_NTFS_ERR_ARGUMENT;
    uint64_t current = NTFS_FILE_ROOT;
    int directory = 1;
    uint32_t components = 0;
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
            return OPENBOOT_NTFS_ERR_ARGUMENT;
        if (++components > NTFS_MAX_COMPONENTS)
            return OPENBOOT_NTFS_ERR_ARGUMENT;
        if (!directory || length > NTFS_MAX_NAME)
            return OPENBOOT_NTFS_ERR_NOT_FOUND;
        uint64_t child;
        int result = ntfs_dir_find(fs, current, component, length, &child);
        if (result)
            return result;
        result = ntfs_load_record(fs, child, child);
        if (result)
            return result;
        current = child;
        directory = (fs->record[0x16] & 2) != 0;
    }
    uint64_t data_size = 0;
    if (!directory) {
        int result = ntfs_open_file(fs, current);
        if (result)
            return result;
        data_size = fs->file.size;
    }
    file->data_size = data_size;
    file->directory = (uint8_t)directory;
    file->mft_number = current;
    return 0;
}

int openboot_ntfs_read(struct openboot_ntfs *fs, const struct openboot_ntfs_file *file,
                       uint64_t offset, void *buffer, size_t size)
{
    if (!fs || !fs->read || !file || (!buffer && size) || file->directory)
        return OPENBOOT_NTFS_ERR_ARGUMENT;
    if (!size)
        return 0;
    int result = ntfs_open_file(fs, file->mft_number);
    if (result)
        return result;
    uint64_t data_size = fs->file.size;
    if (offset >= data_size)
        return 0;
    if ((uint64_t)size > data_size - offset)
        size = (size_t)(data_size - offset);
    if (size > 0x7fffffff)
        size = 0x7fffffff; /* documented short read: public result is signed int */
    result = ntfs_stream_read(fs, &fs->file, offset, buffer, size);
    return result ? result : (int)size;
}

int openboot_ntfs_volume_label(struct openboot_ntfs *fs, char *output, size_t capacity)
{
    if (!fs || !fs->read || !output || capacity < 2)
        return OPENBOOT_NTFS_ERR_ARGUMENT;
    int result = ntfs_load_record(fs, 3, 3);
    if (result)
        return result;
    uint32_t offset;
    result = ntfs_attr_find(fs, 0x60, NULL, 0, 0, &offset);
    if (result)
        return result;
    const uint8_t *attribute = fs->record + offset;
    if (attribute[8])
        return OPENBOOT_NTFS_ERR_UNSUPPORTED;
    uint32_t length = ntfs_le32(attribute + 0x10);
    uint32_t value_offset = ntfs_le16(attribute + 0x14);
    const uint8_t *value = attribute + value_offset;
    if ((length & 1) || length / 2 > capacity - 1)
        length = (uint32_t)(capacity - 1) * 2;
    for (uint32_t index = 0; index < length / 2; index++) {
        uint16_t unit = ntfs_le16(value + index * 2);
        output[index] = unit >= 0x20 && unit < 0x7f ? (char)unit : '?';
    }
    output[length / 2] = 0;
    return 0;
}

#endif
