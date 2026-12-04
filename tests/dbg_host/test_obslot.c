// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* obslot.c: the measured install slot's parser. Every refusal is one field wrong under a correct trailer hash (or the hash itself), and each
 * names its reason. The sha256 unit is checked against the FIPS 180-4 vectors first. */
#include <string.h>
#include "dbg_test.h"
#include "obslot.h"
#include "sha256.h"

static _Alignas(8) u8 slot[OBSLOT_REGION_SIZE];

static void put32(u8 *p, u32 v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (u8)(v >> (8 * i));
}

static void put64(u8 *p, u64 v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (u8)(v >> (8 * i));
}

/* re-seal: size and trailer */
static void seal(u32 size)
{
    put32(slot + OBSLOT_OFF_SIZE, size);
    memset(slot + size, 0, OBSLOT_REGION_SIZE - size);
    sha256(slot, size - 32, slot + size - 32);
}

static void fill_apple(u32 n)
{
    for (u32 i = 0; i < n; i++)
        for (u32 j = 0; j < OBSLOT_ENTRY_SIZE; j++)
            slot[OBSLOT_OFF_ENTRIES + i * OBSLOT_ENTRY_SIZE + j] = (u8)(0x40 + i + j);
    sha256(slot + OBSLOT_OFF_ENTRIES, (u64)n * OBSLOT_ENTRY_SIZE, slot + OBSLOT_OFF_ASHA);
}

/* a good window slot with three Apple entries, no trackpad image, no log */
static void good(void)
{
    memset(slot, 0, sizeof slot);
    memcpy(slot, OBSLOT_MAGIC, 8);
    put32(slot + OBSLOT_OFF_VERSION, 1);
    for (u32 i = 0; i < 16; i++) {
        slot[OBSLOT_OFF_INSTALL + i] = (u8)(0x10 + i);
        slot[OBSLOT_OFF_VGID + i] = (u8)(0x20 + i);
        slot[OBSLOT_OFF_DISK + i] = (u8)(0x30 + i);
        slot[OBSLOT_OFF_NGUID + i] = (u8)(0x50 + i);
    }
    for (u32 i = 0; i < 8; i++)
        slot[OBSLOT_OFF_EUI64 + i] = (u8)(0x70 + i);
    put64(slot + OBSLOT_OFF_NSZE, 244140625);
    put32(slot + OBSLOT_OFF_LBA, 4096);
    put32(slot + OBSLOT_OFF_MODE, 1);
    put64(slot + OBSLOT_OFF_AFIRST, 1000);
    put64(slot + OBSLOT_OFF_ALAST, 2000);
    put32(slot + OBSLOT_OFF_ACOUNT, 3);
    fill_apple(3);
    strcpy((char *)slot + OBSLOT_OFF_SEALED, "test-installer 1");
    seal(OBSLOT_FIXED_SIZE + 32);
}

static enum obslot_rc parse(struct obslot_view *v)
{
    return obslot_parse(slot, sizeof slot, v);
}

static void expect(enum obslot_rc want, const char *name)
{
    struct obslot_view v;

    CHECK_EQ(parse(&v), want);
    CHECK_STR(obslot_rc_name(want), name);
}

TEST(sha256_vectors)
{
    static const u8 abc[32] = {0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
                               0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad};
    static const u8 empty[32] = {0xe3, 0xb0, 0xc4, 0x42, 0x98, 0xfc, 0x1c, 0x14, 0x9a, 0xfb, 0xf4, 0xc8, 0x99, 0x6f, 0xb9, 0x24,
                                 0x27, 0xae, 0x41, 0xe4, 0x64, 0x9b, 0x93, 0x4c, 0xa4, 0x95, 0x99, 0x1b, 0x78, 0x52, 0xb8, 0x55};
    static const u8 two_block[32] = {0x24, 0x8d, 0x6a, 0x61, 0xd2, 0x06, 0x38, 0xb8, 0xe5, 0xc0, 0x26, 0x93, 0x0c, 0x3e, 0x60, 0x39,
                                     0xa3, 0x3c, 0xe4, 0x59, 0x64, 0xff, 0x21, 0x67, 0xf6, 0xec, 0xed, 0xd4, 0x19, 0xdb, 0x06, 0xc1};
    u8 out[32];
    struct sha256_ctx c;

    sha256("abc", 3, out);
    CHECK_MEM(out, abc, 32);
    sha256("", 0, out);
    CHECK_MEM(out, empty, 32);
    sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56, out);
    CHECK_MEM(out, two_block, 32);
    /* chunked updates over a block boundary equal the one-shot digest */
    sha256_init(&c);
    sha256_update(&c, "abcdbcdecdefdefgefghfghighijhijk", 32);
    sha256_update(&c, "ijkljklmklmnlmnomnopnopq", 24);
    sha256_final(&c, out);
    CHECK_MEM(out, two_block, 32);
}

TEST(all_zero_is_empty)
{
    struct obslot_view v;

    memset(slot, 0, sizeof slot);
    CHECK_EQ(parse(&v), OBSLOT_EMPTY);
    CHECK_STR(obslot_rc_name(OBSLOT_EMPTY), "slot-empty");
}

TEST(good_minimal_readonly)
{
    struct obslot_view v;

    good();
    put32(slot + OBSLOT_OFF_MODE, 0);
    seal(OBSLOT_FIXED_SIZE + 32);
    CHECK_EQ(parse(&v), OBSLOT_OK);
    CHECK_EQ(v.mode, 0);
    CHECK(v.tp == NULL);
}

TEST(good_window)
{
    struct obslot_view v;

    good();
    CHECK_EQ(parse(&v), OBSLOT_OK);
    CHECK_EQ(v.mode, 1);
    CHECK_EQ(v.area_first, 1000);
    CHECK_EQ(v.area_last, 2000);
    CHECK_EQ(v.apple_count, 3);
    CHECK_EQ(v.apple_entries[2][5], 0x40 + 2 + 5);
    CHECK_EQ(v.nsze, 244140625);
    CHECK_EQ(v.install_id[3], 0x13);
    CHECK_STR(v.sealed_by, "test-installer 1");
    CHECK_STR(obslot_rc_name(OBSLOT_OK), "slot-ok");
}

TEST(good_window_with_tp)
{
    struct obslot_view v;
    u32 tp = 81388;

    good();
    for (u32 i = 0; i < tp; i++)
        slot[OBSLOT_FIXED_SIZE + i] = (u8)(i * 7 + 1);
    put32(slot + OBSLOT_OFF_TPOFF, OBSLOT_FIXED_SIZE);
    put32(slot + OBSLOT_OFF_TPSIZE, tp);
    sha256(slot + OBSLOT_FIXED_SIZE, tp, slot + OBSLOT_OFF_TPSHA);
    seal(OBSLOT_FIXED_SIZE + tp + 32);
    CHECK_EQ(parse(&v), OBSLOT_OK);
    CHECK_EQ(v.tp_size, 81388);
    CHECK(v.tp == slot + OBSLOT_FIXED_SIZE);
    CHECK_EQ(v.tp[1], 8);
}

TEST(good_with_log)
{
    struct obslot_view v;

    good();
    put32(slot + OBSLOT_OFF_MODE, 2);
    memset(slot + OBSLOT_OFF_LOGGUID, 0x99, 16);
    put64(slot + OBSLOT_OFF_LOGFIRST, 5000);
    put64(slot + OBSLOT_OFF_LOGLAST, 5100);
    seal(OBSLOT_FIXED_SIZE + 32);
    CHECK_EQ(parse(&v), OBSLOT_OK);
    CHECK_EQ(v.log_first, 5000);
}

TEST(good_with_sixteen_apple_entries)
{
    struct obslot_view v;

    good();
    put32(slot + OBSLOT_OFF_ACOUNT, 16);
    fill_apple(16);
    seal(OBSLOT_FIXED_SIZE + 32);
    CHECK_EQ(parse(&v), OBSLOT_OK);
    CHECK_EQ(v.apple_count, 16);
    CHECK_EQ(v.apple_entries[15][127], (u8)(0x40 + 15 + 127));
}

TEST(zero_vgid_or_disk_guid_refused_in_window_modes)
{
    struct obslot_view v;

    for (u32 mode = 1; mode <= 2; mode++) {
        good();
        if (mode == 2) {
            put32(slot + OBSLOT_OFF_MODE, 2);
            memset(slot + OBSLOT_OFF_LOGGUID, 0x77, 16);
            put64(slot + OBSLOT_OFF_LOGFIRST, 5000);
            put64(slot + OBSLOT_OFF_LOGLAST, 5100);
        }
        seal(OBSLOT_FIXED_SIZE + 32);
        CHECK_EQ(parse(&v), OBSLOT_OK);
        memset(slot + OBSLOT_OFF_VGID, 0, 16);
        seal(OBSLOT_FIXED_SIZE + 32);
        expect(OBSLOT_BAD_FIELD, "slot-field");
        good();
        if (mode == 2) {
            put32(slot + OBSLOT_OFF_MODE, 2);
            memset(slot + OBSLOT_OFF_LOGGUID, 0x77, 16);
            put64(slot + OBSLOT_OFF_LOGFIRST, 5000);
            put64(slot + OBSLOT_OFF_LOGLAST, 5100);
        }
        memset(slot + OBSLOT_OFF_DISK, 0, 16);
        seal(OBSLOT_FIXED_SIZE + 32);
        expect(OBSLOT_BAD_FIELD, "slot-field");
    }
    good(); /* a record-only (mode 0) slot binds nothing and may be unbound */
    put32(slot + OBSLOT_OFF_MODE, 0);
    memset(slot + OBSLOT_OFF_VGID, 0, 16);
    memset(slot + OBSLOT_OFF_DISK, 0, 16);
    seal(OBSLOT_FIXED_SIZE + 32);
    CHECK_EQ(parse(&v), OBSLOT_OK);
}

TEST(truncated)
{
    struct obslot_view v;

    good();
    CHECK_EQ(obslot_parse(slot, 0x2000, &v), OBSLOT_BAD_SIZE);
    CHECK_EQ(obslot_parse(slot, 10, &v), OBSLOT_BAD_SIZE);
    CHECK_EQ(obslot_parse(slot, OBSLOT_FIXED_SIZE + 32, &v), OBSLOT_BAD_SIZE); /* the zero tail behind `size` is part of the region */
    CHECK_EQ(obslot_parse(slot, 0, &v), OBSLOT_BAD_SIZE);
    CHECK_EQ(obslot_parse(NULL, 100, &v), OBSLOT_BAD_SIZE);
}

TEST(wrong_magic)
{
    good();
    slot[3] ^= 0x20;
    expect(OBSLOT_BAD_MAGIC, "slot-magic");
}

TEST(wrong_version)
{
    good();
    put32(slot + OBSLOT_OFF_VERSION, 3);
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_VERSION, "slot-version");
}

TEST(bad_size)
{
    good();
    put32(slot + OBSLOT_OFF_SIZE, OBSLOT_REGION_SIZE + 16);
    expect(OBSLOT_BAD_SIZE, "slot-size");
    good();
    put32(slot + OBSLOT_OFF_SIZE, OBSLOT_FIXED_SIZE + 31);
    expect(OBSLOT_BAD_SIZE, "slot-size");
}

TEST(bad_trailer_hash)
{
    good();
    slot[OBSLOT_FIXED_SIZE + 31] ^= 1;
    expect(OBSLOT_BAD_HASH, "slot-hash");
    good();
    slot[OBSLOT_OFF_MODE] = 0; /* a covered byte changed without re-sealing */
    expect(OBSLOT_BAD_HASH, "slot-hash");
}

TEST(apple_count_17)
{
    good();
    put32(slot + OBSLOT_OFF_ACOUNT, 17);
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
}

TEST(mode_3)
{
    good();
    put32(slot + OBSLOT_OFF_MODE, 3);
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
}

TEST(reserved_nonzero)
{
    good();
    slot[OBSLOT_OFF_RSV0] = 1;
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
    good();
    slot[OBSLOT_OFF_RSV1 + 3] = 1;
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
    good();
    slot[OBSLOT_FIXED_SIZE - 1] = 1;
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
    good();
    put32(slot + OBSLOT_OFF_FLAGS, 1);
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
}

TEST(tail_after_size_nonzero)
{
    good();
    slot[OBSLOT_FIXED_SIZE + 33] = 1; /* behind the trailer, covered by nothing but the region rule */
    expect(OBSLOT_BAD_FIELD, "slot-field");
}

TEST(tp_outside_slot)
{
    good();
    put32(slot + OBSLOT_OFF_TPOFF, OBSLOT_FIXED_SIZE);
    put32(slot + OBSLOT_OFF_TPSIZE, 0x3c001); /* over OBSLOT_TP_MAX */
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
    good();
    put32(slot + OBSLOT_OFF_TPOFF, OBSLOT_FIXED_SIZE);
    put32(slot + OBSLOT_OFF_TPSIZE, 100); /* runs into the trailer: size covers only the fixed part */
    sha256(slot + OBSLOT_FIXED_SIZE, 100, slot + OBSLOT_OFF_TPSHA);
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
    good();
    put32(slot + OBSLOT_OFF_TPOFF, 0x100); /* inside the fixed part */
    put32(slot + OBSLOT_OFF_TPSIZE, 16);
    seal(OBSLOT_FIXED_SIZE + 64);
    expect(OBSLOT_BAD_FIELD, "slot-field");
    good();
    put32(slot + OBSLOT_OFF_TPOFF, 0xffffff00u); /* wraps in 32 bits */
    put32(slot + OBSLOT_OFF_TPSIZE, 0x200);
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
}

/* the three trackpad-descriptor rules that protect the fixed part and the trailer, each with a blob whose hash is right, so only the rule can refuse it */
TEST(tp_blob_hashing_right_but_starting_inside_the_fixed_part_is_refused)
{
    struct obslot_view v;

    good();
    put32(slot + OBSLOT_OFF_TPOFF, OBSLOT_FIXED_SIZE - 16); /* the last 16 reserved (zero) bytes of the fixed part */
    put32(slot + OBSLOT_OFF_TPSIZE, 16);
    sha256(slot + OBSLOT_FIXED_SIZE - 16, 16, slot + OBSLOT_OFF_TPSHA);
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
    /* the same blob one byte up, at the start of the blob area, is a good slot */
    good();
    put32(slot + OBSLOT_OFF_TPOFF, OBSLOT_FIXED_SIZE);
    put32(slot + OBSLOT_OFF_TPSIZE, 16);
    memset(slot + OBSLOT_FIXED_SIZE, 0x5a, 16);
    sha256(slot + OBSLOT_FIXED_SIZE, 16, slot + OBSLOT_OFF_TPSHA);
    seal(OBSLOT_FIXED_SIZE + 16 + 32);
    CHECK_EQ(parse(&v), OBSLOT_OK);
    CHECK_EQ(v.tp_size, 16);
}

/* a blob that ends one byte inside the trailer, with a hash that is right: the trailer byte depends on the blob's hash, so a fixed point has to be searched for */
TEST(tp_blob_overlapping_the_trailer_is_refused_even_with_a_matching_hash)
{
    struct obslot_view v;
    bool found = false;

    for (u32 variant = 0; variant < 4000 && !found; variant++) {
        for (u32 b = 0; b < 256 && !found; b++) {
            u8 byte = (u8)b;
            good();
            slot[OBSLOT_OFF_SEALED + 20] = (u8)variant;
            slot[OBSLOT_OFF_SEALED + 21] = (u8)(variant >> 8);
            put32(slot + OBSLOT_OFF_TPOFF, OBSLOT_FIXED_SIZE);
            put32(slot + OBSLOT_OFF_TPSIZE, 1);
            sha256(&byte, 1, slot + OBSLOT_OFF_TPSHA);
            seal(OBSLOT_FIXED_SIZE + 32);
            found = slot[OBSLOT_FIXED_SIZE] == byte; /* the blob (the first trailer byte) hashes to what the descriptor says */
        }
    }
    CHECK(found);
    if (found) {
        CHECK_EQ(parse(&v), OBSLOT_BAD_FIELD);
    }
}

TEST(window_modes_need_a_namespace_size)
{
    struct obslot_view v;

    good();
    put64(slot + OBSLOT_OFF_NSZE, 0);
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
    good();
    put32(slot + OBSLOT_OFF_MODE, 0);
    put64(slot + OBSLOT_OFF_NSZE, 0);
    seal(OBSLOT_FIXED_SIZE + 32);
    CHECK_EQ(parse(&v), OBSLOT_OK); /* a record-only slot need not know it */
}

TEST(tp_sha_mismatch)
{
    good();
    put32(slot + OBSLOT_OFF_TPOFF, OBSLOT_FIXED_SIZE);
    put32(slot + OBSLOT_OFF_TPSIZE, 64);
    slot[OBSLOT_FIXED_SIZE] = 7;
    sha256(slot + OBSLOT_FIXED_SIZE, 64, slot + OBSLOT_OFF_TPSHA);
    slot[OBSLOT_OFF_TPSHA] ^= 1;
    seal(OBSLOT_FIXED_SIZE + 64 + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
}

TEST(tp_none_with_sha)
{
    good();
    slot[OBSLOT_OFF_TPSHA] = 1; /* no image, but a digest */
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
}

TEST(area_first_gt_last)
{
    good();
    put64(slot + OBSLOT_OFF_AFIRST, 3000);
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
}

TEST(lba_bytes_512)
{
    good();
    put32(slot + OBSLOT_OFF_LBA, 512);
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
}

TEST(apple_sha_mismatch)
{
    good();
    slot[OBSLOT_OFF_ASHA + 5] ^= 1;
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
    good();
    slot[OBSLOT_OFF_ENTRIES + 128 * 2 + 9] ^= 1; /* an entry changed, the digest not */
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
}

TEST(apple_entry_past_count)
{
    good();
    slot[OBSLOT_OFF_ENTRIES + 128 * 3] = 1; /* entry 3 of a count of 3 */
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
}

TEST(log_fields_need_mode_2)
{
    good();
    slot[OBSLOT_OFF_LOGGUID] = 1; /* mode 1 with a log guid */
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
    good();
    put32(slot + OBSLOT_OFF_MODE, 2); /* mode 2 without one */
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
}

TEST(sealed_by_unterminated)
{
    good();
    memset(slot + OBSLOT_OFF_SEALED, 'x', 32);
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
}

TEST(out_untouched_on_refusal)
{
    struct obslot_view v;

    memset(&v, 0xee, sizeof v);
    good();
    slot[3] ^= 0x20;
    CHECK_EQ(parse(&v), OBSLOT_BAD_MAGIC);
    CHECK_EQ(v.mode, 0xeeeeeeeeu);
}

/* ---- version 2: pinned N1 digest and ESP (installer plan 4.6) ---- */

static void good_v2(void)
{
    good();
    put32(slot + OBSLOT_OFF_VERSION, 2);
    put32(slot + OBSLOT_OFF_N1SIZE, 0x1234);
    for (u32 i = 0; i < 32; i++)
        slot[OBSLOT_OFF_N1SHA + i] = (u8)(0x90 + i);
    for (u32 i = 0; i < 16; i++)
        slot[OBSLOT_OFF_ESPGUID + i] = (u8)(0xa0 + i);
    seal(OBSLOT_FIXED_SIZE + 32);
}

TEST(good_v2_with_n1)
{
    struct obslot_view v;

    good_v2();
    CHECK_EQ(parse(&v), OBSLOT_OK);
    CHECK_EQ(v.version, 2);
    CHECK_EQ(v.n1_size, 0x1234);
    CHECK_EQ(v.n1_sha256[31], 0x90 + 31);
    CHECK_EQ(v.esp_guid[15], 0xa0 + 15);
}

TEST(v2_without_n1_is_ok)
{
    struct obslot_view v;

    good();
    put32(slot + OBSLOT_OFF_VERSION, 2);
    seal(OBSLOT_FIXED_SIZE + 32);
    CHECK_EQ(parse(&v), OBSLOT_OK);
    CHECK_EQ(v.n1_size, 0);
}

TEST(v1_still_ok)
{
    struct obslot_view v;

    good();
    CHECK_EQ(parse(&v), OBSLOT_OK);
    CHECK_EQ(v.version, 1);
    CHECK_EQ(v.n1_size, 0);
    CHECK_EQ(v.esp_guid[0], 0);
}

TEST(v1_with_bytes_at_the_v2_fields_is_refused)
{
    good();
    slot[OBSLOT_OFF_N1SIZE] = 1; /* the v1 reserved area is zero */
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
}

TEST(n1_size_without_digest)
{
    good_v2();
    memset(slot + OBSLOT_OFF_N1SHA, 0, 32);
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
}

TEST(n1_without_esp_guid)
{
    good_v2();
    memset(slot + OBSLOT_OFF_ESPGUID, 0, 16);
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
}

TEST(digest_or_esp_without_n1_size_is_refused)
{
    good_v2();
    put32(slot + OBSLOT_OFF_N1SIZE, 0);
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
    good_v2();
    put32(slot + OBSLOT_OFF_N1SIZE, 0);
    memset(slot + OBSLOT_OFF_N1SHA, 0, 32);
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
}

TEST(reserved_after_v2_nonzero)
{
    good_v2();
    slot[OBSLOT_OFF_RSV3] = 1;
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
    good_v2();
    slot[OBSLOT_FIXED_SIZE - 1] = 1;
    seal(OBSLOT_FIXED_SIZE + 32);
    expect(OBSLOT_BAD_FIELD, "slot-field");
}
