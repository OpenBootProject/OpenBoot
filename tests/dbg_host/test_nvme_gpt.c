// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* nvme_gpt.c: both GPT copies are read and checked (header CRC, array CRC), the result says whether primary and backup match,
 * a hostile array size is refused before it is read, a reader failure is an error, and the two console lines have exact formats. */
#include <string.h>
#include "dbg_test.h"
#include "dbg/dbg_util.h"
#include "nvme_gpt.h"
#include "gpt_fixture.h"

#define DISK_BYTES (256 * 1024)
#define ARR_BYTES (GPT_MAX_ENTRIES * 128)
#define MAX_READS 64

struct disk {
    u8 d[DISK_BYTES];
    u32 lbads;
    u64 nsze;
    int fail_off; /* offset whose read fails, or -1 */
    u64 reads[MAX_READS];
    int nreads;
};

struct want {
    u8 type[16], uniq[16];
    u64 first, last;
    const char *name;
};

static int rd(void *ctx, u64 off, void *buf, size_t n)
{
    struct disk *dk = ctx;
    if (dk->nreads < MAX_READS)
        dk->reads[dk->nreads++] = off;
    if (dk->fail_off >= 0 && off == (u64)dk->fail_off)
        return -1;
    if (off + n > DISK_BYTES)
        return -1;
    memcpy(buf, dk->d + off, n);
    return 0;
}

static void st32(u8 *p, u32 v) { memcpy(p, &v, 4); }
static void st64(u8 *p, u64 v) { memcpy(p, &v, 8); }

/* recompute the array CRC and then the header CRC of the header at LBA lba */
static void seal(struct disk *dk, u64 lba, u64 arr_lba)
{
    u8 *h = dk->d + lba * dk->lbads;
    st32(h + 88, dbg_crc32(0, dk->d + arr_lba * dk->lbads, ARR_BYTES));
    st32(h + 16, 0);
    st32(h + 16, dbg_crc32(0, h, 92));
}

static void mkhdr(struct disk *dk, u64 my, u64 alt, u64 arr_lba)
{
    u64 arr_lbas = ARR_BYTES / dk->lbads;
    u8 *h = dk->d + my * dk->lbads;
    memcpy(h, "EFI PART", 8);
    st32(h + 8, 0x00010000);
    st32(h + 12, 92);
    st64(h + 24, my);
    st64(h + 32, alt);
    st64(h + 40, 2 + arr_lbas);
    st64(h + 48, dk->nsze - 2 - arr_lbas);
    memset(h + 56, 0x77, 16);
    st64(h + 72, arr_lba);
    st32(h + 80, GPT_MAX_ENTRIES);
    st32(h + 84, 128);
    seal(dk, my, arr_lba);
}

/* primary header at LBA 1, array at LBA 2, backup array just below the backup header at the last LBA */
static void mkgpt(struct disk *dk, u32 lbads, const struct want *w, int n)
{
    u64 arr_lbas = ARR_BYTES / lbads;
    memset(dk, 0, sizeof(*dk));
    dk->lbads = lbads;
    dk->nsze = DISK_BYTES / lbads;
    dk->fail_off = -1;
    for (int i = 0; i < n; i++) {
        u8 *e = dk->d + 2 * lbads + 128 * i;
        memcpy(e, w[i].type, 16);
        memcpy(e + 16, w[i].uniq, 16);
        st64(e + 32, w[i].first);
        st64(e + 40, w[i].last);
        for (int c = 0; w[i].name[c]; c++)
            e[56 + 2 * c] = (u8)w[i].name[c];
    }
    u64 barr = dk->nsze - 1 - arr_lbas;
    memcpy(dk->d + barr * lbads, dk->d + 2 * lbads, ARR_BYTES);
    mkhdr(dk, 1, dk->nsze - 1, 2);
    mkhdr(dk, dk->nsze - 1, 1, barr);
}

static const struct want W[4] = {
    {{0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11, 0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b},
     {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x00}, 6, 205, "iBootSystemContainer"},
    {{0xaa}, {0xb1}, 206, 9999, "Container"},
    {{0xaa}, {0xb2}, 10000, 19999, "Recovery"},
    {{0xaa}, {0xb3}, 20000, 20999, "OBLLLOG"},
};

static u8 scratch[ARR_BYTES + 4096];

TEST(gpt_clean_disk_matches)
{
    static struct disk dk;
    static struct gpt_view v;
    mkgpt(&dk, 4096, W, 4);
    CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, sizeof(scratch)), 0);
    CHECK(v.pri_hdr_ok && v.pri_arr_ok && v.bak_hdr_ok && v.bak_arr_ok);
    CHECK(v.match);
    CHECK_EQ(v.n_used, 4);
    CHECK_EQ(v.e[3].first, 20000);
    CHECK_EQ(v.e[3].last, 20999);
    CHECK_EQ(v.pri.alt_lba, dk.nsze - 1);
}

/* H3, the lifeline damage: the primary is rewritten and re-sealed, the backup is left as it was */
TEST(gpt_stale_backup_detected)
{
    static struct disk dk;
    static struct gpt_view v;
    mkgpt(&dk, 4096, W, 4);
    dk.d[2 * 4096 + 128 * 2 + 56] = 'X';
    seal(&dk, 1, 2);
    CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, sizeof(scratch)), 0);
    CHECK(v.pri_hdr_ok && v.pri_arr_ok && v.bak_hdr_ok && v.bak_arr_ok);
    CHECK(!v.match);
}

TEST(gpt_bad_primary_header_uses_backup)
{
    static struct disk dk;
    static struct gpt_view v;
    mkgpt(&dk, 4096, W, 4);
    dk.d[4096 + 16] ^= 1;
    CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, sizeof(scratch)), 0);
    CHECK(!v.pri_hdr_ok);
    CHECK(v.bak_hdr_ok && v.bak_arr_ok);
    CHECK(!v.match);
    CHECK_EQ(v.n_used, 4);
    CHECK_EQ(v.e[2].first, 10000);
}

TEST(gpt_512_byte_lbas)
{
    static struct disk dk;
    static struct gpt_view v;
    mkgpt(&dk, 512, W, 4);
    CHECK_EQ(gpt_read(rd, &dk, 512, dk.nsze, &v, scratch, sizeof(scratch)), 0);
    CHECK(v.pri_hdr_ok && v.pri_arr_ok && v.bak_hdr_ok && v.bak_arr_ok);
    CHECK(v.match);
    CHECK_EQ(v.n_used, 4);
    CHECK_EQ(v.e[3].first, 20000);
    CHECK_EQ(v.e[3].last, 20999);
    CHECK_EQ(v.lba_bytes, 512);
}

/* 256 entries of 128 bytes is 32 KiB: refused with a valid header CRC, and the array is never read */
TEST(gpt_rejects_oversize_array)
{
    static struct disk dk;
    static struct gpt_view v;
    mkgpt(&dk, 4096, W, 4);
    st32(dk.d + 4096 + 80, 256);
    seal(&dk, 1, 2);
    CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, sizeof(scratch)), -1);
    for (int i = 0; i < dk.nreads; i++)
        CHECK(dk.reads[i] < 2 * 4096);
}

TEST(gpt_reader_failure_propagates)
{
    static struct disk dk;
    static struct gpt_view v;
    mkgpt(&dk, 4096, W, 4);
    dk.fail_off = 4096;
    CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, sizeof(scratch)), -1);
}

TEST(gpt_fmt_lines)
{
    static struct disk dk;
    static struct gpt_view v;
    char out[200];
    mkgpt(&dk, 4096, W, 4);
    CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, sizeof(scratch)), 0);
    CHECK(gpt_fmt_summary(&v, out, sizeof(out)) > 0);
    CHECK_STR(out, "gpt: primary crc=ok backup crc=ok match=1 alt=3f last_usable=3a entries=4");
    CHECK(gpt_fmt_entry(&v, 0, out, sizeof(out)) > 0);
    CHECK_STR(out, "gpt: part 0 first=0x6 last=0xcd type=c12a7328-f81f-11d2-ba4b-00a0c93ec93b "
                   "uniq=44332211-6655-8877-99aa-bbccddeeff00 name=iBootSystemContainer");
    CHECK_EQ(gpt_fmt_entry(&v, 4, out, sizeof(out)), -1);
    CHECK_EQ(gpt_fmt_entry(&v, 0, out, 20), -1);
}

/* set the primary's entries_lba and re-seal its header CRC (the array CRC is taken from the real array at LBA 2) */
static void set_pri_entries_lba(struct disk *dk, u64 lba)
{
    st64(dk->d + dk->lbads + 72, lba);
    seal(dk, 1, 2);
}

/* a good primary header whose array LBA is beyond the disk is a bad header, not a failed call: the good backup is still read */
TEST(gpt_entries_lba_beyond_disk_uses_backup)
{
    static struct disk dk;
    static struct gpt_view v;
    mkgpt(&dk, 4096, W, 4);
    set_pri_entries_lba(&dk, dk.nsze + 5);
    CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, sizeof(scratch)), 0);
    CHECK(!v.pri_hdr_ok);
    CHECK(v.bak_hdr_ok && v.bak_arr_ok);
    CHECK_EQ(v.n_used, 4);
    CHECK(!v.match);
}

/* the array would run past the last LBA */
TEST(gpt_entries_array_past_disk_is_bad_header)
{
    static struct disk dk;
    static struct gpt_view v;
    mkgpt(&dk, 4096, W, 4);
    set_pri_entries_lba(&dk, dk.nsze - 1);
    CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, sizeof(scratch)), 0);
    CHECK(!v.pri_hdr_ok);
    CHECK(v.bak_hdr_ok);
}

/* entries_lba 0 and 1 overlap the protective MBR and the header */
TEST(gpt_entries_lba_overlapping_header_is_bad_header)
{
    static struct disk dk;
    static struct gpt_view v;
    for (u64 lba = 0; lba < 2; lba++) {
        mkgpt(&dk, 4096, W, 4);
        set_pri_entries_lba(&dk, lba);
        CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, sizeof(scratch)), 0);
        CHECK(!v.pri_hdr_ok);
    }
}

/* 2 + 2^52 times 4096 wraps to 8192, the real array: it must not pass as the primary array */
TEST(gpt_entries_lba_wrap_is_bad_header)
{
    static struct disk dk;
    static struct gpt_view v;
    mkgpt(&dk, 4096, W, 4);
    set_pri_entries_lba(&dk, 2 + ((u64)1 << 52));
    CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, sizeof(scratch)), 0);
    CHECK(!v.pri_hdr_ok);
    CHECK(!v.pri_arr_ok);
    CHECK(v.bak_hdr_ok && v.bak_arr_ok);
}

/* the same bounds on the backup header: a good primary stays good, the backup is a bad header */
TEST(gpt_backup_entries_lba_beyond_disk)
{
    static struct disk dk;
    static struct gpt_view v;
    mkgpt(&dk, 4096, W, 4);
    st64(dk.d + (dk.nsze - 1) * 4096 + 72, dk.nsze + 5);
    seal(&dk, dk.nsze - 1, dk.nsze - 1 - ARR_BYTES / 4096);
    CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, sizeof(scratch)), 0);
    CHECK(v.pri_hdr_ok && v.pri_arr_ok);
    CHECK(!v.bak_hdr_ok);
    CHECK(!v.match);
}

/* entry_size 0, and n_entries * entry_size past the cap, are refused as the brief says */
TEST(gpt_hostile_entry_counts)
{
    static struct disk dk;
    static struct gpt_view v;
    mkgpt(&dk, 4096, W, 4);
    st32(dk.d + 4096 + 84, 0);
    seal(&dk, 1, 2);
    CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, sizeof(scratch)), 0);
    CHECK(!v.pri_hdr_ok);
    mkgpt(&dk, 4096, W, 4);
    st32(dk.d + 4096 + 80, 0xFFFFFFFFu);
    seal(&dk, 1, 2);
    CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, sizeof(scratch)), -1);
    mkgpt(&dk, 4096, W, 4);
    st32(dk.d + 4096 + 80, 0);
    seal(&dk, 1, 2);
    dk.nreads = 0;
    CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, sizeof(scratch)), 0);
    CHECK(!v.pri_hdr_ok);
}

/* entry_size above the cap, a header size outside 92..lba_bytes: not a good header */
TEST(gpt_hostile_header_fields)
{
    static struct disk dk;
    static struct gpt_view v;
    mkgpt(&dk, 4096, W, 4);
    st32(dk.d + 4096 + 84, 16384 + 8);
    seal(&dk, 1, 2);
    CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, sizeof(scratch)), 0);
    CHECK(!v.pri_hdr_ok && v.bak_hdr_ok);
    mkgpt(&dk, 4096, W, 4);
    st32(dk.d + 4096 + 12, 91);
    seal(&dk, 1, 2);
    CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, sizeof(scratch)), 0);
    CHECK(!v.pri_hdr_ok);
    mkgpt(&dk, 4096, W, 4);
    st32(dk.d + 4096 + 12, 4097);
    seal(&dk, 1, 2);
    CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, sizeof(scratch)), 0);
    CHECK(!v.pri_hdr_ok);
}

/* an oversize array behind a good BACKUP header is a refusal even with a good primary */
TEST(gpt_rejects_oversize_backup_array)
{
    static struct disk dk;
    static struct gpt_view v;
    mkgpt(&dk, 4096, W, 4);
    st32(dk.d + (dk.nsze - 1) * 4096 + 80, 0xFFFFFFFFu);
    seal(&dk, dk.nsze - 1, dk.nsze - 1 - ARR_BYTES / 4096);
    CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, sizeof(scratch)), -1);
}

/* primary header good but its array CRC bad alone: the entries come from the backup, match 0 */
TEST(gpt_primary_array_crc_bad_uses_backup)
{
    static struct disk dk;
    static struct gpt_view v;
    mkgpt(&dk, 4096, W, 4);
    dk.d[2 * 4096 + 128 * 3 + 56] ^= 1;
    CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, sizeof(scratch)), 0);
    CHECK(v.pri_hdr_ok && !v.pri_arr_ok && v.bak_hdr_ok && v.bak_arr_ok);
    CHECK(!v.match);
    CHECK_EQ(v.n_used, 4);
}

TEST(gpt_bad_backup_header_with_good_primary)
{
    static struct disk dk;
    static struct gpt_view v;
    mkgpt(&dk, 4096, W, 4);
    dk.d[(dk.nsze - 1) * 4096 + 16] ^= 1;
    CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, sizeof(scratch)), 0);
    CHECK(v.pri_hdr_ok && v.pri_arr_ok && !v.bak_hdr_ok);
    CHECK(!v.match);
    CHECK_EQ(v.n_used, 4);
}

/* arrays equal and valid, one header field differs: match 0 */
TEST(gpt_header_field_disagreement)
{
    static struct disk dk;
    static struct gpt_view v;
    mkgpt(&dk, 4096, W, 4);
    dk.d[(dk.nsze - 1) * 4096 + 56] ^= 1; /* disk_guid */
    seal(&dk, dk.nsze - 1, dk.nsze - 1 - ARR_BYTES / 4096);
    CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, sizeof(scratch)), 0);
    CHECK(v.pri_hdr_ok && v.pri_arr_ok && v.bak_hdr_ok && v.bak_arr_ok);
    CHECK(!v.match);
    mkgpt(&dk, 4096, W, 4);
    st64(dk.d + (dk.nsze - 1) * 4096 + 48, dk.nsze - 3 - ARR_BYTES / 4096); /* last_usable */
    seal(&dk, dk.nsze - 1, dk.nsze - 1 - ARR_BYTES / 4096);
    CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, sizeof(scratch)), 0);
    CHECK(v.bak_hdr_ok && v.bak_arr_ok);
    CHECK(!v.match);
}

/* caller-argument bounds: unsupported LBA size, small scratch, tiny disk */
TEST(gpt_argument_bounds)
{
    static struct disk dk;
    static struct gpt_view v;
    mkgpt(&dk, 4096, W, 4);
    CHECK_EQ(gpt_read(rd, &dk, 1024, dk.nsze, &v, scratch, sizeof(scratch)), -1);
    CHECK_EQ(gpt_read(rd, &dk, 4096, dk.nsze, &v, scratch, 16384 + 4095), -1);
    CHECK_EQ(gpt_read(rd, &dk, 4096, 2, &v, scratch, sizeof(scratch)), -1);
}

/* the 11 GPT LBAs of the M5 shape come back byte for byte, and the index maps exactly those LBAs */
TEST(gpt_raw_read_m5_shape)
{
    static struct gpt_raw src, got;
    static struct gpt_view v;
    gfx_m5(&src, &v, true);
    CHECK_EQ(gpt_raw_read(gfx_rd, &src, &v, &got), 0);
    CHECK_MEM(&got, &src, sizeof(src));
    CHECK_EQ(gpt_raw_index(&got, 0), 0);
    CHECK_EQ(gpt_raw_index(&got, 5), 5);
    CHECK_EQ(gpt_raw_index(&got, 6), -1);
    CHECK_EQ(gpt_raw_index(&got, 0xE8F5C24), 6);
    CHECK_EQ(gpt_raw_index(&got, 0xE8F5C28), 10);
    CHECK_EQ(gpt_raw_index(&got, 0xE8F5C23), -1);
}

TEST(gpt_raw_read_reader_failure)
{
    static struct gpt_raw src, got;
    static struct gpt_view v;
    gfx_m5(&src, &v, true);
    src.bak_hdr_lba = 0xE8F5C27; /* the reader no longer finds the backup header at the LBA the view names */
    CHECK_EQ(gpt_raw_read(gfx_rd, &src, &v, &got), -1);
}

TEST(gpt_raw_read_refuses_other_shapes)
{
    static struct gpt_raw src, got;
    static struct gpt_view v;
    gfx_m5(&src, &v, true);
    v.pri.n_entries = 64;
    CHECK_EQ(gpt_raw_read(gfx_rd, &src, &v, &got), -2);
    v.pri.n_entries = GPT_MAX_ENTRIES;
    v.bak.entry_size = 256;
    CHECK_EQ(gpt_raw_read(gfx_rd, &src, &v, &got), -2);
    v.bak.entry_size = 128;
    v.pri.entries_lba = 3;
    CHECK_EQ(gpt_raw_read(gfx_rd, &src, &v, &got), -2);
    v.pri.entries_lba = 2;
    v.bak_hdr_ok = false;
    CHECK_EQ(gpt_raw_read(gfx_rd, &src, &v, &got), -2);
    v.bak_hdr_ok = true;
    v.pri_hdr_ok = false;
    CHECK_EQ(gpt_raw_read(gfx_rd, &src, &v, &got), -2);
    v.pri_hdr_ok = true;
    v.lba_bytes = 512; /* a 512e view reads LBAs of the wrong size */
    CHECK_EQ(gpt_raw_read(gfx_rd, &src, &v, &got), -2);
    v.lba_bytes = 4096;
    CHECK_EQ(gpt_raw_read(gfx_rd, &src, &v, &got), 0);
}

/* backup array over the primary region, or the backup header inside its own array: gpt_raw_index would be ambiguous */
TEST(gpt_raw_read_refuses_colliding_backup)
{
    static struct gpt_raw src, got;
    static struct gpt_view v;
    gfx_m5(&src, &v, true);
    u64 arr = v.bak.entries_lba;
    v.bak.entries_lba = 5;
    CHECK_EQ(gpt_raw_read(gfx_rd, &src, &v, &got), -2);
    v.bak.entries_lba = arr;
    v.bak.my_lba = arr + 3;
    CHECK_EQ(gpt_raw_read(gfx_rd, &src, &v, &got), -2);
    v.bak.my_lba = arr + 4;
    CHECK_EQ(gpt_raw_read(gfx_rd, &src, &v, &got), 0);
}

TEST(gpt_hex_line_format)
{
    u8 p[32];
    char out[128];
    for (int i = 0; i < 32; i++)
        p[i] = (u8)i;
    CHECK_EQ(gpt_hex_line(out, sizeof(out), "gpt-hex: 3", 2, 0x20, p), 10 + 5 + 1 + 5 + 4 + 1 + 64);
    CHECK_STR(out, "gpt-hex: 3 lba=2 off=0020 000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
    CHECK_EQ(gpt_hex_line(out, 90, "gpt-hex: 3", 2, 0x20, p), -1);
}

TEST(gpt_fmt_guid_text)
{
    static struct gpt_raw r;
    static struct gpt_view v;
    char out[40];
    gfx_m5(&r, &v, false);
    CHECK_EQ(gpt_fmt_guid(gpt_src_hdr(&v)->disk_guid, out, sizeof(out)), 36);
    CHECK_STR(out, "77777777-7777-7777-7777-777777777777");
    CHECK_EQ(gpt_fmt_guid(v.e[1].uniq, out, sizeof(out)), 36);
    CHECK_STR(out, "00000000-0000-0000-0000-0000000000a1");
    CHECK_EQ(gpt_fmt_guid(v.e[1].uniq, out, 36), -1);
}
