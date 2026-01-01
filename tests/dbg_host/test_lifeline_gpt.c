// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* lifeline_gpt.c: the OBLLLOG partition is found by its UNIQUE partition GUID and by nothing else: not by name, not by the type GUID,
 * not by exFAT content; a header with a bad CRC finds nothing; the lookup reads only the header and the entry array. */
#include <string.h>
#include "dbg_test.h"
#include "dbg/dbg_util.h"
#include "lifeline_gpt.h"

#define DISK_BYTES (8 * 4096)
#define MAX_READS 64

struct disk {
    u8 d[DISK_BYTES];
    int fail_all;
    int wrap; /* offsets past the disk wrap around it, like a u64 byte offset that overflowed */
    u64 reads[MAX_READS];
    int nreads;
    size_t maxn;
};

static int rd(void *ctx, u64 off, void *buf, size_t n)
{
    struct disk *dk = ctx;
    if (dk->nreads < MAX_READS)
        dk->reads[dk->nreads++] = off;
    if (n > dk->maxn)
        dk->maxn = n;
    if (dk->wrap)
        off %= DISK_BYTES;
    if (dk->fail_all || off + n > DISK_BYTES)
        return -1;
    memcpy(buf, dk->d + off, n);
    return 0;
}

static void st32(u8 *p, u32 v) { memcpy(p, &v, 4); }
static void st64(u8 *p, u64 v) { memcpy(p, &v, 8); }

static const u8 WANT[16] = {0xA1, 0xA2, 0xA3, 0xA4, 0xB1, 0xB2, 0xC1, 0xC2, 0xD1, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8};

static void seal(struct disk *dk)
{
    u8 *h = dk->d + 4096;
    st32(h + 16, 0);
    st32(h + 16, dbg_crc32(0, h, 92));
}

/* primary header at LBA 1 (92 bytes, CRC set), four 128-byte entries at LBA 2; entry i has first LBA 100 * (i + 1), last 100 * (i + 1) + 99 */
static void mkdisk(struct disk *dk)
{
    memset(dk, 0, sizeof(*dk));
    u8 *h = dk->d + 4096;
    memcpy(h, "EFI PART", 8);
    st32(h + 12, 92);
    st64(h + 72, 2);
    st64(h + 40, 6);    /* first usable: after the 4 KiB-LBA entry array */
    st64(h + 48, 1000); /* last usable */
    st32(h + 80, 4);
    st32(h + 84, 128);
    for (int i = 0; i < 4; i++) {
        u8 *e = dk->d + 2 * 4096 + 128 * i;
        e[0] = 0xEE; /* an exFAT-like type GUID is not interesting; any nonzero type marks the slot used */
        e[16] = (u8)(0x50 + i); /* unique GUID differs per entry */
        st64(e + 32, 100 * (i + 1));
        st64(e + 40, 100 * (i + 1) + 99);
    }
    seal(dk);
}

TEST(finds_by_unique_guid)
{
    static struct disk dk;
    u64 first = 0, last = 0;
    mkdisk(&dk);
    memcpy(dk.d + 2 * 4096 + 128 * 2 + 16, WANT, 16);
    CHECK(ll_gpt_find_guid(rd, &dk, WANT, &first, &last));
    CHECK_EQ(first, 300);
    CHECK_EQ(last, 399);
}

/* two exFAT partitions, neither carries the GUID: not found, and nothing but LBA 1 and the entry array was read */
TEST(two_exfat_none_named_not_found)
{
    static struct disk dk;
    u64 first = 0, last = 0;
    mkdisk(&dk);
    CHECK(!ll_gpt_find_guid(rd, &dk, WANT, &first, &last));
    CHECK(dk.nreads >= 2);
    for (int i = 0; i < dk.nreads; i++)
        CHECK(dk.reads[i] == 4096 || (dk.reads[i] >= 2 * 4096 && dk.reads[i] < 2 * 4096 + 4 * 128));
}

TEST(type_guid_is_not_unique_guid)
{
    static struct disk dk;
    u64 first = 0, last = 0;
    mkdisk(&dk);
    memcpy(dk.d + 2 * 4096 + 128 * 2, WANT, 16);
    CHECK(!ll_gpt_find_guid(rd, &dk, WANT, &first, &last));
}

TEST(bad_header_crc_not_found)
{
    static struct disk dk;
    u64 first = 0, last = 0;
    mkdisk(&dk);
    memcpy(dk.d + 2 * 4096 + 128 * 2 + 16, WANT, 16);
    dk.d[4096 + 20] ^= 1; /* header CRC no longer matches */
    CHECK(!ll_gpt_find_guid(rd, &dk, WANT, &first, &last));
}

TEST(unreadable_disk_is_not_found)
{
    static struct disk dk;
    u64 first = 0, last = 0;
    mkdisk(&dk);
    memcpy(dk.d + 2 * 4096 + 128 * 2 + 16, WANT, 16);
    dk.fail_all = 1;
    CHECK(!ll_gpt_find_guid(rd, &dk, WANT, &first, &last));
}

/* text form 'AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE' to GPT byte order: first three groups little-endian */
TEST(guid_text_to_gpt_order)
{
    u8 g[16];
    CHECK(ll_gpt_parse_guid("A4A3A2A1-B2B1-C2C1-D1D2-D3D4D5D6D7D8", g));
    CHECK_MEM(g, WANT, 16);
    CHECK(!ll_gpt_parse_guid("A4A3A2A1-B2B1-C2C1-D1D2-D3D4D5D6D7", g));
    CHECK(!ll_gpt_parse_guid("A4A3A2A1-B2B1-C2C1-D1D2-D3D4D5D6D7DG", g));
}

/* the same unique GUID on two entries is ambiguous: nothing is found */
TEST(duplicate_guid_not_found)
{
    static struct disk dk;
    u64 first = 0, last = 0;
    mkdisk(&dk);
    memcpy(dk.d + 2 * 4096 + 128 * 0 + 16, WANT, 16);
    memcpy(dk.d + 2 * 4096 + 128 * 2 + 16, WANT, 16);
    CHECK(!ll_gpt_find_guid(rd, &dk, WANT, &first, &last));
}

/* an all-zero GUID would match unused entries: refused */
TEST(zero_guid_not_found)
{
    static struct disk dk;
    static const u8 zero[16];
    u64 first = 0, last = 0;
    mkdisk(&dk);
    memset(dk.d + 2 * 4096 + 128 * 3, 0, 128);
    CHECK(!ll_gpt_find_guid(rd, &dk, zero, &first, &last));
}

/* the lookup asks for the 512-byte header and one entry at a time and nothing larger: no 4 KiB copy out of a small buffer */
TEST(reads_are_header_and_entry_sized)
{
    static struct disk dk;
    u64 first = 0, last = 0;
    mkdisk(&dk);
    memcpy(dk.d + 2 * 4096 + 128 * 2 + 16, WANT, 16);
    CHECK(ll_gpt_find_guid(rd, &dk, WANT, &first, &last));
    CHECK(dk.maxn <= 512);
}

/* write bounds: partition 1000..1999 (1000 LBAs, 4096000 bytes) */
#define PF 1000
#define PL 1999
#define PBYTES (1000ULL * 4096)

TEST(span_inside_partition_ok)
{
    CHECK(ll_part_span_ok(PF, PL, 0, 4096));
    CHECK(ll_part_span_ok(PF, PL, 0, PBYTES));
    CHECK(ll_part_span_ok(PF, PL, PBYTES - 4096, 4096));
}

TEST(span_outside_partition_refused)
{
    CHECK(!ll_part_span_ok(PF, PL, PBYTES, 1));
    CHECK(!ll_part_span_ok(PF, PL, PBYTES - 4096, 4097));
    CHECK(!ll_part_span_ok(PF, PL, 1, PBYTES));
    CHECK(!ll_part_span_ok(PF, PL, 0, 0));
    CHECK(!ll_part_span_ok(PF, PL, ~0ULL, 4096));            /* start + len wraps */
    CHECK(!ll_part_span_ok(PF, PL, 4096, ~0ULL));
    CHECK(!ll_part_span_ok(PL, PF, 0, 4096));                /* last before first */
    CHECK(!ll_part_span_ok(0, ~0ULL, 0, 4096));              /* absurd partition size */
    CHECK(!ll_part_span_ok(1ULL << 52, (1ULL << 52) + 99, 0, 4096)); /* first * 4096 would wrap */
    CHECK(!ll_part_span_ok((1ULL << 52) + 100, (1ULL << 52) + 199, 0, 4096));
    CHECK(ll_part_span_ok((1ULL << 52) - 100, (1ULL << 52) - 1, 0, 4096)); /* the largest absolute position accepted */
    CHECK(!ll_part_span_ok((1ULL << 52) - 100, (1ULL << 52), 0, 4096));
}

/* heap at byte 4096*8, 4 KiB clusters, 900 clusters: cluster 2 is LBA PF+8, the heap ends at LBA PF+908 */
#define HEAP (8ULL * 4096)
#define CC 900u

TEST(run_inside_heap_ok)
{
    CHECK(ll_log_run_ok(PF, PL, HEAP, 4096, CC, 2, 65536));
    CHECK(ll_log_run_ok(PF, PL, HEAP, 4096, CC, 6, 65536));
    CHECK(ll_log_run_ok(PF, PL, HEAP, 4096, CC, CC + 2 - 16, 65536));    /* last 16 clusters */
    CHECK(ll_log_run_ok(PF, PL, HEAP, 65536, 50, 51, 65536));            /* one 64 KiB cluster, the last one */
}

TEST(run_outside_heap_refused)
{
    CHECK(!ll_log_run_ok(PF, PL, HEAP, 4096, CC, 0, 65536));
    CHECK(!ll_log_run_ok(PF, PL, HEAP, 4096, CC, 1, 65536));
    CHECK(!ll_log_run_ok(PF, PL, HEAP, 4096, CC, CC + 2 - 15, 65536));   /* one cluster past the count */
    CHECK(!ll_log_run_ok(PF, PL, HEAP, 4096, CC, CC + 2, 65536));
    CHECK(!ll_log_run_ok(PF, PL, HEAP, 4096, CC, 0xffffffffULL, 65536));
    CHECK(!ll_log_run_ok(PF, PL, HEAP, 4096, CC, ~0ULL, 65536));
    CHECK(!ll_log_run_ok(PF, PL, HEAP, 65536, 50, 52, 65536));
    CHECK(!ll_log_run_ok(PF, PL, HEAP, 4096, CC, 2, 0));
    CHECK(!ll_log_run_ok(PF, PL, HEAP, 4096, 0, 2, 65536));
}

/* the volume claims more clusters than the partition holds: the partition end wins */
TEST(run_past_partition_end_refused)
{
    CHECK(!ll_log_run_ok(PF, PL, HEAP, 4096, 5000, 4000, 65536));
    CHECK(!ll_log_run_ok(PF, PL, HEAP, 4096, 5000, 5000 + 2 - 16, 65536));
    CHECK(ll_log_run_ok(PF, PL, HEAP, 4096, 5000, 2, 65536));
}

/* the LBA arithmetic of the payload write assumes a 4 KiB aligned heap and cluster */
TEST(run_unaligned_refused)
{
    CHECK(!ll_log_run_ok(PF, PL, HEAP + 512, 4096, CC, 2, 65536));
    CHECK(!ll_log_run_ok(PF, PL, HEAP, 2048, CC, 2, 65536));
    CHECK(!ll_log_run_ok(PF, PL, HEAP, 0, CC, 2, 65536));
}

/* usable range 6..1000 from the header: entry i occupies 100*(i+1)..100*(i+1)+99 */
static void want_entry(struct disk *dk, int i, u64 first, u64 last)
{
    u8 *e = dk->d + 2 * 4096 + 128 * i;
    memcpy(e + 16, WANT, 16);
    st64(e + 32, first);
    st64(e + 40, last);
}

static void usable(struct disk *dk, u64 fu, u64 lu)
{
    st64(dk->d + 4096 + 40, fu);
    st64(dk->d + 4096 + 48, lu);
    seal(dk);
}

TEST(usable_range_edges)
{
    static struct disk dk;
    u64 first = 0, last = 0;
    mkdisk(&dk);
    want_entry(&dk, 0, 6, 1000);                         /* exactly the usable range */
    CHECK(ll_gpt_find_guid(rd, &dk, WANT, &first, &last));
    CHECK_EQ(first, 6);
    CHECK_EQ(last, 1000);
    mkdisk(&dk);
    want_entry(&dk, 0, 5, 100);                          /* one before first usable */
    CHECK(!ll_gpt_find_guid(rd, &dk, WANT, &first, &last));
    mkdisk(&dk);
    want_entry(&dk, 0, 6, 1001);                         /* one past last usable */
    CHECK(!ll_gpt_find_guid(rd, &dk, WANT, &first, &last));
    mkdisk(&dk);
    want_entry(&dk, 0, 1, 100);                          /* the header itself */
    CHECK(!ll_gpt_find_guid(rd, &dk, WANT, &first, &last));
    mkdisk(&dk);
    want_entry(&dk, 0, 0, 100);
    CHECK(!ll_gpt_find_guid(rd, &dk, WANT, &first, &last));
    mkdisk(&dk);
    want_entry(&dk, 0, 200, 100);                        /* last before first */
    CHECK(!ll_gpt_find_guid(rd, &dk, WANT, &first, &last));
}

TEST(usable_range_header_sanity)
{
    static struct disk dk;
    u64 first = 0, last = 0;
    mkdisk(&dk);
    want_entry(&dk, 0, 100, 199);
    usable(&dk, 0, 1000);                                 /* first usable inside the table area */
    CHECK(!ll_gpt_find_guid(rd, &dk, WANT, &first, &last));
    usable(&dk, 2, 1000);                                 /* entry array (LBA 2) overlaps the usable range */
    CHECK(!ll_gpt_find_guid(rd, &dk, WANT, &first, &last));
    usable(&dk, 6, 5);                                    /* last usable before first usable */
    CHECK(!ll_gpt_find_guid(rd, &dk, WANT, &first, &last));
    usable(&dk, 6, 1ULL << 52);                           /* beyond what 4 KiB LBAs can address in a u64 */
    CHECK(!ll_gpt_find_guid(rd, &dk, WANT, &first, &last));
    usable(&dk, 6, 1000);
    CHECK(ll_gpt_find_guid(rd, &dk, WANT, &first, &last));
}

/* a partition far out at 2^52 + x: the wrapped byte position would land on a small LBA */
TEST(partition_at_2_pow_52_refused)
{
    static struct disk dk;
    u64 first = 0, last = 0;
    mkdisk(&dk);
    want_entry(&dk, 0, (1ULL << 52) + 100, (1ULL << 52) + 199);
    usable(&dk, 6, (1ULL << 52) + 1000);
    CHECK(!ll_gpt_find_guid(rd, &dk, WANT, &first, &last));
    CHECK(!ll_part_span_ok((1ULL << 52) + 100, (1ULL << 52) + 199, 0, 4096));
}

TEST(parse_guid_short_string_stops_at_nul)
{
    u8 g[16];
    char buf[8] = {'1', '2', '3', '4', '5', '6', '7', 0};   /* odd length: the pair at the end is half a byte */
    CHECK(!ll_gpt_parse_guid(buf, g));
    CHECK(!ll_gpt_parse_guid("", g));
}

/* exFAT allocation bitmap: bit n is cluster n + 2 */
static int bit(const u8 *bm, unsigned n) { return (bm[n >> 3] >> (n & 7)) & 1; }

TEST(bitmap_first_two_clusters_are_checked)
{
    u8 bm[4];
    u32 first = 0;
    memset(bm, 0xff, sizeof(bm));
    bm[0] = 0xf0;                 /* bits 0..3 (clusters 2..5) free */
    CHECK(ll_bitmap_find_run(bm, 4, 32, 2, 4, &first));
    CHECK_EQ(first, 2);
    bm[0] = 0xf1;                 /* cluster 2 occupied: the run starting there is refused (the old code accepted it) */
    CHECK(!ll_bitmap_find_run(bm, 4, 32, 2, 4, &first));
    memset(bm, 0, sizeof(bm));
    bm[0] = 0x03;                 /* clusters 2 and 3 occupied, everything else free */
    CHECK(ll_bitmap_find_run(bm, 4, 32, 2, 2, &first));
    CHECK_EQ(first, 4);           /* never cluster 2 or 3 */
}

TEST(bitmap_run_found_at_the_right_cluster)
{
    u8 bm[4];
    u32 first = 0;
    memset(bm, 0, sizeof(bm));
    bm[0] = 0x03;                 /* clusters 2 and 3 used */
    CHECK(ll_bitmap_find_run(bm, 4, 32, 2, 4, &first));
    CHECK_EQ(first, 4);           /* bit 2 = cluster 4 */
    CHECK(ll_bitmap_find_run(bm, 4, 32, 10, 4, &first));
    CHECK_EQ(first, 10);          /* search starts at the given cluster number, not bit number */
}

TEST(bitmap_mark_sets_exactly_the_run)
{
    u8 bm[4];
    memset(bm, 0, sizeof(bm));
    ll_bitmap_mark(bm, 10, 3);    /* clusters 10..12 = bits 8..10 */
    for (unsigned n = 0; n < 32; n++)
        CHECK_EQ(bit(bm, n), n >= 8 && n <= 10);
    memset(bm, 0, sizeof(bm));
    ll_bitmap_mark(bm, 2, 2);     /* the first two clusters of the volume = bits 0 and 1 */
    CHECK_EQ(bm[0], 0x03);
}

TEST(bitmap_search_limited_by_cluster_count)
{
    u8 bm[4];
    u32 first = 0;
    memset(bm, 0, sizeof(bm));
    CHECK(ll_bitmap_find_run(bm, 4, 20, 2, 20, &first));   /* exactly the 20 clusters of the volume */
    CHECK(!ll_bitmap_find_run(bm, 4, 20, 2, 21, &first));  /* the bitmap has 32 bits but the volume 20 clusters */
    CHECK(!ll_bitmap_find_run(bm, 4, 20, 3, 20, &first));
    CHECK(!ll_bitmap_find_run(bm, 4, 32, 1, 4, &first));   /* cluster numbers start at 2 */
    CHECK(!ll_bitmap_find_run(bm, 4, 32, 2, 0, &first));
}

/* geometry: partition 1000..1999, heap 8 LBAs in, 4 KiB clusters, 900 clusters, root cluster 5 */
static const struct ll_geom G = {PF, PL, HEAP, 4096, CC, 5};

TEST(create_plan_refuses_without_a_slot)
{
    u8 bm[128];
    u32 first = 0;
    memset(bm, 0, sizeof(bm));
    CHECK(ll_create_plan(&G, 0, 4096, bm, sizeof(bm), 65536, &first));
    CHECK_EQ(first, 6);                                    /* the first free cluster after the root cluster */
    CHECK(!ll_create_plan(&G, -1, 4096, bm, sizeof(bm), 65536, &first));        /* ll_root_scan found no slot */
    CHECK(!ll_create_plan(&G, 4096 - 64, 4096, bm, sizeof(bm), 65536, &first)); /* 96 bytes do not fit */
    CHECK(ll_create_plan(&G, 4096 - 96, 4096, bm, sizeof(bm), 65536, &first));
}

TEST(create_plan_refuses_a_full_or_out_of_range_volume)
{
    u8 bm[128];
    u32 first = 0;
    memset(bm, 0xff, sizeof(bm));
    CHECK(!ll_create_plan(&G, 0, 4096, bm, sizeof(bm), 65536, &first));         /* no free run */
    memset(bm, 0, sizeof(bm));
    struct ll_geom g = G;
    g.cluster_count = 10;                                                        /* a run of 16 clusters cannot fit */
    CHECK(!ll_create_plan(&g, 0, 4096, bm, sizeof(bm), 65536, &first));
    g = G;
    g.last_lba = PF + 20;                                                        /* partition shorter than the cluster count says */
    CHECK(!ll_create_plan(&g, 0, 4096, bm, sizeof(bm), 65536, &first));
    g = G;
    g.cluster_size = 0;
    CHECK(!ll_create_plan(&g, 0, 4096, bm, sizeof(bm), 65536, &first));
}

/* count 128 of 128-byte entries is 4 LBAs; entries_lba 2^64-4 makes the end of the array wrap to 0, and the byte offset wraps to
 * 16384 where this entry sits */
TEST(llg_entries_lba_near_2p64_refused)
{
    static struct disk dk;
    u64 first = 0, last = 0;
    mkdisk(&dk);
    u8 *h = dk.d + 4096;
    st64(h + 72, 0 - 4ULL);
    st32(h + 80, 128);
    seal(&dk);
    memcpy(dk.d + 4 * 4096 + 16, WANT, 16);
    st64(dk.d + 4 * 4096 + 32, 100);
    st64(dk.d + 4 * 4096 + 40, 199);
    dk.wrap = 1;
    CHECK(!ll_gpt_find_guid(rd, &dk, WANT, &first, &last));
}

TEST(ll_run_cluster_size_cap)
{
    const u32 sizes[] = {256, 3 * 4096, 64u << 20, 4096, 32u << 20};
    const bool want[] = {false, false, false, true, true};
    for (int i = 0; i < 5; i++)
        CHECK_EQ(ll_log_run_ok(0, PL * 100, 0, sizes[i], 4, 2, sizes[i]), want[i]);
}

/* obll.log's entry set: file + stream extension (NoFatChain, first cluster 5, 64 KiB) + name */
static void mkset(u8 set[96])
{
    memset(set, 0, 96);
    set[0] = 0x85;
    set[1] = 2;
    set[32] = 0xC0;
    set[33] = 0x03;
    st64(set + 32 + 8, 65536);
    st32(set + 32 + 20, 5);
    st64(set + 32 + 24, 65536);
    set[64] = 0xC1;
}

TEST(ll_obll_check_accepts_own_file)
{
    u8 set[96];
    mkset(set);
    CHECK_EQ(ll_obll_entry_check(set, sizeof(set), 4096, 1000, 65536), 0);
}

TEST(ll_obll_check_rejects_fat_chain)
{
    u8 set[96];
    mkset(set);
    set[33] = 0x01; /* AllocationPossible only: the clusters are chained through the FAT */
    CHECK_EQ(ll_obll_entry_check(set, sizeof(set), 4096, 1000, 65536), -1);
}

TEST(ll_obll_check_rejects_length_mismatch)
{
    u8 set[96];
    mkset(set);
    st64(set + 32 + 8, 4096); /* ValidDataLength */
    CHECK_EQ(ll_obll_entry_check(set, sizeof(set), 4096, 1000, 65536), -1);
    mkset(set);
    st64(set + 32 + 24, 1 << 20); /* DataLength */
    CHECK_EQ(ll_obll_entry_check(set, sizeof(set), 4096, 1000, 65536), -1);
}
