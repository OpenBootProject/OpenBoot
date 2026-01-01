/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef OPENBOOT_NTFS_H
#define OPENBOOT_NTFS_H

#include <stddef.h>
#include <stdint.h>

#define OPENBOOT_NTFS_ERR_IO (-1)
#define OPENBOOT_NTFS_ERR_FORMAT (-2)
#define OPENBOOT_NTFS_ERR_NOT_FOUND (-3)
#define OPENBOOT_NTFS_ERR_UNSUPPORTED (-4)
#define OPENBOOT_NTFS_ERR_ARGUMENT (-5)

/* Fixed bounds of the reader state (all of it lives in the static struct below). */
/* Table sizes; the host tests build with tiny values to reach the "too fragmented" paths. */
#ifndef OPENBOOT_NTFS_MFT_RUNS
#define OPENBOOT_NTFS_MFT_RUNS 128   /* runs of $MFT's own $DATA copied at mount */
#endif
#ifndef OPENBOOT_NTFS_EXTENTS
#define OPENBOOT_NTFS_EXTENTS 128    /* $ATTRIBUTE_LIST extents tracked per attribute stream */
#endif
#define OPENBOOT_NTFS_BUFFER 4096    /* largest MFT record / index block */
#define OPENBOOT_NTFS_BITMAP_WINDOW 64

typedef int (*openboot_ntfs_read_fn)(void *context, uint64_t offset, void *buffer, size_t size);

/*
 * Interface contract with the UEFI storage layer (openboot_uefi_storage.[ch]):
 *  - struct openboot_ntfs_file MUST keep `data_size` and `directory`.
 *  - struct openboot_ntfs may hold large scratch buffers; it lives in static storage.
 *  - All three functions follow the openboot_fat32_* conventions: negative OPENBOOT_NTFS_ERR_*
 *    on failure, read() returns the byte count (short reads capped at 0x7fffffff).
 */

/* One run of $MFT's $DATA (never sparse). */
struct openboot_ntfs_run {
    uint64_t vcn;
    uint64_t length;
    uint64_t lcn;
};

/*
 * An open attribute: either a resident value inside one MFT record, or a non-resident
 * stream described by its extents (one per $ATTRIBUTE_LIST entry, or a single one in the
 * base record) plus a cursor into the data runs of the extent being read. Offsets into
 * `fs->record` are only valid while that record is loaded; the cursor remembers which
 * record it refers to and reloads it on demand.
 */
struct openboot_ntfs_stream {
    uint8_t open;
    uint8_t resident;
    uint8_t name_length;
    uint16_t name[4];
    uint32_t type;
    uint64_t base;           /* base MFT record number of the owning file */
    uint64_t record;         /* resident: record that holds the value */
    uint32_t value_offset;   /* resident: value offset inside that record */
    uint64_t allocated_size;
    uint64_t size;           /* resident: value length; else real size */
    uint64_t initialized_size;
    uint32_t extent_count;
    uint64_t extent_vcn[OPENBOOT_NTFS_EXTENTS];
    uint64_t extent_record[OPENBOOT_NTFS_EXTENTS];
    /* cursor into the runs of extent `cursor_extent` (extent_count = none) */
    uint32_t cursor_extent;
    uint32_t cursor_offset;  /* next mapping pair, offset inside `cursor_record` */
    uint32_t cursor_end;
    uint64_t cursor_record;
    uint64_t cursor_end_vcn;
    uint64_t run_vcn;        /* current run: first VCN, length (0 = none), LCN or hole */
    uint64_t run_length;
    uint64_t run_lcn;
    uint64_t prev_lcn;
};

struct openboot_ntfs {
    void *context;
    openboot_ntfs_read_fn read;
    uint32_t bytes_per_sector;
    uint32_t cluster_size;
    uint32_t record_size;
    uint32_t index_size;     /* boot-sector index buffer size (per-directory value wins) */
    uint32_t cluster_shift;
    uint64_t total_clusters;
    uint64_t mft_size;       /* $MFT real size in bytes */
    uint64_t mft_records;
    uint32_t mft_run_count;
    struct openboot_ntfs_run mft_runs[OPENBOOT_NTFS_MFT_RUNS];
    /* last MFT record loaded (fixups applied); one device read per distinct record */
    uint8_t record_valid;
    uint32_t record_used;
    uint64_t record_number;
    uint64_t record_base;
    uint8_t record[OPENBOOT_NTFS_BUFFER];
    uint8_t index_block[OPENBOOT_NTFS_BUFFER];
    /* open file data stream, and the directory being searched */
    struct openboot_ntfs_stream file;
    struct openboot_ntfs_stream index_alloc;
    struct openboot_ntfs_stream index_bitmap;
    uint8_t bitmap_valid;
    uint32_t bitmap_length;
    uint64_t bitmap_base;
    uint8_t bitmap[OPENBOOT_NTFS_BITMAP_WINDOW];
};

struct openboot_ntfs_file {
    uint64_t data_size;
    uint8_t directory;
    uint64_t mft_number;
};

int openboot_ntfs_mount(struct openboot_ntfs *fs, void *context, openboot_ntfs_read_fn read)
    __attribute__((visibility("hidden")));
int openboot_ntfs_lookup(struct openboot_ntfs *fs, const char *path,
                         struct openboot_ntfs_file *file)
    __attribute__((visibility("hidden")));
int openboot_ntfs_read(struct openboot_ntfs *fs, const struct openboot_ntfs_file *file,
                       uint64_t offset, void *buffer, size_t size)
    __attribute__((visibility("hidden")));
int openboot_ntfs_volume_label(struct openboot_ntfs *fs, char *output, size_t capacity)
    __attribute__((visibility("hidden")));

#endif
