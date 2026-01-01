// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Phase 2 of "Boot macOS": the host-only builder of the new NVRAM bank (nvram_build.c). K52: it returns a compact
 * copy of the active v3 bank, only the present (0x7F) records byte for byte, plus the one new record, with
 * generation + 1. Anything it cannot prove about the bank it refuses. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dbg_test.h"
#include "nvram_build.h"
#include "nvram_parse.h"

#define BANK 0x10000u
#define ALT_VAL "EF57347C-0000-AA11-AA11-00306543ECAC:9A28B9BA-4DA7-424F-BD34-5A878BC9F59F:6E3CF178-F642-402F-A0FF-970B977912C5"
#define BOOT_VAL "EF57347C-0000-AA11-AA11-00306543ECAC:9A28B9BA-4DA7-424F-BD34-5A878BC9F59F:2F000001-0000-4000-8000-AF000000001C"
#define ALT_REC (36 + sizeof "alt-boot-volume" + strlen(ALT_VAL))

/* K52: the System and Common GUIDs as raw record bytes. */
static const uint8_t SYS[16] = {0x40, 0xA0, 0xDD, 0xD2, 0x77, 0xF8, 0x43, 0x92, 0xB4, 0xA3, 0x1E, 0x73, 0x04, 0x20, 0x65, 0x16};
static const uint8_t COM[16] = {0x7C, 0x43, 0x61, 0x10, 0xAB, 0x2A, 0x4B, 0xBB, 0xA8, 0x80, 0xFE, 0x41, 0x99, 0x5C, 0x9F, 0x82};
static const uint8_t OB[16] = {0xfd, 0x40, 0x37, 0x08, 0xaa, 0x82, 0x46, 0x78, 0x8a, 0xbd, 0x05, 0x81, 0x76, 0x11, 0x4e, 0x5a}; /* OB_NV_GUID */
static const uint8_t OTH[16] = {0x51, 0x52, 0x53, 0x54, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12}; /* neither: Common to K52 */

enum { SIZE_BANK, SIZE_USED };

struct fx {
    uint8_t b[BANK];
    uint32_t off, gen, sys_cap, com_cap;
    uint32_t psys, pcom; /* bytes of the present (0x7F) records of each class */
    uint32_t asys, acom; /* bytes of the records of each class in every state */
};

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v, p[1] = v >> 8, p[2] = v >> 16, p[3] = v >> 24;
}

static uint32_t get32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static void fx_init(struct fx *x, uint32_t gen)
{
    memset(x, 0, sizeof *x);
    memset(x->b, 0xFF, BANK);
    x->off = 24;
    x->gen = gen;
    x->sys_cap = 0x4000; /* the M5 */
    x->com_cap = 0xC000;
}

/* One record; bytes 3..7 of the header carry a pattern so a byte for byte copy shows. nul = the value is stored
 * with a trailing NUL. */
static void fx_add(struct fx *x, const uint8_t *guid, const char *name, const char *val, uint8_t state, int nul)
{
    uint32_t ns = strlen(name) + 1, ds = strlen(val) + (nul ? 1 : 0), n = 36 + ns + ds;
    uint8_t *r = x->b + x->off;

    memset(r, 0, 36);
    r[0] = 0xAA, r[1] = 0x55;
    r[2] = state;
    r[3] = 0x11, r[4] = 0x22, r[5] = 0x33, r[6] = 0x44, r[7] = 0x55;
    put32(r + 8, ns);
    put32(r + 12, ds);
    memcpy(r + 16, guid, 16);
    memcpy(r + 36, name, ns);
    memcpy(r + 36 + ns, val, ds);
    put32(r + 32, nvram_crc32(r + 36 + ns, ds));
    x->off += n;
    if (guid == SYS) {
        x->asys += n;
        x->psys += state == NVRAM_REC_PRESENT ? n : 0;
    } else {
        x->acom += n;
        x->pcom += state == NVRAM_REC_PRESENT ? n : 0;
    }
}

static void fx_seal(struct fx *x, int size_mode)
{
    memcpy(x->b, "3VVN", 4);
    put32(x->b + 4, size_mode == SIZE_BANK ? BANK : x->off);
    put32(x->b + 8, x->gen);
    x->b[12] = 0xFE, x->b[13] = 0x5A, x->b[14] = 1, x->b[15] = 0;
    put32(x->b + 16, x->sys_cap);
    put32(x->b + 20, x->com_cap);
}

/* The way the real bank looks: present records among superseded ones (0x7C, 0x7E, 0xFD), a record of a GUID that
 * is neither System nor Common. The 0x7E one is the old half of an update: its 0x7F twin follows. 5 present,
 * 3 superseded. */
static void fx_hw(struct fx *x, int size_mode, int nul)
{
    fx_init(x, 188);
    fx_add(x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, nul);
    fx_add(x, COM, "backlight-level", "12345", NVRAM_REC_PRESENT, nul);
    fx_add(x, SYS, "old-thing", "gone", 0x7C, nul);
    fx_add(x, SYS, "auto-boot", "false", 0x7E, nul);
    fx_add(x, SYS, "auto-boot", "true", NVRAM_REC_PRESENT, nul);
    fx_add(x, OTH, "foreign", "x", NVRAM_REC_PRESENT, nul);
    fx_add(x, COM, "old-common", BOOT_VAL, NVRAM_REC_DELETED, nul);
    fx_add(x, COM, "bootdelay", "0", NVRAM_REC_PRESENT, nul);
    fx_seal(x, size_mode);
}

static uint8_t out[BANK];
static struct nvram_build bi;

static int build(const struct fx *x, const char *val)
{
    memset(out, 0xA5, sizeof out);
    return nvram_build_set(x->b, BANK, "alt-boot-volume", val, out, sizeof out, &bi);
}

/* The records of a bank as (offset, length) in walk order. */
static uint32_t walk(const uint8_t *b, uint32_t off[64], uint32_t len[64])
{
    struct nvram_iter it;
    struct nvram_rec r;
    uint32_t n = 0;

    CHECK_EQ(nvram_iter_init(&it, b, BANK), 0);
    while (nvram_iter_next(&it, &r) > 0) {
        off[n] = r.off;
        len[n] = (uint32_t)(r.data - b) + r.data_len - r.off;
        n++;
    }
    return n;
}

/* The image K52 asks for, written down byte by byte: the header with generation + 1, the present records of
 * the fixture in order (the old alt-boot-volume left out), the new record from the template, then 0xFF. */
static uint32_t expect_image(const struct fx *x, uint8_t *e, const char *val, int nul)
{
    uint32_t po[64], pl[64], n = walk(x->b, po, pl), at = 24, ds = strlen(val) + (nul ? 1 : 0);
    uint8_t *r;

    memset(e, 0xFF, BANK);
    memcpy(e, x->b, 24);
    put32(e + 8, x->gen + 1);
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *rec = x->b + po[i];
        int is_alt = !memcmp(rec + 36, "alt-boot-volume", 16) && !memcmp(rec + 16, SYS, 16);

        if (rec[2] != NVRAM_REC_PRESENT || is_alt)
            continue;
        memcpy(e + at, rec, pl[i]);
        at += pl[i];
    }
    r = e + at;
    memset(r, 0, 36);
    r[0] = 0xAA, r[1] = 0x55, r[2] = 0x7F;
    put32(r + 8, 16);
    put32(r + 12, ds);
    memcpy(r + 16, SYS, 16);
    memcpy(r + 36, "alt-boot-volume", 16);
    memcpy(r + 52, val, strlen(val));
    if (nul)
        r[52 + strlen(val)] = 0;
    put32(r + 32, nvram_crc32(r + 52, ds));
    return at;
}

TEST(the_bank_is_a_compact_copy_of_the_present_records_plus_the_new_one)
{
    static struct fx x;
    static uint8_t keep[BANK], want[BANK];
    uint32_t at;

    fx_hw(&x, SIZE_BANK, 0);
    memcpy(keep, x.b, BANK);
    at = expect_image(&x, want, ALT_VAL, 0);
    CHECK_EQ(build(&x, ALT_VAL), NVB_OK);
    CHECK_MEM(x.b, keep, BANK); /* the input is not touched */
    CHECK_MEM(out, want, BANK); /* every byte: header, kept records byte for byte, the new record, 0xFF */

    CHECK_EQ(bi.old_gen, 188);
    CHECK_EQ(bi.new_gen, 189);
    CHECK_EQ(bi.kept, 5);
    CHECK_EQ(bi.dropped, 3);
    CHECK_EQ(bi.replaced, 0);
    CHECK_EQ(bi.rec_off, at);
    CHECK_EQ(bi.rec_len, ALT_REC);
    CHECK_EQ(bi.new_end, at + ALT_REC);
    CHECK_EQ(bi.lay.used_end, x.off);
    CHECK_EQ(bi.lay.sys_bytes, x.psys + ALT_REC);
    CHECK_EQ(bi.lay.com_bytes, x.pcom);
    CHECK(bi.new_end < x.off); /* the superseded records are gone */
}

TEST(the_new_record_follows_the_value_convention_of_boot_volume)
{
    static struct fx x;
    static uint8_t want[BANK];
    struct nvram_rec r;

    fx_hw(&x, SIZE_BANK, 1);
    expect_image(&x, want, ALT_VAL, 1);
    CHECK_EQ(build(&x, ALT_VAL), NVB_OK);
    CHECK_MEM(out, want, BANK);
    CHECK(nvram_lookup(out, BANK, "alt-boot-volume", &r));
    CHECK_EQ(r.data_len, strlen(ALT_VAL) + 1);
    CHECK(r.crc_ok);
}

TEST(the_built_image_parses_as_the_active_bank_with_the_new_value)
{
    static struct fx x;
    struct nvram_bank hb;
    struct nvram_rec r, bv;
    struct nvram_sum s;

    fx_hw(&x, SIZE_BANK, 0);
    CHECK_EQ(build(&x, ALT_VAL), NVB_OK);
    nvram_bank_probe(out, BANK, &hb);
    CHECK_EQ(hb.fmt, NVRAM_FMT_V3);
    CHECK(hb.valid);
    CHECK_EQ(hb.generation, 189);
    CHECK_EQ(out[14], 1);
    nvram_summarize(out, BANK, &s);
    CHECK_EQ(s.err, 0);
    CHECK_EQ(s.crc_bad, 0);
    CHECK_EQ(s.total, 6);
    CHECK_EQ(s.present, 6);
    CHECK(nvram_lookup(out, BANK, "alt-boot-volume", &r));
    CHECK_EQ(r.part, NVRAM_PART_SYSTEM);
    CHECK_EQ(r.data_len, strlen(ALT_VAL));
    CHECK_MEM(r.data, ALT_VAL, strlen(ALT_VAL));
    CHECK(nvram_lookup(x.b, BANK, "boot-volume", &bv));
    CHECK(nvram_lookup(out, BANK, "boot-volume", &r));
    CHECK_EQ(r.data_len, bv.data_len);
    CHECK_MEM(r.data, bv.data, bv.data_len);
}

TEST(an_old_alt_boot_volume_is_dropped_and_the_same_value_is_a_noop)
{
    static struct fx x;
    struct nvram_rec r;
    uint32_t po[64], pl[64], n, alt = 0;

    fx_init(&x, 9);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, SYS, "alt-boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, COM, "bootdelay", "0", NVRAM_REC_PRESENT, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_OK);
    CHECK_EQ(bi.replaced, 1);
    CHECK_EQ(bi.kept, 2);
    CHECK_EQ(bi.dropped, 0);
    n = walk(out, po, pl);
    CHECK_EQ(n, 3);
    for (uint32_t i = 0; i < n; i++)
        alt += !memcmp(out + po[i] + 36, "alt-boot-volume", 16);
    CHECK_EQ(alt, 1); /* one record of that name, the new one: the first one in file order is the answer */
    CHECK(nvram_lookup(out, BANK, "alt-boot-volume", &r));
    CHECK_MEM(r.data, ALT_VAL, strlen(ALT_VAL));

    fx_init(&x, 9);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, SYS, "alt-boot-volume", ALT_VAL, NVRAM_REC_PRESENT, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_NOOP);

    /* a superseded one is not there; a present one of another GUID is a different variable we do not touch */
    fx_init(&x, 9);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, SYS, "alt-boot-volume", ALT_VAL, 0x7C, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_OK);
    CHECK_EQ(bi.replaced, 0);
    CHECK_EQ(bi.dropped, 1);
    fx_init(&x, 9);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, COM, "alt-boot-volume", ALT_VAL, NVRAM_REC_PRESENT, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_E_EXISTS);
}

/* EDK2: 0x7E is "added, in deleted transition". An update cut after the old record was marked and before the new
 * one was committed leaves a 0x7E with no 0x7F twin, and that 0x7E can hold the live value. EDK2's Reclaim keeps it;
 * a compact copy of the 0x7F records would lose the variable, so the builder refuses. */
TEST(a_0x7e_record_with_no_present_twin_is_refused)
{
    static struct fx x;

    /* alone */
    fx_init(&x, 9);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, SYS, "auto-boot", "true", 0x7E, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_E_STATE);

    /* the same name with another GUID is not its twin */
    fx_init(&x, 9);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, SYS, "auto-boot", "true", 0x7E, 0);
    fx_add(&x, COM, "auto-boot", "true", NVRAM_REC_PRESENT, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_E_STATE);

    /* the same GUID with another name is not its twin either */
    fx_init(&x, 9);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, SYS, "auto-boot", "true", 0x7E, 0);
    fx_add(&x, SYS, "auto-boot2", "true", NVRAM_REC_PRESENT, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_E_STATE);

    /* a twin that is itself superseded does not count */
    fx_init(&x, 9);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, SYS, "auto-boot", "true", 0x7E, 0);
    fx_add(&x, SYS, "auto-boot", "true", 0x7C, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_E_STATE);

    /* among clean records, and even when there is nothing to write */
    fx_init(&x, 9);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, SYS, "alt-boot-volume", ALT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, COM, "bootdelay", "0", 0x7E, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_E_STATE);
}

TEST(a_0x7e_record_with_a_present_twin_or_a_0x7c_record_alone_is_fine)
{
    static struct fx x;

    /* iBoot order: the old record first, the new one after it */
    fx_init(&x, 9);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, SYS, "auto-boot", "false", 0x7E, 0);
    fx_add(&x, SYS, "auto-boot", "true", NVRAM_REC_PRESENT, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_OK);
    CHECK_EQ(bi.kept, 2);
    CHECK_EQ(bi.dropped, 1);

    /* the twin before the 0x7E, and a Common one */
    fx_init(&x, 9);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, COM, "bootdelay", "0", NVRAM_REC_PRESENT, 0);
    fx_add(&x, COM, "bootdelay", "1", 0x7E, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_OK);
    CHECK_EQ(bi.dropped, 1);

    /* the variable being written: its 0x7E is replaced together with its 0x7F */
    fx_init(&x, 9);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, SYS, "alt-boot-volume", BOOT_VAL, 0x7E, 0);
    fx_add(&x, SYS, "alt-boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_OK);
    CHECK_EQ(bi.replaced, 1);
    CHECK_EQ(bi.dropped, 1);

    /* 0x7C alone is a record that was replaced for good: nothing to keep */
    fx_init(&x, 9);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, SYS, "gone", "x", 0x7C, 0);
    fx_add(&x, COM, "gone-too", "y", 0x7C, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_OK);
    CHECK_EQ(bi.kept, 1);
    CHECK_EQ(bi.dropped, 2);
}

/* I4: a record whose state byte the builder does not know is copied through unchanged (synthetic records only: 0x3F is EDK II's "added", 0x5A is
 * made up), counted against its class, never dropped and never mistaken for a variable of the same name. */
TEST(a_record_of_an_unknown_state_is_carried_forward_byte_for_byte)
{
    static struct fx x;
    uint32_t po[64], pl[64], qo[64], ql[64], n, m, found = 0;

    fx_init(&x, 9);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, SYS, "synthetic-a", "aaaa", 0x3F, 0);
    fx_add(&x, COM, "synthetic-b", "bbbbbbbb", 0x5A, 0);
    fx_add(&x, COM, "bootdelay", "0", NVRAM_REC_PRESENT, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_OK);
    CHECK_EQ(bi.unknown, 2);
    CHECK_EQ(bi.kept, 4);
    CHECK_EQ(bi.dropped, 0);
    CHECK_EQ(bi.replaced, 0);
    n = walk(x.b, po, pl);
    m = walk(out, qo, ql);
    CHECK_EQ(m, n + 1); /* every record, plus the new one */
    for (uint32_t i = 0; i < n; i++) {
        CHECK_EQ(pl[i], ql[i]);
        CHECK(!memcmp(x.b + po[i], out + qo[i], pl[i])); /* the state byte and the 0x11 0x22 .. pattern too */
        found += x.b[po[i] + 2] == 0x3F || x.b[po[i] + 2] == 0x5A;
    }
    CHECK_EQ(found, 2);
    CHECK(nvram_build_verify_vars(x.b, BANK, out, &(struct nvb_var){SYS, "alt-boot-volume", ALT_VAL}, 1));

    /* an image that lost one of them is not the compact copy */
    {
        static uint8_t bad[BANK];
        uint32_t o2[64], l2[64], k;

        memcpy(bad, out, BANK);
        k = walk(bad, o2, l2);
        CHECK(k > 2);
        memmove(bad + o2[1], bad + o2[2], BANK - o2[2]); /* cut the first unknown record out */
        CHECK(!nvram_build_verify_vars(x.b, BANK, bad, &(struct nvb_var){SYS, "alt-boot-volume", ALT_VAL}, 1));
    }
}

/* M-e of the re-review: an unknown-state record that has the name of a variable being written would stay in the new bank beside the new record. Whether
 * iBoot reads such a state as live is not known (the crate's get_variable returns the FIRST 0x7F record of a key, docs/boot-macos.md; the other states are
 * not described), and if it did, the old value comes first in walk order and wins over ours. So the write is refused (NVB_E_STATE), for a set and for a
 * delete, under any GUID; an unknown-state record of another name is carried as before. */
TEST(an_unknown_state_record_with_the_written_name_refuses_the_write)
{
    static struct fx x;
    struct nvb_var del = {SYS, "alt-boot-volume", NULL};
    struct nvb_var two[2] = {{SYS, "alt-boot-volume", ALT_VAL}, {COM, "bootdelay", "3"}};

    fx_init(&x, 9);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, SYS, "alt-boot-volume", "old-value", 0x3F, 0);
    fx_add(&x, COM, "bootdelay", "0", NVRAM_REC_PRESENT, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_E_STATE);
    CHECK_EQ(nvram_build_vars(x.b, BANK, &del, 1, out, sizeof out, &bi), NVB_E_STATE);
    CHECK_EQ(nvram_build_vars(x.b, BANK, two, 2, out, sizeof out, &bi), NVB_E_STATE); /* one of the set names it */
    two[0].name = "other-var";
    CHECK_EQ(nvram_build_vars(x.b, BANK, two, 2, out, sizeof out, &bi), NVB_OK);      /* the written names are not the unknown record's: it is only carried */
    CHECK_EQ(bi.unknown, 1);

    /* the same name under the other GUID, and a value that is already there: still refused (the state is what is unknown) */
    fx_init(&x, 9);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, COM, "alt-boot-volume", "old-value", 0x5A, 0);
    fx_add(&x, SYS, "alt-boot-volume", ALT_VAL, NVRAM_REC_PRESENT, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_E_STATE);
}

/* the unknown record's bytes count against the class caps: too big for the class is a refusal (no image), not a silent drop */
TEST(a_record_of_an_unknown_state_counts_against_the_cap_and_a_refusal_says_why)
{
    static struct fx x;

    fx_init(&x, 9);
    x.sys_cap = 200;
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, SYS, "synthetic-big", "0123456789012345678901234567890123456789012345678901234567890123456789", 0x3F, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_E_CAP);
}

TEST(a_bank_that_is_not_clean_is_refused)
{
    static struct fx x;
    uint32_t e;

    fx_hw(&x, SIZE_BANK, 0);
    e = x.off;

    x.b[0] = 'X'; /* not a v3 bank */
    CHECK_EQ(build(&x, ALT_VAL), NVB_E_HDR);
    fx_hw(&x, SIZE_BANK, 0);
    x.b[14] = 2; /* version */
    CHECK_EQ(build(&x, ALT_VAL), NVB_E_VERSION);

    fx_hw(&x, SIZE_BANK, 0);
    x.b[24 + 0] = 0x12; /* the first record loses its magic: the walk ends in an error */
    CHECK_EQ(build(&x, ALT_VAL), NVB_E_HDR);

    fx_hw(&x, SIZE_BANK, 0);
    x.b[24 + 36 + 12 + 3] ^= 1; /* a present record with a bad CRC (a value byte) */
    CHECK_EQ(build(&x, ALT_VAL), NVB_E_CRC);

    fx_hw(&x, SIZE_BANK, 0);
    x.b[e + 100] = 0x00; /* something after the end of the records: another region we cannot see */
    CHECK_EQ(build(&x, ALT_VAL), NVB_E_TAIL);

    /* a superseded record with a bad CRC is not carried forward, so it is no reason to refuse */
    fx_hw(&x, SIZE_BANK, 0);
    {
        uint32_t po[64], pl[64];

        walk(x.b, po, pl);
        x.b[po[2] + 36 + sizeof "old-thing"] ^= 1; /* a value byte of old-thing, state 0x7C */
    }
    CHECK_EQ(build(&x, ALT_VAL), NVB_OK);
}

TEST(the_template_must_be_a_system_boot_volume_with_the_k52_guid)
{
    static struct fx x;
    static const uint8_t other_sys[16] = {0x40, 0xA0, 0xDD, 0xD2, 0x71, 0x96, 0x4F, 0x21, 0x8A, 0x49, 0x1F, 0x58, 0xF6, 0x1D, 0x7B, 0xDB};

    fx_init(&x, 3);
    fx_add(&x, SYS, "auto-boot", "true", NVRAM_REC_PRESENT, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_E_NOTEMPLATE);

    fx_init(&x, 3);
    fx_add(&x, COM, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0); /* in the other class */
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_E_NOTEMPLATE);

    fx_init(&x, 3);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_DELETED, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_E_NOTEMPLATE);

    /* it starts like the System GUID and is not it */
    fx_init(&x, 3);
    fx_add(&x, other_sys, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_E_GUID);
}

TEST(only_the_present_bytes_count_against_the_caps)
{
    static struct fx x;
    uint32_t psys, pcom;

    fx_hw(&x, SIZE_BANK, 0);
    psys = x.psys + ALT_REC;
    pcom = x.pcom;
    CHECK(x.asys + ALT_REC > psys && x.acom > pcom); /* every state counted would be more */

    x.sys_cap = psys, x.com_cap = pcom; /* exactly at the caps */
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_OK);

    x.sys_cap = psys - 1;
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_E_CAP);
    CHECK_EQ(bi.lay.system_size, psys - 1);
    CHECK_EQ(bi.lay.sys_bytes, psys);
    CHECK_EQ(bi.lay.common_size, pcom);
    CHECK_EQ(bi.lay.com_bytes, pcom);
    CHECK_EQ(bi.lay.size, BANK);
    CHECK_EQ(bi.lay.used_end, x.off);

    x.sys_cap = psys, x.com_cap = pcom - 1; /* the foreign GUID is Common */
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_E_CAP);
}

TEST(a_full_bank_the_last_generation_and_odd_arguments_are_refused)
{
    static struct fx x;
    char big[200];

    fx_hw(&x, SIZE_BANK, 0);
    x.gen = 0xFFFFFFFFu;
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(build(&x, ALT_VAL), NVB_E_GEN);

    /* the header size field is the limit of the scan: nothing superseded to drop, no room for the record */
    fx_init(&x, 5);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_seal(&x, SIZE_USED);
    CHECK_EQ(build(&x, ALT_VAL), NVB_E_FULL);

    fx_hw(&x, SIZE_BANK, 0);
    CHECK_EQ(nvram_build_set(x.b, BANK, "alt-boot-volume", ALT_VAL, out, BANK - 1, &bi), NVB_E_ARG); /* out too small */
    CHECK_EQ(nvram_build_set(x.b, BANK, "", ALT_VAL, out, sizeof out, &bi), NVB_E_ARG);
    CHECK_EQ(nvram_build_set(x.b, BANK, "alt-boot-volume", "", out, sizeof out, &bi), NVB_E_ARG);
    CHECK_EQ(nvram_build_set(x.b, BANK, "alt-boot-volume", "bad\nvalue", out, sizeof out, &bi), NVB_E_ARG);
    CHECK_EQ(nvram_build_set(x.b, BANK, "alt-boot-volume", ALT_VAL, x.b, BANK, &bi), NVB_E_ARG); /* out aliases the input */
    memset(big, 'A', sizeof big - 1);
    big[sizeof big - 1] = 0;
    CHECK_EQ(nvram_build_set(x.b, BANK, "alt-boot-volume", big, out, sizeof out, &bi), NVB_E_ARG); /* longer than 127 */
}

TEST(the_verifier_rejects_an_image_that_is_not_the_compact_copy)
{
    static struct fx x;
    static uint8_t img[BANK];
    uint32_t at;

    fx_hw(&x, SIZE_BANK, 0);
    CHECK_EQ(build(&x, ALT_VAL), NVB_OK);
    memcpy(img, out, BANK);
    CHECK(nvram_build_verify(x.b, BANK, img, "alt-boot-volume", ALT_VAL));
    at = bi.rec_off;

    img[8] ^= 1; /* generation */
    CHECK(!nvram_build_verify(x.b, BANK, img, "alt-boot-volume", ALT_VAL));
    img[8] ^= 1;
    img[16] ^= 1; /* system_size */
    CHECK(!nvram_build_verify(x.b, BANK, img, "alt-boot-volume", ALT_VAL));
    img[16] ^= 1;
    img[24 + 36 + 12 + 3] ^= 1; /* a value byte of a kept record: it differs and its CRC fails */
    CHECK(!nvram_build_verify(x.b, BANK, img, "alt-boot-volume", ALT_VAL));
    img[24 + 36 + 12 + 3] ^= 1;
    img[at + 3] = 1; /* a header byte K52 says is 0 */
    CHECK(!nvram_build_verify(x.b, BANK, img, "alt-boot-volume", ALT_VAL));
    img[at + 3] = 0;
    img[at + 36 + 16] ^= 1; /* a byte of the new value */
    CHECK(!nvram_build_verify(x.b, BANK, img, "alt-boot-volume", ALT_VAL));
    img[at + 36 + 16] ^= 1;
    img[BANK - 1] = 0; /* the rest must be erased */
    CHECK(!nvram_build_verify(x.b, BANK, img, "alt-boot-volume", ALT_VAL));
    img[BANK - 1] = 0xFF;
    CHECK(!nvram_build_verify(x.b, BANK, img, "alt-boot-volume", BOOT_VAL)); /* another value */
    CHECK(nvram_build_verify(x.b, BANK, img, "alt-boot-volume", ALT_VAL));
}

TEST(the_next_bank_in_the_ring_is_the_target_only_when_it_is_the_oldest)
{
    struct nvram_bank b[12];
    static const uint32_t gens[12] = {181, 182, 183, 184, 185, 186, 187, 188, 177, 178, 179, 180}; /* the M5, 2026-11-07 */

    for (int i = 0; i < 12; i++)
        b[i] = (struct nvram_bank){.fmt = NVRAM_FMT_V3, .valid = true, .generation = gens[i], .size = BANK, .state = 0xFE};
    CHECK_EQ(nvram_pick_target(b, 12, 7), 8);

    b[8].generation = 189; /* after the write: bank8 is the active one */
    CHECK_EQ(nvram_pick_target(b, 12, 8), 9);

    b[8].generation = 177;
    b[8].fmt = NVRAM_FMT_NONE, b[8].valid = false; /* a blank next bank is fine */
    CHECK_EQ(nvram_pick_target(b, 12, 7), 8);

    b[8] = (struct nvram_bank){.fmt = NVRAM_FMT_V3, .valid = true, .generation = 177, .size = BANK};
    b[10].generation = 100; /* the next one is not the oldest: the ring is not what we think */
    CHECK_EQ(nvram_pick_target(b, 12, 7), -1);
    b[10].generation = 179;
    b[8].generation = 190; /* newer than the active one */
    CHECK_EQ(nvram_pick_target(b, 12, 7), -1);

    b[8].generation = 188; /* a tie with the active one */
    CHECK_EQ(nvram_pick_target(b, 12, 7), -1);
    CHECK_EQ(nvram_pick_target(b, 12, -1), -1);
    CHECK_EQ(nvram_pick_target(b, 12, 12), -1);
    CHECK_EQ(nvram_pick_target(b, 1, 0), -1);
    CHECK_EQ(nvram_pick_target(b, 0, 0), -1);

    b[8] = (struct nvram_bank){.fmt = NVRAM_FMT_V3, .valid = true, .generation = 177, .size = BANK};
    b[3].generation = 200; /* another bank is newer than the active one: gen + 1 would not win */
    CHECK_EQ(nvram_pick_target(b, 12, 7), -1);
    b[3].generation = 184;
    b[7].fmt = NVRAM_FMT_CHRP; /* the active one is not v3 */
    CHECK_EQ(nvram_pick_target(b, 12, 7), -1);
}

TEST(the_token_changes_with_every_part_of_the_plan)
{
    static uint8_t img[BANK];
    uint32_t t0, t;

    memset(img, 0xFF, sizeof img);
    t0 = nvram_plan_token(7, 188, 8, 189, img, BANK);
    CHECK(t0 != 0);
    CHECK_EQ(nvram_plan_token(7, 188, 8, 189, img, BANK), t0);
    CHECK(nvram_plan_token(6, 188, 8, 189, img, BANK) != t0);
    CHECK(nvram_plan_token(7, 187, 8, 189, img, BANK) != t0);
    CHECK(nvram_plan_token(7, 188, 9, 189, img, BANK) != t0);
    CHECK(nvram_plan_token(7, 188, 8, 190, img, BANK) != t0);
    img[BANK - 1] = 0xFE;
    t = nvram_plan_token(7, 188, 8, 189, img, BANK);
    CHECK(t != t0);
    img[BANK - 1] = 0xFF;
    img[100] = 0;
    CHECK(nvram_plan_token(7, 188, 8, 189, img, BANK) != t0);
    CHECK(nvram_plan_token(7, 188, 8, 189, img, BANK) != t);
}

/* ---- many variables in one compact copy (nvram_build_vars), of any GUID ---- */

static uint8_t fix[BANK]; /* the sanitized bank of the real capture: gen 187, 43 present records */

static void load_fix(void)
{
    FILE *f = fopen("fixtures/nvram-bank-sanitized.bin", "rb");

    CHECK(f != NULL);
    if (!f)
        exit(1);
    CHECK_EQ(fread(fix, 1, BANK, f), BANK);
    fclose(f);
}

static int vbuild(const uint8_t *act, const struct nvb_var *v, uint32_t n)
{
    memset(out, 0xA5, sizeof out);
    return nvram_build_vars(act, BANK, v, n, out, sizeof out, &bi);
}

static bool is_ob(const uint8_t *b, const struct nvram_rec *r, const char *name)
{
    return !memcmp(b + r->off + 16, OB, 16) && r->name_len == strlen(name) && !memcmp(r->name, name, r->name_len);
}

/* how many present records of the bank are the variable of OB named name */
static uint32_t count_ob(const uint8_t *b, const char *name)
{
    struct nvram_iter it;
    struct nvram_rec r;
    uint32_t n = 0;

    CHECK_EQ(nvram_iter_init(&it, b, BANK), 0);
    while (nvram_iter_next(&it, &r) > 0)
        n += r.state == NVRAM_REC_PRESENT && is_ob(b, &r, name);
    return n;
}

static bool ob_value(const uint8_t *b, const char *name, const char *want)
{
    struct nvram_rec r;

    return nvram_lookup(b, BANK, name, &r) && r.data_len >= strlen(want) && !memcmp(r.data, want, strlen(want));
}

TEST(vars_add_to_real_bank)
{
    static uint32_t po[64], pl[64], oo[64], ol[64];
    struct nvb_var v = {OB, "ob-autoboot", "1"};
    struct nvram_rec a, b;
    uint32_t n, m;

    load_fix();
    CHECK_EQ(vbuild(fix, &v, 1), NVB_OK);
    CHECK_EQ(bi.kept, 43);
    CHECK_EQ(bi.old_gen, 187);
    CHECK_EQ(bi.new_gen, 188);
    CHECK_EQ(bi.replaced, 0);
    CHECK(nvram_build_verify_vars(fix, BANK, out, &v, 1));
    /* every present record of fix appears in out byte for byte and in order, then ob-autoboot */
    n = walk(fix, po, pl);
    m = walk(out, oo, ol);
    CHECK_EQ(n, 43);
    CHECK_EQ(m, n + 1);
    for (uint32_t i = 0; i < n; i++) {
        CHECK_EQ(pl[i], ol[i]);
        CHECK_MEM(fix + po[i], out + oo[i], pl[i]);
    }
    CHECK_EQ(count_ob(out, "ob-autoboot"), 1);
    CHECK(ob_value(out, "ob-autoboot", "1"));
    CHECK_EQ(bi.rec_off, oo[n]);
    CHECK_EQ(bi.rec_len, ol[n]);
    CHECK(nvram_lookup(fix, BANK, "boot-volume", &a));
    CHECK(nvram_lookup(out, BANK, "boot-volume", &b));
    CHECK_EQ(a.data_len, b.data_len);
    CHECK_MEM(a.data, b.data, a.data_len);
}

TEST(vars_replace)
{
    static struct fx x;
    struct nvb_var v = {OB, "ob-autoboot", "1"};

    fx_init(&x, 188);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, OB, "ob-autoboot", "0", NVRAM_REC_PRESENT, 0);
    fx_add(&x, COM, "bootdelay", "0", NVRAM_REC_PRESENT, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(vbuild(x.b, &v, 1), NVB_OK);
    CHECK_EQ(bi.replaced, 1);
    CHECK_EQ(bi.kept, 2);
    CHECK_EQ(count_ob(out, "ob-autoboot"), 1);
    CHECK(ob_value(out, "ob-autoboot", "1"));
    CHECK(!ob_value(out, "ob-autoboot", "0"));
    CHECK(nvram_build_verify_vars(x.b, BANK, out, &v, 1));
}

TEST(vars_delete)
{
    static struct fx x;
    struct nvb_var v = {OB, "ob-autoboot", NULL};

    fx_init(&x, 188);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, OB, "ob-autoboot", "0", NVRAM_REC_PRESENT, 0);
    fx_add(&x, COM, "bootdelay", "0", NVRAM_REC_PRESENT, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(vbuild(x.b, &v, 1), NVB_OK);
    CHECK_EQ(count_ob(out, "ob-autoboot"), 0);
    CHECK_EQ(bi.kept, 2);
    CHECK_EQ(bi.replaced, 1);
    CHECK_EQ(bi.rec_len, 0);
    CHECK_EQ(bi.new_end, bi.rec_off);
    CHECK(nvram_build_verify_vars(x.b, BANK, out, &v, 1));
    /* deleting one that is not there: nothing to write */
    load_fix();
    CHECK_EQ(vbuild(fix, &v, 1), NVB_NOOP);
}

TEST(vars_noop)
{
    static struct fx x;
    struct nvb_var v = {OB, "ob-autoboot", "0"};
    static uint8_t a5[BANK];

    fx_init(&x, 188);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 1);
    fx_add(&x, OB, "ob-autoboot", "0", NVRAM_REC_PRESENT, 1); /* stored with its NUL: the same value */
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(vbuild(x.b, &v, 1), NVB_NOOP);
    memset(a5, 0xA5, sizeof a5);
    CHECK_MEM(out, a5, BANK);
}

TEST(vars_two_in_one)
{
    struct nvb_var v[2] = {{OB, "ob-default", "esp:184DEB02-0000-4000-8000-000000000000"}, {OB, "ob-autoboot", "1"}};
    struct nvram_rec r;
    uint32_t po[64], pl[64];

    load_fix();
    CHECK_EQ(vbuild(fix, v, 2), NVB_OK);
    CHECK_EQ(bi.new_gen, 188); /* one generation step for both */
    CHECK_EQ(bi.kept, 43);
    CHECK_EQ(walk(out, po, pl), 45);
    CHECK(ob_value(out, "ob-default", "esp:184DEB02-0000-4000-8000-000000000000"));
    CHECK(ob_value(out, "ob-autoboot", "1"));
    CHECK(nvram_build_verify_vars(fix, BANK, out, v, 2));
    CHECK(nvram_lookup(out, BANK, "ob-autoboot", &r));
    CHECK_EQ(r.off, bi.rec_off + bi.rec_len - (36 + sizeof "ob-autoboot" + 1)); /* in the order given: the last var is last */
}

TEST(vars_idle_one_stays_where_it_is)
{
    static struct fx x;
    struct nvb_var v[2] = {{OB, "ob-autoboot", "0"}, {OB, "ob-default", "macos"}};
    uint32_t po[64], pl[64], oo[64], ol[64];

    fx_init(&x, 188);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, OB, "ob-autoboot", "0", NVRAM_REC_PRESENT, 0); /* already so */
    fx_add(&x, COM, "bootdelay", "0", NVRAM_REC_PRESENT, 0);
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(vbuild(x.b, v, 2), NVB_OK);
    CHECK_EQ(bi.replaced, 0);
    CHECK_EQ(bi.kept, 3);
    CHECK_EQ(walk(x.b, po, pl), 3);
    CHECK_EQ(walk(out, oo, ol), 4);
    for (uint32_t i = 0; i < 3; i++)
        CHECK_MEM(x.b + po[i], out + oo[i], pl[i]); /* including ob-autoboot, at its old place */
    CHECK(nvram_build_verify_vars(x.b, BANK, out, v, 2));
}

TEST(vars_cap)
{
    static struct fx x;
    struct nvb_var v = {OB, "ob-autoboot", "1"};
    char pad[400];

    memset(pad, 'p', sizeof pad - 1);
    pad[sizeof pad - 1] = 0;
    fx_init(&x, 188);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, COM, "filler", pad, NVRAM_REC_PRESENT, 0);
    /* the Common class: common_size - 10 bytes present, the ob-autoboot record is 36 + 12 + 1 = 49 bytes */
    x.com_cap = x.pcom + 10;
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(vbuild(x.b, &v, 1), NVB_E_CAP);
    CHECK(bi.lay.com_bytes > bi.lay.common_size);
    CHECK_EQ(bi.lay.com_bytes, x.pcom + 49);
    x.com_cap = x.pcom + 49; /* a cap that holds it exactly is accepted */
    fx_seal(&x, SIZE_BANK);
    CHECK_EQ(vbuild(x.b, &v, 1), NVB_OK);
}

TEST(vars_arguments_and_conflicts)
{
    static struct fx x;
    struct nvb_var v[NVB_VARS_MAX + 1] = {{OB, "ob-a", "1"}, {OB, "ob-b", "1"}, {OB, "ob-c", "1"}, {OB, "ob-d", "1"}, {OB, "ob-e", "1"}};

    load_fix();
    CHECK_EQ(vbuild(fix, v, 0), NVB_E_ARG);
    CHECK_EQ(vbuild(fix, v, NVB_VARS_MAX + 1), NVB_E_ARG);
    CHECK_EQ(vbuild(fix, v, NVB_VARS_MAX), NVB_OK);
    v[1].name = "ob-a";
    CHECK_EQ(vbuild(fix, v, 2), NVB_E_ARG); /* one name twice */
    v[1].name = "ob-b";
    v[1].guid = NULL;
    CHECK_EQ(vbuild(fix, v, 2), NVB_E_ARG);
    v[1].guid = OB;
    v[1].value = "bad\nvalue";
    CHECK_EQ(vbuild(fix, v, 2), NVB_E_ARG);
    CHECK_EQ(nvram_build_vars(fix, BANK, v, 1, out, BANK - 1, &bi), NVB_E_ARG);
    /* a present record of that name under another GUID is not overwritten, not shadowed */
    fx_init(&x, 188);
    fx_add(&x, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
    fx_add(&x, OTH, "ob-autoboot", "x", NVRAM_REC_PRESENT, 0);
    fx_seal(&x, SIZE_BANK);
    v[0].name = "ob-autoboot";
    CHECK_EQ(vbuild(x.b, v, 1), NVB_E_EXISTS);
    v[0].value = NULL;
    CHECK_EQ(vbuild(x.b, v, 1), NVB_E_EXISTS);
    /* and the verifier says no to an image that would shadow it: the same image made from the bank without that record */
    {
        static struct fx y;
        static uint8_t img[BANK];

        fx_init(&y, 188);
        fx_add(&y, SYS, "boot-volume", BOOT_VAL, NVRAM_REC_PRESENT, 0);
        fx_seal(&y, SIZE_BANK);
        v[0].value = "1";
        CHECK_EQ(vbuild(y.b, v, 1), NVB_OK);
        memcpy(img, out, BANK);
        CHECK(nvram_build_verify_vars(y.b, BANK, img, v, 1));
        CHECK(!nvram_build_verify_vars(x.b, BANK, img, v, 1));
    }
}

TEST(vars_verify_rejects_what_is_not_the_copy)
{
    struct nvb_var v = {OB, "ob-autoboot", "1"}, w = {OB, "ob-autoboot", "0"}, d = {OB, "ob-autoboot", NULL};
    static uint8_t bad[BANK];

    load_fix();
    CHECK_EQ(vbuild(fix, &v, 1), NVB_OK);
    CHECK(!nvram_build_verify_vars(fix, BANK, out, &w, 1)); /* another value */
    CHECK(!nvram_build_verify_vars(fix, BANK, out, &d, 1)); /* a delete that was not done */
    memcpy(bad, out, BANK);
    bad[24 + 40] ^= 1; /* a byte of a kept record */
    CHECK(!nvram_build_verify_vars(fix, BANK, bad, &v, 1));
    memcpy(bad, out, BANK);
    bad[BANK - 1] = 0;
    CHECK(!nvram_build_verify_vars(fix, BANK, bad, &v, 1));
}

/* CRC of the private sanitized bank fixture the golden values in altboot_unchanged were taken from */
#define FIX_PRIVATE_CRC 0xf0132293u

TEST(altboot_unchanged)
{
    /* the image nvram_build_set() made of the real bank before the builder took many variables */
    load_fix();
    memset(out, 0xA5, sizeof out);
    CHECK_EQ(nvram_build_set(fix, BANK, "alt-boot-volume", ALT_VAL, out, sizeof out, &bi), NVB_OK);
    if (nvram_crc32(fix, BANK) == FIX_PRIVATE_CRC) {
        /* the maintainer's sanitized capture: the golden image of the fixture with its synthetic boot-volume GUIDs; kept/offsets unchanged */
        CHECK_EQ(nvram_crc32(out, BANK), 0xbcabaf40);
        CHECK_EQ(bi.kept, 43);
        CHECK_EQ(bi.new_gen, 188);
        CHECK_EQ(bi.rec_off, 9762);
        CHECK_EQ(bi.rec_len, 162);
        CHECK_EQ(bi.new_end, 9924);
    } else {
        /* any other fixture (a public synthetic bank): the golden values above belong to the private capture, so check what follows
         * from the fixture itself: the image is deterministic (a second build is byte-identical), the generation steps by one, the new
         * record ends where the layout says, and the copy verifies */
        static uint8_t again[BANK];

        memcpy(again, out, BANK);
        memset(out, 0x5A, sizeof out);
        CHECK_EQ(nvram_build_set(fix, BANK, "alt-boot-volume", ALT_VAL, out, sizeof out, &bi), NVB_OK);
        CHECK(!memcmp(again, out, BANK));
        CHECK_EQ(bi.new_gen, bi.old_gen + 1);
        CHECK_EQ(bi.new_end, bi.rec_off + bi.rec_len);
    }
    CHECK(nvram_build_verify(fix, BANK, out, "alt-boot-volume", ALT_VAL));
}
