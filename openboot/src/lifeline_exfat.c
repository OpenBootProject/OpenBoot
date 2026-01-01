/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "lifeline.h"
#include "lifeline_gpt.h"
#include "dbg/dbg_config.h"
#include "iodev.h"
#include "nvme.h"
#include "string.h"
#include "utils.h"

static lifeline_log_t *log_hdr(void)
{
    return (lifeline_log_t *)(uintptr_t)LIFELINE_LOG_BASE;
}

/*
 * Disk log: a file "obll.log" on the dedicated OBLLLOG exFAT partition, found by its
 * unique partition GUID (OBLLLOG_GUID at build time; none compiled in = no disk log).  The DRAM carveout dies
 * with every reset (iBoot scrubs low RAM); the fb gets redrawn; the GPT on
 * this disk has no unallocated gap.  exFAT was chosen because a contiguous
 * NoFatChain file never touches the FAT: we only flip bits in the
 * allocation bitmap and append one directory entry set.  macOS reads the
 * file natively.
 */

#define LL_DISK_NSID   1
#define LL_DISK_BLOCKS 16 /* 64 KiB of 4 KiB LBAs */
#define LL_DISK_MAGIC  0x4f424c4c4449534bULL /* "OBLLDISK" */

#define LL_EXFAT_SIG   "EXFAT   "
#define LL_FILE_NAME   "obll.log" /* 8 chars, fits one file-name entry */

typedef struct {
    u64 magic;
    u64 capacity;  /* bytes of data[] */
    u64 write_off; /* bytes in data[] */
    u64 generation;
    u32 crc32;
    u32 flags;
    char data[LL_DISK_BLOCKS * 4096 - 0x40];
} lifeline_disk_t;

static u8 ll_disk_buf[LL_DISK_BLOCKS * 4096] ALIGNED(SZ_4K);
static u8 ll_part_bounce[SZ_4K] ALIGNED(SZ_4K);

/* exFAT volume state */
static u64 ll_part_first_lba;   /* absolute 4K LBA of the partition */
static u64 ll_part_last_lba;    /* last 4K LBA of the partition, inclusive */
static u32 ll_cluster_count;    /* exFAT clusters in the heap */
static u32 ll_cluster_size;     /* bytes */
static u64 ll_heap_byte;        /* partition-relative byte offset of cluster 2 */
static u32 ll_root_cluster;
static u32 ll_bitmap_cluster;
static u64 ll_bitmap_len;       /* bytes */
static u64 ll_file_cluster;     /* first cluster of obll.log, 0 = not created */
static bool ll_disk_ready;

/* ---------- byte-granular partition IO (absolute disk bytes via 4K LBAs) */

static bool ll_part_read(u64 part_byte, void *out, size_t len)
{
    u8 *o = out;
    while (len) {
        u64 abs_byte = ll_part_first_lba * SZ_4K + part_byte;
        u64 blk = abs_byte / SZ_4K;
        u64 off = abs_byte % SZ_4K;
        size_t chunk = SZ_4K - off;
        if (chunk > len)
            chunk = len;
        if (!nvme_read(LL_DISK_NSID, blk, ll_part_bounce))
            return false;
        memcpy(o, ll_part_bounce + off, chunk);
        o += chunk;
        part_byte += chunk;
        len -= chunk;
    }
    return true;
}

#ifndef NVME_NO_WRITE
static bool ll_part_write(u64 part_byte, const void *in, size_t len)
{
    const u8 *i = in;
    /* nothing outside the OBLLLOG partition is ever written */
    if (!ll_part_span_ok(ll_part_first_lba, ll_part_last_lba, part_byte, len)) {
        printf("lifeline: write outside the partition refused\n");
        return false;
    }
    while (len) {
        u64 abs_byte = ll_part_first_lba * SZ_4K + part_byte;
        u64 blk = abs_byte / SZ_4K;
        u64 off = abs_byte % SZ_4K;
        size_t chunk = SZ_4K - off;
        if (chunk > len)
            chunk = len;
        if (off == 0 && chunk == SZ_4K) {
            /* whole block: write straight from the caller's page if aligned */
            if (!nvme_write(LL_DISK_NSID, blk, (void *)i))
                return false;
        } else {
            if (!nvme_read(LL_DISK_NSID, blk, ll_part_bounce))
                return false;
            memcpy(ll_part_bounce + off, i, chunk);
            if (!nvme_write(LL_DISK_NSID, blk, ll_part_bounce))
                return false;
        }
        i += chunk;
        part_byte += chunk;
        len -= chunk;
    }
    return true;
}

#endif

/* ---------- little helpers over the partition byte stream */

static u16 ld16(const u8 *p)
{
    return (u16)p[0] | ((u16)p[1] << 8);
}

static u32 ld32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static u64 ld64(const u8 *p)
{
    return (u64)ld32(p) | ((u64)ld32(p + 4) << 32);
}

#ifndef NVME_NO_WRITE
static void st16(u8 *p, u16 v)
{
    p[0] = v;
    p[1] = v >> 8;
}

static void st32(u8 *p, u32 v)
{
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

static void st64(u8 *p, u64 v)
{
    st32(p, (u32)v);
    st32(p + 4, (u32)(v >> 32));
}

/* exFAT entry-set checksum: rotate-right 15 then add; the set's own two
 * checksum bytes (offsets 2..3 of the first entry) count as zero. */
static u16 exfat_set_checksum(const u8 *set, size_t len)
{
    u16 sum = 0;
    for (size_t i = 0; i < len; i++) {
        u8 b = (i == 2 || i == 3) ? 0 : set[i];
        sum = (sum >> 15) | (sum << 1);
        sum += b;
    }
    return sum;
}
#endif

#ifdef OBLLLOG_GUID
/* Byte-granular ABSOLUTE-disk read (for the GPT structures), over 4 KiB LBAs. */
static int ll_disk_gpt_read(void *context, u64 offset, void *buffer, size_t size)
{
    UNUSED(context);
    u8 *out = buffer;
    while (size) {
        u64 blk = offset / SZ_4K;
        u64 off = offset % SZ_4K;
        u64 chunk = SZ_4K - off;
        if (chunk > size)
            chunk = size;
        if (!nvme_read(LL_DISK_NSID, blk, ll_part_bounce))
            return -1;
        memcpy(out, ll_part_bounce + off, chunk);
        out += chunk;
        offset += chunk;
        size -= chunk;
    }
    return 0;
}
#endif

static u64 ll_cluster_byte(u32 cluster)
{
    return ll_heap_byte + (u64)(cluster - 2) * ll_cluster_size;
}

static bool ll_disk_locate(void)
{
    if (ll_disk_ready)
        return true;
#ifndef OBLLLOG_GUID
    printf("lifeline: OBLLLOG GUID not configured, disk log off\n");
    return false;
#else
    u8 guid[16];
    u64 last;
    if (!nvme_is_initialized()) {
        printf("lifeline: locate: NVMe not initialized\n");
        return false;
    }
    if (!ll_gpt_parse_guid(OBLLLOG_GUID, guid)) {
        printf("lifeline: OBLLLOG GUID is malformed, disk log off\n");
        return false;
    }
    /* the partition is found by its unique GUID only: no name, no exFAT content scan, no fallback */
    if (!ll_gpt_find_guid(ll_disk_gpt_read, NULL, guid, &ll_part_first_lba, &last)) {
        printf("lifeline: locate: no partition with the OBLLLOG GUID\n");
        return false;
    }

    u8 vbr[512];
    if (!ll_part_read(0, vbr, sizeof(vbr)) || memcmp(vbr + 3, LL_EXFAT_SIG, 8)) {
        printf("lifeline: locate: OBLLLOG is not exFAT\n");
        return false;
    }
    if (vbr[105] != 1) { /* RevisionMajor (high byte of the u16) */
        printf("lifeline: locate: exFAT revision %u.%u not supported\n", vbr[105], vbr[104]);
        return false;
    }
    u32 fat_len = ld32(vbr + 84);
    u32 heap_off = ld32(vbr + 88);
    u32 cluster_count = ld32(vbr + 92);
    ll_root_cluster = ld32(vbr + 96);
    u8 bps_shift = vbr[108];
    u8 spc_shift = vbr[109];
    if (!heap_off || !cluster_count || !ll_root_cluster || spc_shift > 7 || bps_shift < 9
        || bps_shift > 12) {
        printf("lifeline: locate: bogus exFAT geometry\n");
        return false;
    }
    UNUSED(fat_len);
    ll_part_last_lba = last;
    ll_cluster_count = cluster_count;
    ll_cluster_size = (1u << bps_shift) << spc_shift;
    ll_heap_byte = (u64)heap_off << bps_shift;
    if (ll_cluster_size > sizeof(ll_disk_buf) || ll_cluster_size < SZ_4K) {
        printf("lifeline: locate: cluster %u unsupported\n", ll_cluster_size);
        return false;
    }
    if (!ll_log_run_ok(ll_part_first_lba, ll_part_last_lba, ll_heap_byte, ll_cluster_size,
                          ll_cluster_count, ll_root_cluster, ll_cluster_size)) {
        printf("lifeline: locate: root directory outside the partition\n");
        return false;
    }
    printf("lifeline: OBLLLOG lba %lu clustersize %u root %u\n", ll_part_first_lba,
           ll_cluster_size, ll_root_cluster);
    ll_disk_ready = true;
    return true;
#endif
}

/* ---------- root directory: find obll.log / the bitmap / a free slot */

static int ll_root_scan(u8 *root, size_t root_size)
{
    int free_slot = -1;
    for (size_t off = 0; off + 32 <= root_size; off += 32) {
        u8 t = root[off];
        if (t == 0x00)
            return free_slot >= 0 ? free_slot : (int)off; /* end of directory */
        if (t == 0x05) {
            /* a deleted file is a free slot, but only a deleted set as long as the 96 bytes a new one takes */
            if (free_slot < 0 && root[off + 1] >= 2 && off + 96 <= root_size)
                free_slot = (int)off;
            continue;
        }
        if (t == 0x81) { /* allocation bitmap */
            ll_bitmap_cluster = ld32(root + off + 20);
            ll_bitmap_len = ld64(root + off + 24);
            continue;
        }
        if (t != 0x85)
            continue;
        /* file entry: secondary count and the name entry that follows */
        u8 sc = root[off + 1];
        if (off + 32 * (1 + sc) > root_size)
            break;
        if (sc < 2 || root[off + 32] != 0xC0 || root[off + 64] != 0xC1)
            continue;
        u8 *fn = root + off + 64;
        char name[16] = {0};
        u16 nlen = ld16(root + off + 32 + 4);
        for (u16 c = 0; c < nlen && c < 15; c++) {
            u16 ch = (u16)fn[4 + 2 * c] | ((u16)fn[5 + 2 * c] << 8);
            name[c] = ch < 0x80 ? (char)ch : '?';
        }
        if (!strcmp(name, LL_FILE_NAME)) {
            if (ll_obll_entry_check(root + off, root_size - off, ll_cluster_size, ll_cluster_count, LL_DISK_BLOCKS * 4096)) {
                printf("lifeline: " LL_FILE_NAME " is not a contiguous file of the log's size, disk log refused\n");
                return -1; /* no file cluster and no slot: nothing is created or written */
            }
            ll_file_cluster = ld32(root + off + 32 + 20);
            return (int)off;
        }
    }
    return free_slot;
}

/* ---------- sync / load ---------- */

#ifndef NVME_NO_WRITE
static bool ll_exfat_create_file(u8 *root, size_t root_size, int slot)
{
    if (!ll_bitmap_cluster || !ll_bitmap_len) {
        printf("lifeline: no allocation bitmap in root dir\n");
        return false;
    }
    if (ll_bitmap_len > 16384) {
        printf("lifeline: bitmap too large\n");
        return false;
    }
    if (!ll_log_run_ok(ll_part_first_lba, ll_part_last_lba, ll_heap_byte, ll_cluster_size, ll_cluster_count,
                       ll_bitmap_cluster, ll_bitmap_len)) {
        printf("lifeline: allocation bitmap outside the partition, refused\n");
        return false;
    }
    static u8 bitmap[16384] ALIGNED(SZ_4K);
    if (!ll_part_read(ll_cluster_byte(ll_bitmap_cluster), bitmap, ll_bitmap_len))
        return false;

    /* one pure decision before the first write: a free slot, a free run, the run inside the partition. The allocation bitmap's bit n
     * is cluster n + 2. */
    u32 need = (LL_DISK_BLOCKS * 4096 + ll_cluster_size - 1) / ll_cluster_size;
    u32 first = 0;
    const struct ll_geom geom = {ll_part_first_lba, ll_part_last_lba, ll_heap_byte, ll_cluster_size, ll_cluster_count,
                                 ll_root_cluster};
    if (!ll_create_plan(&geom, slot, root_size, bitmap, ll_bitmap_len, LL_DISK_BLOCKS * 4096, &first)) {
        printf("lifeline: cannot create " LL_FILE_NAME " (no root slot, no free run or run outside the partition), nothing written\n");
        return false;
    }

    /* mark the run in the bitmap and write it back */
    ll_bitmap_mark(bitmap, first, need);
    if (!ll_part_write(ll_cluster_byte(ll_bitmap_cluster), bitmap, ll_bitmap_len))
        return false;

    /* build the entry set: file + stream extension + file name */
    u8 set[96];
    memset(set, 0, sizeof(set));
    set[0] = 0x85;
    set[1] = 2; /* SecondaryCount */
    st16(set + 4, 0x20);                 /* archive */
    set[32] = 0xC0;
    set[33] = 0x03;                      /* GeneralSecondaryFlags: NoFatChain */
    st16(set + 32 + 4, 8);               /* NameLength */
    st16(set + 32 + 6, 0);               /* NameHash (patched below) */
    st64(set + 32 + 8, LL_DISK_BLOCKS * 4096);  /* ValidDataLength */
    st32(set + 32 + 20, first);          /* FirstCluster */
    st64(set + 32 + 24, LL_DISK_BLOCKS * 4096); /* DataLength */
    set[64] = 0xC1;
    for (int c = 0; LL_FILE_NAME[c]; c++) {
        set[64 + 4 + 2 * c] = LL_FILE_NAME[c];
        set[64 + 5 + 2 * c] = 0;
    }
    u16 name_hash = exfat_set_checksum(set + 64, 32);
    st16(set + 32 + 2, name_hash);       /* SecondaryChecksum */
    st16(set + 32 + 6, name_hash);       /* NameHash */
    u16 set_sum = exfat_set_checksum(set, sizeof(set));
    st16(set + 2, set_sum);

    memcpy(root + slot, set, sizeof(set));
    if (!ll_part_write(ll_cluster_byte(ll_root_cluster), root, ll_cluster_size))
        return false;

    ll_file_cluster = first;
    printf("lifeline: created " LL_FILE_NAME " at cluster %u\n", first);
    return true;
}

#endif /* !NVME_NO_WRITE */

bool lifeline_disk_sync(u64 host_epoch)
{
    lifeline_log_t *h = log_hdr();

    if (host_epoch)
        lifeline_time_calibrate(host_epoch);
    if (!h->magic)
        return false;
#ifdef NVME_NO_WRITE
    nvme_note_no_write();
#endif
    if (!nvme_is_initialized()) {
        printf("lifeline: nvme not up, disk log skipped\n");
        return false;
    }
#ifdef NVME_NO_WRITE
    return false; /* the log stays in RAM; nothing is written to the disk */
#else
    if (!ll_disk_locate()) {
        printf("lifeline: disk log not available\n");
        return false;
    }

    /* read the root dir, find the file (or a free slot), and the bitmap */
    if (ll_cluster_size > sizeof(ll_disk_buf)) {
        printf("lifeline: cluster too big for buffers\n");
        return false;
    }
    static u8 root[65536] ALIGNED(SZ_4K);
    if (!ll_part_read(ll_cluster_byte(ll_root_cluster), root, ll_cluster_size))
        return false;

    ll_file_cluster = 0;
    ll_bitmap_cluster = 0;
    ll_bitmap_len = 0;
    int slot = ll_root_scan(root, ll_cluster_size);
    u64 prev_gen = 0;
    if (ll_file_cluster) {
        /* read the current file header to carry the generation forward */
        static u8 hdrblk[SZ_4K] ALIGNED(SZ_4K);
        if (ll_part_read(ll_cluster_byte(ll_file_cluster), hdrblk, SZ_4K)) {
            /* hdrblk is one block, lifeline_disk_t is 64 KiB: read the two fields, not through the struct */
            if (ld64(hdrblk) == LL_DISK_MAGIC)
                prev_gen = ld64(hdrblk + offsetof(lifeline_disk_t, generation));
        }
    } else if (!ll_exfat_create_file(root, ll_cluster_size, slot)) {
        return false;
    }

    /* snapshot the ring */
    u64 written = h->write_off;
    u64 show = written < sizeof(((lifeline_disk_t *)0)->data)
                   ? written
                   : sizeof(((lifeline_disk_t *)0)->data);
    memset(ll_disk_buf, 0, sizeof(ll_disk_buf));
    lifeline_disk_t *d = (lifeline_disk_t *)ll_disk_buf;
    d->capacity = sizeof(d->data);
    for (u64 i = 0; i < show; i++)
        d->data[i] = h->data[(written - show + i) % LIFELINE_LOG_DATA];
    d->write_off = show;
    d->generation = prev_gen + 1;
    d->magic = LL_DISK_MAGIC;

    /* the file's run must lie inside the cluster heap and the partition before the first payload write; a file entry found in a
     * foreign or damaged volume can name any cluster */
    if (!ll_log_run_ok(ll_part_first_lba, ll_part_last_lba, ll_heap_byte, ll_cluster_size, ll_cluster_count,
                       ll_file_cluster, LL_DISK_BLOCKS * 4096)) {
        printf("lifeline: log file run outside the partition, write refused\n");
        return false;
    }

    /* write the log payload: NoFatChain + contiguous run == 16 flat LBAs */
    for (u32 i = 0; i < LL_DISK_BLOCKS; i++) {
        if (!nvme_write(LL_DISK_NSID, ll_part_first_lba + ll_heap_byte / SZ_4K
                                          + (ll_file_cluster - 2)
                                                * (ll_cluster_size / SZ_4K)
                                          + i,
                        ll_disk_buf + i * SZ_4K))
            return false;
    }
    if (!nvme_flush(LL_DISK_NSID))
        return false;
    printf("lifeline: disk log synced (gen %lu, %lu bytes)\n", d->generation, show);
    return true;
#endif
}

void lifeline_disk_load(void)
{
    if (!nvme_is_initialized()) {
        printf("lifeline: nvme not up, disk log skipped\n");
        return;
    }
    if (!ll_disk_locate())
        return;

    static u8 root[65536] ALIGNED(SZ_4K);
    if (!ll_part_read(ll_cluster_byte(ll_root_cluster), root, ll_cluster_size))
        return;

    ll_file_cluster = 0;
    ll_bitmap_cluster = 0;
    ll_bitmap_len = 0;
    ll_root_scan(root, ll_cluster_size);
    if (!ll_file_cluster)
        return;

    for (u32 i = 0; i < LL_DISK_BLOCKS; i++) {
        if (!nvme_read(LL_DISK_NSID, ll_part_first_lba + ll_heap_byte / SZ_4K
                                         + (ll_file_cluster - 2)
                                               * (ll_cluster_size / SZ_4K)
                                         + i,
                       ll_disk_buf + i * SZ_4K))
            return;
    }

    lifeline_disk_t *d = (lifeline_disk_t *)ll_disk_buf;
    if (d->magic != LL_DISK_MAGIC || !d->write_off)
        return;

    printf("lifeline: disk log gen %lu, %lu bytes:\n", d->generation, d->write_off);
    printf("--- begin previous boot log ---\n");
    for (u64 i = 0; i < d->write_off; i++)
        iodev_console_write(&d->data[i], 1);
    if (d->data[d->write_off - 1] != '\n')
        iodev_console_write("\n", 1);
    printf("--- end previous boot log ---\n");
}

