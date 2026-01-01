/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "lifeline_gpt.h"
#include "string.h"
#include "dbg/dbg_util.h"

#define LLG_LBA 4096
#define LLG_MAX_LBA (1ULL << 52) /* LBA * 4096 must not wrap a u64 */
#define LLG_MAX_CLUSTER (32u << 20) /* the largest exFAT cluster */

static u32 ld32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static u64 ld64(const u8 *p)
{
    return (u64)ld32(p) | ((u64)ld32(p + 4) << 32);
}

static int hexv(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

bool ll_gpt_parse_guid(const char *text, u8 guid[16])
{
    /* 8-4-4-4-12 hex digits; the first three groups are stored little-endian */
    static const u8 order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    int n = 0;
    for (int i = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (text[i] != '-')
                return false;
            continue;
        }
        int hi = hexv(text[i]);
        if (hi < 0) /* also a NUL: never read the byte after the end of a short string */
            return false;
        int lo = hexv(text[i + 1]);
        if (lo < 0)
            return false;
        guid[order[n++]] = (u8)(hi << 4 | lo);
        i++;
    }
    return text[36] == 0;
}

bool ll_gpt_find_guid(ll_gpt_read_fn rd, void *context, const u8 guid[16], u64 *first_lba, u64 *last_lba)
{
    u8 hdr[512];
    if (rd(context, LLG_LBA, hdr, sizeof(hdr)))
        return false;
    if (memcmp(hdr, "EFI PART", 8))
        return false;
    u32 hsize = ld32(hdr + 12);
    if (hsize < 92 || hsize > sizeof(hdr))
        return false;
    u32 crc = ld32(hdr + 16);
    memset(hdr + 16, 0, 4);
    if (dbg_crc32(0, hdr, hsize) != crc)
        return false;
    u64 entries_lba = ld64(hdr + 72);
    u32 count = ld32(hdr + 80);
    u32 esize = ld32(hdr + 84);
    if (!count || count > 128 || (esize != 128 && esize != 256))
        return false;
    /* the usable range the header promises: LBA 0, the header, the entry array and the backup copy are outside it */
    u64 first_usable = ld64(hdr + 40), last_usable = ld64(hdr + 48);
    if (first_usable < 2 || last_usable < first_usable || last_usable >= LLG_MAX_LBA
        || entries_lba < 2 || entries_lba >= LLG_MAX_LBA || entries_lba + ((u64)count * esize + LLG_LBA - 1) / LLG_LBA > first_usable)
        return false;

    static const u8 zero[16];
    if (!memcmp(guid, zero, 16))
        return false; /* would match unused entries */
    u32 hits = 0;
    for (u32 i = 0; i < count; i++) {
        u8 e[256];
        if (rd(context, entries_lba * LLG_LBA + (u64)i * esize, e, esize))
            return false;
        /* the unique partition GUID is at offset 16; the type GUID at offset 0 is never compared */
        if (memcmp(e + 16, guid, 16))
            continue;
        if (!hits++) {
            *first_lba = ld64(e + 32);
            *last_lba = ld64(e + 40);
        }
    }
    if (hits != 1) /* a duplicate unique GUID is ambiguous: refuse */
        return false;
    /* the partition must lie wholly inside the usable range */
    return *first_lba >= first_usable && *last_lba >= *first_lba && *last_lba <= last_usable;
}

bool ll_part_span_ok(u64 first_lba, u64 last_lba, u64 part_byte, u64 len)
{
    if (last_lba < first_lba || last_lba >= LLG_MAX_LBA)
        return false;
    u64 size = (last_lba - first_lba + 1) * LLG_LBA;
    return len && part_byte <= size && len <= size - part_byte;
}

bool ll_log_run_ok(u64 first_lba, u64 last_lba, u64 heap_byte, u32 cluster_size, u32 cluster_count, u64 cluster, u64 bytes)
{
    if (!cluster_size || cluster_size % LLG_LBA || (cluster_size & (cluster_size - 1)) || cluster_size > LLG_MAX_CLUSTER
        || heap_byte % LLG_LBA || !bytes || !cluster_count)
        return false;
    if (cluster < 2 || cluster - 2 >= cluster_count)
        return false;
    u64 n = (bytes + cluster_size - 1) / cluster_size;
    if (n > cluster_count - (cluster - 2))
        return false;
    if (heap_byte >= (1ULL << 48))
        return false;
    return ll_part_span_ok(first_lba, last_lba, heap_byte + (cluster - 2) * cluster_size, n * cluster_size);
}

int ll_obll_entry_check(const u8 *set, size_t len, u32 cluster_size, u32 cluster_count, u64 want_bytes)
{
    if (len < 96 || set[0] != 0x85 || set[32] != 0xC0 || set[64] != 0xC1)
        return -1;
    if (!(set[33] & 2)) /* GeneralSecondaryFlags bit 1: NoFatChain, the run is contiguous */
        return -1;
    if (ld64(set + 32 + 8) != want_bytes || ld64(set + 32 + 24) != want_bytes)
        return -1;
    /* a partition as large as any is accepted here: only the cluster heap is checked, the write checks the real partition */
    return ll_log_run_ok(0, LLG_MAX_LBA / 2, 0, cluster_size, cluster_count, ld32(set + 32 + 20), want_bytes) ? 0 : -1;
}

bool ll_bitmap_find_run(const u8 *bitmap, u64 bitmap_len, u32 cluster_count, u32 min_cluster, u32 need, u32 *first)
{
    u64 bits = bitmap_len * 8;
    if (bits > cluster_count)
        bits = cluster_count;
    if (!need || min_cluster < 2)
        return false;
    for (u64 b = min_cluster - 2; b + need <= bits; b++) {
        u32 k;
        for (k = 0; k < need; k++) {
            if (bitmap[(b + k) >> 3] & (1 << ((b + k) & 7))) {
                b += k; /* skip the occupied bit; the loop increment moves past it */
                break;
            }
        }
        if (k == need) {
            *first = (u32)(b + 2);
            return true;
        }
    }
    return false;
}

void ll_bitmap_mark(u8 *bitmap, u32 first_cluster, u32 need)
{
    for (u32 k = 0; k < need; k++) {
        u64 b = (u64)first_cluster - 2 + k;
        bitmap[b >> 3] |= (1 << (b & 7));
    }
}

bool ll_create_plan(const struct ll_geom *g, int slot, size_t root_size, const u8 *bitmap, u64 bitmap_len, u64 bytes, u32 *first)
{
    if (slot < 0 || (size_t)slot + 96 > root_size)
        return false;
    if (!g->cluster_size || !bytes)
        return false;
    u64 need = (bytes + g->cluster_size - 1) / g->cluster_size;
    if (need > 0xffffffffu)
        return false;
    if (!ll_bitmap_find_run(bitmap, bitmap_len, g->cluster_count, g->root_cluster + 1, (u32)need, first))
        return false;
    return ll_log_run_ok(g->first_lba, g->last_lba, g->heap_byte, g->cluster_size, g->cluster_count, *first, bytes);
}
