/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef LIFELINE_GPT_H
#define LIFELINE_GPT_H

#include "types.h"

/* Byte-granular read of ABSOLUTE disk bytes; 0 on success, nonzero on failure. */
typedef int (*ll_gpt_read_fn)(void *context, u64 offset, void *buffer, size_t size);

/* Parse "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE" into the 16 bytes a GPT entry stores (first three groups little-endian). */
bool ll_gpt_parse_guid(const char *text, u8 guid[16]);

/* Returns true and the first/last LBA (4 KiB LBAs, primary header at LBA 1, header CRC checked) of the entry whose UNIQUE partition
 * GUID equals guid (16 bytes, GPT byte order). The type GUID and the name are never compared. Reads only the header and the entry
 * array; read-only. */
bool ll_gpt_find_guid(ll_gpt_read_fn rd, void *context, const u8 guid[16], u64 *first_lba, u64 *last_lba);

/* Write bound checks (pure). Sizes are in bytes, LBAs are 4 KiB LBAs of the whole disk, last_lba is inclusive.
 * ll_part_span_ok: [part_byte, part_byte + len) lies wholly inside the partition [first_lba, last_lba]; no overflow; len 0 is refused.
 * ll_log_run_ok: the exFAT cluster run that starts at `cluster` (numbers start at 2) and is `bytes` long lies wholly inside the cluster
 * heap (cluster_count clusters of cluster_size bytes; the heap starts heap_byte into the partition, 4 KiB aligned) and inside the
 * partition. A write that fails either check is not issued. */
/* An obll.log entry set (0x85 + 0xC0 + 0xC1, 96 bytes) the log may be written into: NoFatChain, DataLength == ValidDataLength == want_bytes,
 * and the run inside the cluster heap (the partition itself is checked by ll_log_run_ok at the write). 0 = acceptable, -1 = not. */
int ll_obll_entry_check(const u8 *set, size_t len, u32 cluster_size, u32 cluster_count, u64 want_bytes);
bool ll_part_span_ok(u64 first_lba, u64 last_lba, u64 part_byte, u64 len);
bool ll_log_run_ok(u64 first_lba, u64 last_lba, u64 heap_byte, u32 cluster_size, u32 cluster_count, u64 cluster, u64 bytes);

/* exFAT allocation bitmap: bit n (byte n/8, bit n%8) is cluster n + 2. ll_bitmap_find_run finds `need` consecutive free clusters,
 * all with a cluster number >= min_cluster and inside the volume (bitmap_len*8 bits and cluster_count clusters); returns the first
 * CLUSTER NUMBER in *first. ll_bitmap_mark sets the bits of a run given by its first cluster number. */
bool ll_bitmap_find_run(const u8 *bitmap, u64 bitmap_len, u32 cluster_count, u32 min_cluster, u32 need, u32 *first);
void ll_bitmap_mark(u8 *bitmap, u32 first_cluster, u32 need);

/* Everything ll_exfat_create_file decides before its first write, as one pure step: a root-directory slot with room for the 96-byte
 * entry set, a free run of `bytes` in the bitmap (searched after the root cluster), and that run inside the heap and the partition.
 * false: nothing may be written. */
struct ll_geom {
    u64 first_lba, last_lba, heap_byte;
    u32 cluster_size, cluster_count, root_cluster;
};
bool ll_create_plan(const struct ll_geom *g, int slot, size_t root_size, const u8 *bitmap, u64 bitmap_len, u64 bytes, u32 *first);

#endif
