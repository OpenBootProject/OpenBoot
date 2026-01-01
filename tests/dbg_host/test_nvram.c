// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The NVRAM parser (nvram_parse.c) and the boot-volume value helpers (bootmac_value.c), on synthetic banks
 * built from the K50 layout. Pure C, no firmware. */
#include <string.h>
#include "dbg_test.h"
#include "bootmac_value.h"
#include "nvram_parse.h"

#define BANK 0x10000

static const uint8_t SYS[16] = {0x40, 0xA0, 0xDD, 0xD2, 0x77, 0xF8, 0x43, 0x92, 0xB4, 0xA3, 0x1E, 0x73, 0x04, 0x20, 0x65, 0x16};
static const uint8_t COM[16] = {0x7C, 0x43, 0x61, 0x10, 0xAB, 0x2A, 0x4B, 0xBB, 0xA8, 0x80, 0xFE, 0x41, 0x99, 0x5C, 0x9F, 0x82};

static void put16(uint8_t *p, uint32_t v)
{
    p[0] = v, p[1] = v >> 8;
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, v), put16(p + 2, v >> 16);
}

/* A blank bank with a v3 header. */
static void v3_bank(uint8_t *b, uint32_t gen, uint8_t state)
{
    memset(b, 0xFF, BANK);
    memcpy(b, "3VVN", 4);
    put32(b + 4, BANK);
    put32(b + 8, gen);
    b[12] = state, b[13] = 0, b[14] = 1, b[15] = 0;
    put32(b + 16, 0x1000);
    put32(b + 20, 0x2000);
}

/* Appends a record at off, returns the next offset. crc_xor corrupts the stored CRC. */
static uint32_t v3_rec(uint8_t *b, uint32_t off, const uint8_t *guid, const char *name, const char *val, uint8_t state,
                       uint32_t crc_xor)
{
    uint32_t ns = strlen(name) + 1, ds = strlen(val);
    uint8_t *r = b + off;

    memset(r, 0, 36);
    put16(r, 0x55AA);
    r[2] = state;
    put32(r + 8, ns);
    put32(r + 12, ds);
    memcpy(r + 16, guid, 16);
    put32(r + 32, nvram_crc32((const uint8_t *)val, ds) ^ crc_xor);
    memcpy(r + 36, name, ns);
    memcpy(r + 36 + ns, val, ds);
    return off + 36 + ns + ds;
}

static bool is(const struct nvram_rec *r, const char *want)
{
    return r->data_len == strlen(want) && !memcmp(r->data, want, r->data_len);
}

TEST(crc32_and_adler32_known_values)
{
    CHECK_EQ(nvram_crc32((const uint8_t *)"123456789", 9), 0xCBF43926u);
    CHECK_EQ(nvram_crc32((const uint8_t *)"", 0), 0);
    CHECK_EQ(nvram_adler32((const uint8_t *)"Wikipedia", 9), 0x11E60398u);
}

TEST(v3_active_bank_is_the_highest_generation)
{
    static uint8_t img[12][BANK];
    struct nvram_bank banks[12];

    for (int i = 0; i < 12; i++)
        memset(img[i], 0xFF, BANK); /* blank */
    v3_bank(img[1], 5, 1);
    v3_bank(img[4], 9, 2);
    v3_bank(img[7], 7, 1);
    v3_bank(img[9], 100, 1);
    img[9][14] = 2; /* a version this parser does not know: never the active one */
    for (int i = 0; i < 12; i++)
        nvram_bank_probe(img[i], BANK, &banks[i]);

    CHECK_EQ(banks[0].fmt, NVRAM_FMT_NONE);
    CHECK(!banks[0].valid);
    CHECK_EQ(banks[4].fmt, NVRAM_FMT_V3);
    CHECK(banks[4].valid);
    CHECK_EQ(banks[4].generation, 9);
    CHECK_EQ(banks[4].state, 2);
    CHECK_EQ(banks[4].size, BANK);
    CHECK_EQ(banks[9].fmt, NVRAM_FMT_V3);
    CHECK(!banks[9].valid);
    CHECK_EQ(nvram_pick_active(banks, 12), 4);
}

TEST(v3_generation_tie_goes_to_the_lower_index)
{
    static uint8_t a[BANK], b[BANK], c[BANK];
    struct nvram_bank banks[4];

    v3_bank(a, 3, 1);
    v3_bank(b, 8, 1);
    v3_bank(c, 8, 1);
    memset(&banks[0], 0, sizeof banks[0]);
    nvram_bank_probe(a, BANK, &banks[1]);
    nvram_bank_probe(b, BANK, &banks[2]);
    nvram_bank_probe(c, BANK, &banks[3]);
    CHECK_EQ(nvram_pick_active(banks, 4), 2);
    CHECK_EQ(nvram_pick_active(banks, 0), -1);
    CHECK_EQ(nvram_pick_active(banks, 1), -1); /* a zeroed bank is not valid */
}

TEST(v3_header_size_beyond_the_bank_is_not_valid)
{
    static uint8_t b[BANK];
    struct nvram_bank bank;

    v3_bank(b, 1, 1);
    put32(b + 4, BANK + 1);
    nvram_bank_probe(b, BANK, &bank);
    CHECK(!bank.valid);
    put32(b + 4, 23);
    nvram_bank_probe(b, BANK, &bank);
    CHECK(!bank.valid);
}

TEST(v3_records_lookup_deleted_updated_transit)
{
    static uint8_t b[BANK];
    struct nvram_rec r;
    struct nvram_sum s;
    uint32_t off = 24;

    v3_bank(b, 4, 1);
    off = v3_rec(b, off, SYS, "boot-volume", "OLD:VALUE", NVRAM_REC_DELETED, 0);
    off = v3_rec(b, off, SYS, "boot-volume", "NEW:VALUE", NVRAM_REC_PRESENT, 0);
    off = v3_rec(b, off, SYS, "alt-boot-volume", "ALT", NVRAM_REC_TRANSIT, 0);
    off = v3_rec(b, off, COM, "auto-boot", "true", NVRAM_REC_PRESENT, 0);
    off = v3_rec(b, off, COM, "bootdelay", "0", NVRAM_REC_PRESENT, 0);
    (void)off;

    CHECK(nvram_lookup(b, BANK, "boot-volume", &r));
    CHECK(is(&r, "NEW:VALUE"));
    CHECK_EQ(r.part, NVRAM_PART_SYSTEM);
    CHECK(r.has_crc && r.crc_ok);
    CHECK(!nvram_lookup(b, BANK, "alt-boot-volume", &r)); /* in transition: not committed */
    CHECK(nvram_lookup(b, BANK, "auto-boot", &r));
    CHECK(is(&r, "true"));
    CHECK_EQ(r.part, NVRAM_PART_COMMON);
    CHECK(nvram_lookup(b, BANK, "bootdelay", &r));
    CHECK(is(&r, "0"));
    CHECK(!nvram_lookup(b, BANK, "boot", &r)); /* a prefix is not the name */
    CHECK(!nvram_lookup(b, BANK, "boot-volumes", &r));

    nvram_summarize(b, BANK, &s);
    CHECK_EQ(s.err, 0);
    CHECK_EQ(s.total, 5);
    CHECK_EQ(s.present, 3);
    CHECK_EQ(s.deleted, 1);
    CHECK_EQ(s.transit, 1);
    CHECK_EQ(s.crc_bad, 0);
}

TEST(the_summary_counts_every_record_state_byte)
{
    static uint8_t b[BANK];
    struct nvram_sum s;
    uint32_t off = 24;

    v3_bank(b, 4, 1);
    off = v3_rec(b, off, SYS, "a", "1", NVRAM_REC_PRESENT, 0);
    off = v3_rec(b, off, SYS, "a", "1", 0x7E, 0);
    off = v3_rec(b, off, SYS, "a", "1", 0x7C, 0);
    off = v3_rec(b, off, SYS, "a", "1", 0x7C, 0);
    off = v3_rec(b, off, SYS, "a", "1", NVRAM_REC_DELETED, 0);
    off = v3_rec(b, off, SYS, "a", "1", 0x00, 0);
    (void)off;

    nvram_summarize(b, BANK, &s);
    CHECK_EQ(s.total, 6);
    CHECK_EQ(s.present, 1);
    CHECK_EQ(s.st7e, 1);
    CHECK_EQ(s.st7c, 2);
    CHECK_EQ(s.st_other, 2); /* 0xFD and 0x00 */
    CHECK_EQ(s.deleted, 1);
}

TEST(v3_bad_crc_is_reported_and_not_fatal)
{
    static uint8_t b[BANK];
    struct nvram_rec r;
    struct nvram_sum s;
    uint32_t off = 24;

    v3_bank(b, 1, 1);
    off = v3_rec(b, off, SYS, "boot-volume", "BAD:CRC", NVRAM_REC_PRESENT, 0xDEAD);
    off = v3_rec(b, off, COM, "auto-boot", "true", NVRAM_REC_PRESENT, 0);
    (void)off;

    CHECK(nvram_lookup(b, BANK, "boot-volume", &r));
    CHECK(is(&r, "BAD:CRC"));
    CHECK(r.has_crc);
    CHECK(!r.crc_ok);
    CHECK(nvram_lookup(b, BANK, "auto-boot", &r)); /* the walk went on past it */
    CHECK(r.crc_ok);
    nvram_summarize(b, BANK, &s);
    CHECK_EQ(s.err, 0);
    CHECK_EQ(s.total, 2);
    CHECK_EQ(s.crc_bad, 1);
}

TEST(skip_crc_walks_the_same_records_without_a_crc_verdict)
{
    static uint8_t b[BANK];
    struct nvram_iter it;
    struct nvram_rec r;
    uint32_t off = 24, n = 0;

    v3_bank(b, 1, 1);
    off = v3_rec(b, off, SYS, "boot-volume", "BAD:CRC", NVRAM_REC_PRESENT, 0xDEAD);
    off = v3_rec(b, off, COM, "auto-boot", "true", 0x7E, 0);
    (void)off;

    CHECK_EQ(nvram_iter_init(&it, b, BANK), 0);
    CHECK(!it.skip_crc);
    it.skip_crc = true;
    while (nvram_iter_next(&it, &r) > 0) {
        CHECK(!r.has_crc);
        CHECK(!r.crc_ok);
        CHECK_EQ(r.state, n ? 0x7E : NVRAM_REC_PRESENT);
        CHECK(is(&r, n ? "true" : "BAD:CRC"));
        n++;
    }
    CHECK_EQ(n, 2);
}

TEST(v3_bad_record_magic_and_truncation_stop_the_walk_with_an_error)
{
    static uint8_t b[BANK];
    struct nvram_rec r;
    struct nvram_sum s;
    uint32_t off = 24, second;

    v3_bank(b, 1, 1);
    off = v3_rec(b, off, COM, "auto-boot", "true", NVRAM_REC_PRESENT, 0);
    second = off;
    off = v3_rec(b, off, COM, "bootdelay", "0", NVRAM_REC_PRESENT, 0);

    put16(b + second, 0x1234); /* not a record */
    nvram_summarize(b, BANK, &s);
    CHECK_EQ(s.total, 1);
    CHECK_EQ(s.err, -1);
    CHECK_EQ(s.err_off, second);
    CHECK(nvram_lookup(b, BANK, "auto-boot", &r)); /* what came before is kept */

    put16(b + second, 0x55AA);
    put32(b + second + 12, BANK); /* a value longer than the bank */
    nvram_summarize(b, BANK, &s);
    CHECK_EQ(s.total, 1);
    CHECK_EQ(s.err, -1);
    CHECK(!nvram_lookup(b, BANK, "bootdelay", &r));

    memset(b + 24, 0xFF, BANK - 24); /* erased: the end, not an error */
    nvram_summarize(b, BANK, &s);
    CHECK_EQ(s.total, 0);
    CHECK_EQ(s.err, 0);
}

TEST(unknown_guid_is_told_apart)
{
    static uint8_t b[BANK];
    static const uint8_t other[16] = {1, 2, 3};
    struct nvram_rec r;

    v3_bank(b, 1, 1);
    v3_rec(b, 24, other, "x", "y", NVRAM_REC_PRESENT, 0);
    CHECK(nvram_lookup(b, BANK, "x", &r));
    CHECK_EQ(r.part, NVRAM_PART_UNKNOWN);
}

/* A CHRP bank: the 16 byte "nvram" header, adler and generation, the sections from 32. */
static uint32_t chrp_section(uint8_t *b, uint32_t off, const char *name, const char *const *kv, int n)
{
    uint8_t *h = b + off;
    uint32_t len = 16;

    memset(h, 0, 16);
    h[0] = 0x70;
    memcpy(h + 4, name, strlen(name));
    for (int i = 0; i < n; i++) {
        memcpy(b + off + len, kv[i], strlen(kv[i]) + 1);
        len += strlen(kv[i]) + 1;
    }
    len += 1; /* the empty string */
    len = (len + 15) & ~15u;
    put16(h + 2, len / 16);
    return off + len;
}

static void chrp_bank(uint8_t *b, uint32_t gen)
{
    static const char *const common[] = {"auto-boot=true", "bootdelay=3"};
    static const char *const system[] = {"boot-volume=A:B:C"};
    uint32_t end;

    memset(b, 0, BANK);
    memcpy(b + 4, "nvram", 5);
    b[0] = 0x5A;
    put32(b + 20, gen);
    end = chrp_section(b, 32, "common", common, 2);
    end = chrp_section(b, end, "system", system, 1);
    put16(b + 2, end / 16);
    put32(b + 16, nvram_adler32(b + 20, end - 20));
}

TEST(chrp_bank_is_detected_and_parsed)
{
    static uint8_t a[BANK], c[BANK];
    struct nvram_bank banks[2];
    struct nvram_rec r;
    struct nvram_sum s;

    chrp_bank(a, 6);
    chrp_bank(c, 7);
    nvram_bank_probe(a, BANK, &banks[0]);
    nvram_bank_probe(c, BANK, &banks[1]);
    CHECK_EQ(banks[0].fmt, NVRAM_FMT_CHRP);
    CHECK(banks[0].valid);
    CHECK_EQ(banks[0].generation, 6);
    CHECK_EQ(nvram_pick_active(banks, 2), 1);

    CHECK(nvram_lookup(a, BANK, "boot-volume", &r));
    CHECK(is(&r, "A:B:C"));
    CHECK_EQ(r.part, NVRAM_PART_SYSTEM);
    CHECK(!r.has_crc);
    CHECK(nvram_lookup(a, BANK, "bootdelay", &r));
    CHECK(is(&r, "3"));
    CHECK_EQ(r.part, NVRAM_PART_COMMON);
    CHECK(!nvram_lookup(a, BANK, "alt-boot-volume", &r));

    nvram_summarize(a, BANK, &s);
    CHECK_EQ(s.err, 0);
    CHECK_EQ(s.total, 3);
    CHECK_EQ(s.present, 3);
    CHECK(!s.adler_bad);

    a[40] ^= 1; /* a changed byte inside the checksummed range */
    nvram_summarize(a, BANK, &s);
    CHECK(s.adler_bad);
}

TEST(blank_and_foreign_banks_are_not_valid)
{
    static uint8_t b[BANK];
    struct nvram_bank bank;
    struct nvram_iter it;

    memset(b, 0xFF, BANK);
    nvram_bank_probe(b, BANK, &bank);
    CHECK_EQ(bank.fmt, NVRAM_FMT_NONE);
    CHECK(!bank.valid);
    CHECK_EQ(nvram_iter_init(&it, b, BANK), -1);
    memset(b, 0, BANK);
    nvram_bank_probe(b, BANK, &bank);
    CHECK_EQ(bank.fmt, NVRAM_FMT_NONE);
}

TEST(guid_text_forms)
{
    /* the APFS partition type: GPT text 7C3457EF-..., on disk EF 57 34 7C ..., NVRAM text EF57347C-... */
    static const uint8_t apfs[16] = {0xEF, 0x57, 0x34, 0x7C, 0x00, 0x00, 0xAA, 0x11,
                                     0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC};
    static const uint8_t g[16] = {0x78, 0x56, 0x34, 0x12, 0xBC, 0x9A, 0xF0, 0xDE,
                                  0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    char t[BOOTMAC_GUID_TEXT];

    bootmac_fmt_guid(apfs, t);
    CHECK_STR(t, BOOTMAC_ROLE_BOOT);
    bootmac_fmt_gpt_guid(apfs, t);
    CHECK_STR(t, "7C3457EF-0000-11AA-AA11-00306543ECAC");
    bootmac_fmt_gpt_guid(g, t);
    CHECK_STR(t, "12345678-9ABC-DEF0-1122-334455667788");
    bootmac_fmt_guid(g, t);
    CHECK_STR(t, "78563412-BC9A-F0DE-1122-334455667788");
}

TEST(boot_value_is_role_part_vg)
{
    static const uint8_t part[16] = {0x78, 0x56, 0x34, 0x12, 0xBC, 0x9A, 0xF0, 0xDE,
                                     0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    static const uint8_t vg[16] = {0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7,
                                   0xA8, 0xA9, 0xAA, 0xAB, 0xAC, 0xAD, 0xAE, 0xAF};
    char v[BOOTMAC_VALUE_TEXT];

    bootmac_value(part, vg, v);
    CHECK_STR(v, "EF57347C-0000-AA11-AA11-00306543ECAC:78563412-BC9A-F0DE-1122-334455667788:A0A1A2A3-A4A5-A6A7-A8A9-AAABACADAEAF");
    CHECK_EQ(strlen(v), 36 + 1 + 36 + 1 + 36);
}

TEST(boot_value_match_tells_which_field_differs)
{
    const char *part = "78563412-BC9A-F0DE-1122-334455667788", *vg = "A0A1A2A3-A4A5-A6A7-A8A9-AAABACADAEAF";
    const char *all = "ef57347c-0000-aa11-aa11-00306543ecac:78563412-bc9a-f0de-1122-334455667788:a0a1a2a3-a4a5-a6a7-a8a9-aaabacadaeaf";

    CHECK_EQ(bootmac_match(all, part, vg), BOOTMAC_M_ROLE | BOOTMAC_M_PART | BOOTMAC_M_VG);
    CHECK_EQ(bootmac_match(all, part, "A0A1A2A3-A4A5-A6A7-A8A9-AAABACADAEA0"), BOOTMAC_M_ROLE | BOOTMAC_M_PART);
    CHECK_EQ(bootmac_match(all, "78563412-BC9A-F0DE-1122-334455667789", vg), BOOTMAC_M_ROLE | BOOTMAC_M_VG);
    CHECK_EQ(bootmac_match("junk", part, vg), 0);
    CHECK_EQ(bootmac_match("", part, vg), 0);
    /* a longer field is not a match */
    CHECK_EQ(bootmac_match("EF57347C-0000-AA11-AA11-00306543ECAC:78563412-BC9A-F0DE-1122-3344556677889:A0A1A2A3-A4A5-A6A7-A8A9-AAABACADAEAF", part, vg),
             BOOTMAC_M_ROLE | BOOTMAC_M_VG);
}

TEST(match_without_a_vg_never_claims_one)
{
    const char *part = "78563412-BC9A-F0DE-1122-334455667788";
    const char *all = "EF57347C-0000-AA11-AA11-00306543ECAC:78563412-BC9A-F0DE-1122-334455667788:A0A1A2A3-A4A5-A6A7-A8A9-AAABACADAEAF";

    CHECK_EQ(bootmac_match(all, part, NULL), BOOTMAC_M_ROLE | BOOTMAC_M_PART);
    /* the third field alone, no candidate part: that is how the volume group is compared */
    CHECK_EQ(bootmac_match(all, "", "A0A1A2A3-A4A5-A6A7-A8A9-AAABACADAEAF") & BOOTMAC_M_VG, BOOTMAC_M_VG);
}

/* The real boot-volume of the observation ADT bank (/chosen nvram-proxy-data) is 110 characters. */
#define KB_BOOT_VOLUME "EF57347C-0000-AA11-AA11-00306543ECAC:9A28B9BA-4DA7-424F-BD34-5A878BC9F59F:2F000001-0000-4000-8000-AF000000001C"

TEST(value_text_prints_a_whole_boot_volume)
{
    char out[128];
    struct nvram_rec r = {.data = (const uint8_t *)KB_BOOT_VOLUME "\0", .data_len = sizeof KB_BOOT_VOLUME};

    CHECK_EQ(strlen(KB_BOOT_VOLUME), 110);
    nvram_value_text(&r, out, sizeof out);
    CHECK_STR(out, KB_BOOT_VOLUME); /* the VG field is there to the last character */
}

TEST(value_text_marks_a_cut)
{
    char out[16];
    static const uint8_t two_bytes[2] = {0x01, 0x02}, many[20] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20};
    char big[40];
    struct nvram_rec r = {.data = (const uint8_t *)"0123456789ABCDEFGHIJ", .data_len = 20};

    nvram_value_text(&r, out, sizeof out); /* 20 characters into 16 bytes */
    CHECK_STR(out, "0123456789AB...");
    r.data_len = 15; /* exactly fits */
    nvram_value_text(&r, out, sizeof out);
    CHECK_STR(out, "0123456789ABCDE");
    r.data = (const uint8_t *)"abc\0\0\0", r.data_len = 6; /* trailing NULs are not text */
    nvram_value_text(&r, out, sizeof out);
    CHECK_STR(out, "abc");
    r.data = two_bytes, r.data_len = 2;
    nvram_value_text(&r, big, sizeof big);
    CHECK_STR(big, "hex:0102");
    r.data = many, r.data_len = 20; /* hex shows 16 bytes and says there is more */
    nvram_value_text(&r, big, sizeof big);
    CHECK_STR(big, "hex:0102030405060708090a0b0c0d0e0f10...");
}
