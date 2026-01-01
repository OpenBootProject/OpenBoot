// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* _DSM region table (gap G-4): the input image DxgkCbEvalAcpiMethod gets, the parse of the two replies, and the fetch
 * sequence on a fake evaluator. Every reply a firmware or Windows could send that is "almost right" must end as absent regions
 * (Review Focus 3), never as a partial table. */
#include <stdio.h>
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_dsm.h"

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, (uint16_t)v); put16(p + 2, (uint16_t)(v >> 16)); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }
static uint64_t get64(const uint8_t *p)
{
    uint64_t v = 0;

    for (int i = 7; i >= 0; i--)
        v = v << 8 | p[i];
    return v;
}

/* ---- input bytes -------------------------------------------------------------------------------------------------------------- */

static const uint8_t uuid_img[16] = {0x6a, 0x16, 0x54, 0xb9, 0x11, 0x92, 0xdc, 0x4c, 0x90, 0x67, 0xcb, 0xfb, 0x6b, 0xa8, 0x02, 0x48};

/* the expected image, written out by hand from acpiioct.h (sig 'CieA' = 0x43696541, name (ULONG)('MSD_') = 0x4d53445f, entries
 * {u16 Type, u16 DataLength, data} with stride 4 + max(4, DataLength)) */
static void expect_input(uint8_t *e, uint32_t function, unsigned nargs)
{
    memset(e, 0, 64);
    put32(e + 0, 0x43696541u);
    put32(e + 4, 0x4d53445fu);
    put32(e + 8, nargs == 4 ? 44 : 36);
    put32(e + 12, nargs);
    put16(e + 16, 2);  /* BUFFER */
    put16(e + 18, 16);
    memcpy(e + 20, uuid_img, 16);
    put16(e + 36, 0);  /* INTEGER: revision */
    put16(e + 38, 4);
    put32(e + 40, 1);
    put16(e + 44, 0);  /* INTEGER: function */
    put16(e + 46, 4);
    put32(e + 48, function);
    if (nargs == 4) {
        put16(e + 52, 3); /* PACKAGE, empty: DataLength 0, the entry still takes 4 bytes of padding */
        put16(e + 54, 0);
    }
}

TEST(dsm_input_four_args_bytes) {
    uint8_t buf[96], exp[64];
    size_t n;

    memset(buf, 0xaa, sizeof buf);
    n = agx_dsm_build_input(buf, sizeof buf, 1, 4);
    CHECK_EQ(n, 60);
    expect_input(exp, 1, 4);
    CHECK_MEM(buf, exp, 60);
    CHECK_EQ(buf[60], 0xaa); /* nothing written past the image */
    n = agx_dsm_build_input(buf, sizeof buf, 0, 4);
    CHECK_EQ(n, 60);
    expect_input(exp, 0, 4);
    CHECK_MEM(buf, exp, 60);
}

TEST(dsm_input_three_args_bytes) {
    uint8_t buf[96], exp[64];
    size_t n;

    memset(buf, 0xaa, sizeof buf);
    n = agx_dsm_build_input(buf, sizeof buf, 1, 3);
    CHECK_EQ(n, 52);
    expect_input(exp, 1, 3);
    CHECK_MEM(buf, exp, 52);
    CHECK_EQ(buf[52], 0xaa);
}

TEST(dsm_input_refuses_a_small_buffer_and_a_bad_argument_count) {
    uint8_t buf[96];

    memset(buf, 0xaa, sizeof buf);
    CHECK_EQ(agx_dsm_build_input(buf, 59, 1, 4), 0);
    CHECK_EQ(agx_dsm_build_input(buf, 51, 1, 3), 0);
    CHECK_EQ(agx_dsm_build_input(buf, 0, 1, 4), 0);
    CHECK_EQ(agx_dsm_build_input(buf, sizeof buf, 1, 2), 0);
    CHECK_EQ(agx_dsm_build_input(buf, sizeof buf, 1, 5), 0);
    CHECK_EQ(agx_dsm_build_input(NULL, 96, 1, 4), 0);
    CHECK_EQ(buf[0], 0xaa); /* nothing was written by any refusal */
    CHECK_EQ(buf[58], 0xaa);
}

/* ACPI ToUUID of the string, as the local Ssdt.c precedent (mDsmMethod) writes it: the first three groups byte-reversed, the rest in order */
static void touuid(const char *s, uint8_t out[16])
{
    unsigned v[16], n = 0;
    char hex[40];

    for (; *s; s++)
        if (*s != '-')
            hex[n++] = *s;
    hex[n] = 0;
    CHECK_EQ(n, 32);
    for (unsigned i = 0; i < 16; i++) {
        char b[3] = {hex[2 * i], hex[2 * i + 1], 0};
        sscanf(b, "%x", &v[i]);
    }
    for (unsigned i = 0; i < 4; i++)
        out[i] = (uint8_t)v[3 - i];
    out[4] = (uint8_t)v[5];
    out[5] = (uint8_t)v[4];
    out[6] = (uint8_t)v[7];
    out[7] = (uint8_t)v[6];
    for (unsigned i = 8; i < 16; i++)
        out[i] = (uint8_t)v[i];
}

TEST(dsm_uuid_is_the_touuid_image) {
    uint8_t t[16], vec[16], vec_exp[16] = {0xdd, 0xcc, 0xbb, 0xaa, 0xff, 0xee, 0x22, 0x11, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0x00};

    touuid("aabbccdd-eeff-1122-3344-556677889900", vec); /* the vector of recon-gap-G-4 section 5 */
    CHECK_MEM(vec, vec_exp, 16);
    touuid("b954166a-9211-4cdc-9067-cbfb6ba80248", t);
    CHECK_MEM(agx_dsm_uuid, t, 16);
    CHECK_MEM(agx_dsm_uuid, uuid_img, 16);
    CHECK_EQ(AGX_DSM_REVISION, 1);
}

/* ---- output parse ------------------------------------------------------------------------------------------------------------- */

static uint8_t out[256];

/* a well-formed function-1 reply: BoeA, Length 160, Count 1, BUFFER of 144 bytes, nine {base, size} pairs */
static void good_regions(void)
{
    memset(out, 0, sizeof out);
    put32(out + 0, 0x426f6541u);
    put32(out + 4, 160);
    put32(out + 8, 1);
    put16(out + 12, 2);
    put16(out + 14, 144);
    for (unsigned i = 0; i < 9; i++) {
        put64(out + 16 + 16 * i, 0x10bfff20000ull + 0x100000000ull * i + i);
        put64(out + 24 + 16 * i, 0x4000ull * (i + 1));
    }
}

static void check_absent(const struct agx_regions *r)
{
    CHECK(!r->present);
    for (unsigned i = 0; i < AGX_REGIONS; i++) {
        CHECK_EQ(r->base[i], 0);
        CHECK_EQ(r->size[i], 0);
    }
}

TEST(dsm_parse_regions_reads_nine_pairs_le) {
    struct agx_regions r;

    memset(&r, 0xff, sizeof r);
    good_regions();
    CHECK_EQ(agx_dsm_parse_regions(out, 160, &r), AGX_OK);
    CHECK(r.present);
    for (unsigned i = 0; i < 9; i++) {
        CHECK_EQ(r.base[i], 0x10bfff20000ull + 0x100000000ull * i + i);
        CHECK_EQ(r.size[i], 0x4000ull * (i + 1));
    }
    CHECK_EQ(AGX_RG_HANDOFF, 0);
    CHECK_EQ(AGX_RG_GPU_REGION, 3);
    CHECK_EQ(AGX_RG_RTKIT_PRIVATE_VM, 8);
    CHECK_EQ(AGX_REGIONS, 9);
    /* a larger caller buffer than the reply is fine: Length (160) <= len (256) */
    memset(&r, 0, sizeof r);
    CHECK_EQ(agx_dsm_parse_regions(out, sizeof out, &r), AGX_OK);
    CHECK(r.present);
    CHECK_EQ(r.base[AGX_RG_HANDOFF], 0x10bfff20000ull);
    CHECK_EQ(r.size[AGX_RG_HANDOFF], 0x4000ull);
}

TEST(dsm_parse_regions_rejects_datalength_143) {
    struct agx_regions r;

    good_regions();
    put16(out + 14, 143);
    memset(&r, 0xff, sizeof r);
    CHECK_EQ(agx_dsm_parse_regions(out, 160, &r), AGX_EINVAL);
    check_absent(&r);
    good_regions();
    put16(out + 14, 145); /* too long is as wrong as too short */
    CHECK_EQ(agx_dsm_parse_regions(out, 160, &r), AGX_EINVAL);
    check_absent(&r);
}

TEST(dsm_parse_regions_rejects_a_length_larger_than_the_buffer) {
    struct agx_regions r;

    good_regions();
    put32(out + 4, 164); /* claims more than the buffer the caller owns */
    memset(&r, 0xff, sizeof r);
    CHECK_EQ(agx_dsm_parse_regions(out, 160, &r), AGX_EINVAL);
    check_absent(&r);
    good_regions();
    CHECK_EQ(agx_dsm_parse_regions(out, 159, &r), AGX_EINVAL); /* the buffer itself is shorter than the entry */
    check_absent(&r);
    /* Length smaller than the bytes it claims (the entry says 144 data bytes, Length ends 8 early) */
    good_regions();
    put32(out + 4, 152);
    CHECK_EQ(agx_dsm_parse_regions(out, 160, &r), AGX_EINVAL);
    check_absent(&r);
    good_regions();
    put32(out + 4, 0);
    CHECK_EQ(agx_dsm_parse_regions(out, 160, &r), AGX_EINVAL);
    check_absent(&r);
    CHECK_EQ(agx_dsm_parse_regions(out, 11, &r), AGX_EINVAL); /* not even the header */
    check_absent(&r);
    CHECK_EQ(agx_dsm_parse_regions(NULL, 160, &r), AGX_EINVAL);
    check_absent(&r);
}

TEST(dsm_parse_regions_rejects_a_wrong_signature_or_count) {
    struct agx_regions r;

    good_regions();
    put32(out + 0, 0x42696541u); /* 'BieA' */
    memset(&r, 0xff, sizeof r);
    CHECK_EQ(agx_dsm_parse_regions(out, 160, &r), AGX_EINVAL);
    check_absent(&r);
    good_regions();
    put32(out + 8, 0);
    CHECK_EQ(agx_dsm_parse_regions(out, 160, &r), AGX_EINVAL);
    check_absent(&r);
    good_regions();
    put32(out + 8, 2);
    CHECK_EQ(agx_dsm_parse_regions(out, 160, &r), AGX_EINVAL);
    check_absent(&r);
    good_regions();
    put16(out + 12, 0); /* an INTEGER entry where the BUFFER should be */
    CHECK_EQ(agx_dsm_parse_regions(out, 160, &r), AGX_EINVAL);
    check_absent(&r);
    good_regions();
    put16(out + 12, 3); /* PACKAGE: the 18-integer form of the old design is not accepted */
    CHECK_EQ(agx_dsm_parse_regions(out, 160, &r), AGX_EINVAL);
    check_absent(&r);
}

TEST(dsm_parse_query_accepts_integer_and_buffer_forms) {
    uint64_t mask = 0xdead;

    /* Buffer(1) {0x03}: what function 0 of the project _DSM returns (G-4, design 14 item 5) */
    memset(out, 0, sizeof out);
    put32(out + 0, 0x426f6541u);
    put32(out + 4, 20);
    put32(out + 8, 1);
    put16(out + 12, 2);
    put16(out + 14, 1);
    out[16] = 0x03;
    CHECK_EQ(agx_dsm_parse_query(out, 24, &mask), AGX_OK);
    CHECK_EQ(mask, 3);
    /* Buffer(8): little-endian, higher bytes kept */
    put32(out + 4, 24);
    put16(out + 14, 8);
    memcpy(out + 16, "\x07\x01\x00\x00\x00\x00\x00\x80", 8);
    CHECK_EQ(agx_dsm_parse_query(out, 24, &mask), AGX_OK);
    CHECK_EQ(mask, 0x8000000000000107ull);
    /* INTEGER (32-bit ULONG) */
    memset(out, 0, sizeof out);
    put32(out + 0, 0x426f6541u);
    put32(out + 4, 20);
    put32(out + 8, 1);
    put16(out + 12, 0);
    put16(out + 14, 4);
    put32(out + 16, 0x13);
    CHECK_EQ(agx_dsm_parse_query(out, 24, &mask), AGX_OK);
    CHECK_EQ(mask, 0x13);
}

TEST(dsm_parse_query_rejects_missing_bits_and_malformed_replies) {
    uint64_t mask = 0;

    memset(out, 0, sizeof out);
    put32(out + 0, 0x426f6541u);
    put32(out + 4, 20);
    put32(out + 8, 1);
    put16(out + 12, 2);
    put16(out + 14, 1);
    out[16] = 0x01; /* function 1 not advertised */
    CHECK_EQ(agx_dsm_parse_query(out, 24, &mask), AGX_EINVAL);
    CHECK_EQ(mask, 1); /* a well-formed reply still reports what it said, for the log */
    out[16] = 0x02; /* bit 0 clear: "no function other than 0" */
    CHECK_EQ(agx_dsm_parse_query(out, 24, &mask), AGX_EINVAL);
    out[16] = 0x03;
    CHECK_EQ(agx_dsm_parse_query(out, 24, &mask), AGX_OK);
    put16(out + 14, 9); /* a buffer wider than 8 bytes is not a bitfield we read */
    put32(out + 4, 25);
    CHECK_EQ(agx_dsm_parse_query(out, 28, &mask), AGX_EINVAL);
    put16(out + 14, 0);
    put32(out + 4, 20);
    CHECK_EQ(agx_dsm_parse_query(out, 24, &mask), AGX_EINVAL);
    put16(out + 14, 1);
    put32(out + 4, 16); /* Length ends before the data it claims */
    CHECK_EQ(agx_dsm_parse_query(out, 24, &mask), AGX_EINVAL);
    put32(out + 4, 20);
    put32(out + 4, 28); /* Length beyond the buffer */
    CHECK_EQ(agx_dsm_parse_query(out, 24, &mask), AGX_EINVAL);
    put32(out + 4, 20);
    put32(out + 8, 2);
    CHECK_EQ(agx_dsm_parse_query(out, 24, &mask), AGX_EINVAL);
    put32(out + 8, 1);
    put32(out + 0, 0x43696541u);
    CHECK_EQ(agx_dsm_parse_query(out, 24, &mask), AGX_EINVAL);
    put32(out + 0, 0x426f6541u);
    put16(out + 12, 0); /* INTEGER must be 4 bytes */
    put16(out + 14, 1);
    CHECK_EQ(agx_dsm_parse_query(out, 24, &mask), AGX_EINVAL);
    put16(out + 12, 1); /* STRING */
    put16(out + 14, 4);
    CHECK_EQ(agx_dsm_parse_query(out, 24, &mask), AGX_EINVAL);
    CHECK_EQ(agx_dsm_parse_query(out, 11, &mask), AGX_EINVAL);
    CHECK_EQ(agx_dsm_parse_query(out, 24, NULL), AGX_EINVAL);
}

/* ---- fetch on a fake evaluator ------------------------------------------------------------------------------------------------- */

static fake_os f;
static struct {
    unsigned calls;
    unsigned fn[8], nargs[8], outsz[8], insz[8];
    int32_t status[8];       /* returned by call i; negative = failure, nothing written to out */
    int reply[8];            /* 0 none, 1 query ok (0x03), 2 regions ok, 3 regions with DataLength 143, 4 query 0x01 */
    uint8_t first_in[64];
    int write_on_fail[8];    /* nonzero: call i writes its reply even though it returns a failure status */
} ev;

static int32_t fake_eval(void *ctx, uint8_t *in, uint32_t insz, uint8_t *o, uint32_t outsz)
{
    unsigned i = ev.calls++;

    CHECK(ctx == &ev);
    if (i < 8) {
        ev.fn[i] = (uint32_t)(in[48] | in[49] << 8);
        ev.nargs[i] = in[12];
        ev.outsz[i] = outsz;
        ev.insz[i] = insz;
        if (i == 0)
            memcpy(ev.first_in, in, insz < 64 ? insz : 64);
        if (ev.status[i] >= 0 || ev.write_on_fail[i]) {
            if (ev.reply[i] == 1 || ev.reply[i] == 4) {
                memset(out, 0, sizeof out);
                put32(out + 0, 0x426f6541u);
                put32(out + 4, 20);
                put32(out + 8, 1);
                put16(out + 12, 2);
                put16(out + 14, 1);
                out[16] = ev.reply[i] == 1 ? 3 : 1;
                memcpy(o, out, outsz < 24 ? outsz : 24);
            } else if (ev.reply[i] == 2 || ev.reply[i] == 3) {
                good_regions();
                if (ev.reply[i] == 3)
                    put16(out + 14, 143);
                memcpy(o, out, outsz < 160 ? outsz : 160);
            }
        }
        return ev.status[i];
    }
    return -1;
}

static int has_log(const char *sub)
{
    for (unsigned i = 0; i < f.nlog && i < 64; i++)
        if (strstr(f.log_hist[i], sub))
            return 1;
    return 0;
}

static void ev_setup(void)
{
    fake_os_init(&f);
    memset(&ev, 0, sizeof ev);
}

TEST(dsm_fetch_four_args_succeeds_on_the_first_try) {
    struct agx_regions r;
    uint8_t exp[64];

    ev_setup();
    ev.reply[0] = 1;
    ev.reply[1] = 2;
    memset(&r, 0xff, sizeof r);
    CHECK_EQ(agx_dsm_fetch(&f.os, fake_eval, &ev, &r), AGX_OK);
    CHECK(r.present);
    CHECK_EQ(r.base[AGX_RG_HANDOFF], 0x10bfff20000ull);
    CHECK_EQ(ev.calls, 2);
    CHECK_EQ(ev.fn[0], 0);
    CHECK_EQ(ev.fn[1], 1);
    CHECK_EQ(ev.nargs[0], 4);
    CHECK_EQ(ev.nargs[1], 4);
    CHECK_EQ(ev.insz[0], 60);
    CHECK_EQ(ev.outsz[0], AGX_DSM_OUT_QUERY_BYTES);
    CHECK_EQ(ev.outsz[1], AGX_DSM_OUT_REGIONS_BYTES);
    expect_input(exp, 0, 4);
    CHECK_MEM(ev.first_in, exp, 60);
}

TEST(dsm_fetch_falls_back_to_three_args_when_four_fail_and_logs_both_statuses) {
    struct agx_regions r;

    ev_setup();
    ev.status[0] = (int32_t)0xc000000d; /* STATUS_INVALID_PARAMETER for the 4-argument form */
    ev.reply[1] = 1;
    ev.reply[2] = 2;
    CHECK_EQ(agx_dsm_fetch(&f.os, fake_eval, &ev, &r), AGX_OK);
    CHECK(r.present);
    CHECK_EQ(ev.calls, 3);
    CHECK_EQ(ev.nargs[0], 4);
    CHECK_EQ(ev.nargs[1], 3);
    CHECK_EQ(ev.insz[1], 52);
    CHECK_EQ(ev.nargs[2], 3); /* function 1 keeps the form that worked for function 0 */
    CHECK_EQ(ev.fn[2], 1);
    CHECK(strstr(f.last_log, "fn=1") != NULL);
    CHECK(has_log("fn=0 args=4 status=0xc000000d")); /* L1: both statuses are in the log history */
    CHECK(has_log("fn=0 args=3 status=0x0"));
    CHECK(has_log("fn=1 args=3 status=0x0"));
    CHECK(has_log("fn=0 args=3 sig=0x426f6541 len=20 cnt=1 t0=2 l0=1")); /* M1: the raw header of a successful call */
    CHECK(has_log("fn=0 bits b0=3"));
    CHECK(has_log("fn=1 r0 base 0x10bfff20000"));
    CHECK(has_log("fn=1 r8 base"));
}

TEST(dsm_fetch_absent_when_both_forms_fail_and_function_1_is_not_tried) {
    struct agx_regions r;

    ev_setup();
    ev.status[0] = (int32_t)0xc0000034; /* STATUS_OBJECT_NAME_NOT_FOUND */
    ev.status[1] = (int32_t)0xc000000d;
    memset(&r, 0xff, sizeof r);
    CHECK(agx_dsm_fetch(&f.os, fake_eval, &ev, &r) != AGX_OK);
    check_absent(&r);
    CHECK_EQ(ev.calls, 2);
}

TEST(dsm_fetch_absent_when_function_1_is_not_advertised_or_the_query_is_malformed) {
    struct agx_regions r;

    ev_setup();
    ev.reply[0] = 4; /* query reply Buffer(1) {0x01}: function 1 not advertised */
    ev.reply[1] = 2;
    memset(&r, 0xff, sizeof r);
    CHECK(agx_dsm_fetch(&f.os, fake_eval, &ev, &r) != AGX_OK);
    check_absent(&r);
    CHECK_EQ(ev.calls, 1); /* function 1 is not evaluated */

    ev_setup();
    ev.reply[0] = 0; /* the call succeeded but wrote nothing: signature 0 */
    ev.reply[1] = 2;
    memset(&r, 0xff, sizeof r);
    CHECK(agx_dsm_fetch(&f.os, fake_eval, &ev, &r) != AGX_OK);
    check_absent(&r);
    CHECK_EQ(ev.calls, 1); /* a bad reply to a call that succeeded is not a retry of the other form */
}

TEST(dsm_fetch_absent_on_a_failed_or_almost_right_function_1) {
    struct agx_regions r;

    ev_setup();
    ev.reply[0] = 1;
    ev.status[1] = (int32_t)0x80000005; /* STATUS_BUFFER_OVERFLOW: not retried, the region table is absent */
    memset(&r, 0xff, sizeof r);
    CHECK(agx_dsm_fetch(&f.os, fake_eval, &ev, &r) != AGX_OK);
    check_absent(&r);
    CHECK_EQ(ev.calls, 2);

    ev_setup();
    ev.reply[0] = 1;
    ev.reply[1] = 3; /* Count 1 but DataLength 143 */
    memset(&r, 0xff, sizeof r);
    CHECK(agx_dsm_fetch(&f.os, fake_eval, &ev, &r) != AGX_OK);
    check_absent(&r);
    CHECK_EQ(ev.calls, 2);
    CHECK(has_log("fn=1 args=4 sig=0x426f6541 len=160 cnt=1 t0=2 l0=143")); /* M1: the raw header is logged even though the parse rejects */
    CHECK(has_log("fn=1 r0 base 0x10bfff20000"));                            /* and the pairs are logged whether or not the parse accepts */
    CHECK(has_log("regions reply rejected (datalength)"));
}

TEST(dsm_fetch_logs_the_header_on_a_failed_call_and_names_the_failed_check) {
    struct agx_regions r;

    /* a failed call that wrote a header (STATUS_BUFFER_OVERFLOW): header logged, no bits/pairs lines */
    ev_setup();
    ev.status[0] = (int32_t)0x80000005;
    ev.write_on_fail[0] = 1;
    ev.reply[0] = 1;
    ev.status[1] = (int32_t)0x80000005;
    CHECK(agx_dsm_fetch(&f.os, fake_eval, &ev, &r) != AGX_OK);
    CHECK(has_log("fn=0 args=4 status=0x80000005"));
    CHECK(has_log("fn=0 args=4 sig=0x426f6541 len=20 cnt=1 t0=2 l0=1"));
    CHECK(!has_log("fn=0 bits"));

    /* function 0 without bit 1: the reason is bits, the mask is shown */
    ev_setup();
    ev.reply[0] = 4;
    CHECK(agx_dsm_fetch(&f.os, fake_eval, &ev, &r) != AGX_OK);
    CHECK(has_log("query reply rejected (bits, mask 0x1)"));

    /* a successful call that wrote nothing: signature 0 */
    ev_setup();
    CHECK(agx_dsm_fetch(&f.os, fake_eval, &ev, &r) != AGX_OK);
    CHECK(has_log("fn=0 args=4 sig=0x0 len=0 cnt=0 t0=0 l0=0"));
    CHECK(has_log("query reply rejected (sig, mask 0x0)"));
}

TEST(dsm_fetch_stale_header_of_a_failed_call_is_not_parsed_and_a_positive_status_is_not_a_failure) {
    struct agx_regions r;

    /* L2: call 0 writes a valid header then fails, call 1 succeeds without writing: absent after 2 calls */
    ev_setup();
    ev.status[0] = (int32_t)0x80000005;
    ev.write_on_fail[0] = 1;
    ev.reply[0] = 1;
    ev.status[1] = 0;
    ev.reply[1] = 0;
    memset(&r, 0xff, sizeof r);
    CHECK(agx_dsm_fetch(&f.os, fake_eval, &ev, &r) != AGX_OK);
    check_absent(&r);
    CHECK_EQ(ev.calls, 2);

    /* L2: a positive NTSTATUS with a good reply: no 3-argument retry */
    ev_setup();
    ev.status[0] = 0x103;
    ev.reply[0] = 1;
    ev.reply[1] = 2;
    CHECK_EQ(agx_dsm_fetch(&f.os, fake_eval, &ev, &r), AGX_OK);
    CHECK(r.present);
    CHECK_EQ(ev.calls, 2);
    CHECK_EQ(ev.nargs[0], 4);
    CHECK_EQ(ev.nargs[1], 4);
}

TEST(dsm_fetch_refuses_a_null_argument) {
    struct agx_regions r;

    ev_setup();
    CHECK_EQ(agx_dsm_fetch(&f.os, NULL, &ev, &r), AGX_EINVAL);
    CHECK_EQ(agx_dsm_fetch(&f.os, fake_eval, &ev, NULL), AGX_EINVAL);
    CHECK_EQ(agx_dsm_fetch(NULL, fake_eval, &ev, &r), AGX_EINVAL);
    CHECK_EQ(ev.calls, 0);
}

/* ---- function 2 (task H): the gfx1 shared-ro pair ------------------------------------------------------------------------------ */

#define GFX1_RO_BASE 0x10002670000ull /* the M5 Pro ADT's gfx1-data-shared-ro pair: 0x10002670000 + 0x8000 */
#define GFX1_RO_SIZE 0x8000ull

/* a well-formed function-2 reply: BoeA, Length 32, Count 1, BUFFER of 16 bytes {base, size} */
static void gfx1_reply(uint8_t *o, uint64_t base, uint64_t size)
{
    memset(o, 0, 32);
    put32(o + 0, 0x426f6541u);
    put32(o + 4, 32);
    put32(o + 8, 1);
    put16(o + 12, 2);
    put16(o + 14, 16);
    put64(o + 16, base);
    put64(o + 24, size);
}

static void gfx1_clear(const struct agx_regions *r)
{
    CHECK(!r->gfx1_ro_present);
    CHECK_EQ(r->gfx1_ro_base, 0);
    CHECK_EQ(r->gfx1_ro_size, 0);
}

TEST(dsm_fn2_input_bytes_are_function_2) {
    uint8_t buf[96], exp[64];

    CHECK_EQ(AGX_DSM_FN_GFX1_RO, 2);
    CHECK_EQ(AGX_DSM_QUERY_BIT_GFX1_RO, 4);
    CHECK_EQ(AGX_DSM_OUT_GFX1_RO_BYTES, 32);
    CHECK_EQ(agx_dsm_build_input(buf, sizeof buf, AGX_DSM_FN_GFX1_RO, 4), 60);
    expect_input(exp, 2, 4);
    CHECK_MEM(buf, exp, 60);
    CHECK_EQ(agx_dsm_build_input(buf, sizeof buf, AGX_DSM_FN_GFX1_RO, 3), 52);
    expect_input(exp, 2, 3);
    CHECK_MEM(buf, exp, 52);
}

TEST(dsm_fn2_parse_reads_the_pair_le_and_validates_it) {
    struct agx_regions r;
    uint8_t o[64];

    gfx1_reply(o, GFX1_RO_BASE, GFX1_RO_SIZE);
    memset(&r, 0xff, sizeof r);
    r.present = 1; /* a _Bool holding 0xff is not read (UBSan) */
    CHECK_EQ(agx_dsm_parse_gfx1_ro(o, 32, &r), AGX_OK);
    CHECK(r.gfx1_ro_present);
    CHECK_EQ(r.gfx1_ro_base, GFX1_RO_BASE);
    CHECK_EQ(r.gfx1_ro_size, GFX1_RO_SIZE);
    CHECK(r.present); /* the function 1 fields are not touched by the parse (0xff fill) */
    CHECK_EQ(r.base[0], ~0ull);
    CHECK_EQ(agx_dsm_parse_gfx1_ro(o, sizeof o, &r), AGX_OK); /* a larger caller buffer is fine */
    CHECK(r.gfx1_ro_present);
    /* the FD's "none": two zeros is not an error, and not a region */
    gfx1_reply(o, 0, 0);
    memset(&r, 0xff, sizeof r);
    r.present = 1; /* a _Bool holding 0xff is not read (UBSan) */
    CHECK_EQ(agx_dsm_parse_gfx1_ro(o, 32, &r), AGX_OK);
    gfx1_clear(&r);
    /* every other pair that is not a region: refused, the fields cleared */
    static const struct { uint64_t base, size; } bad[] = {
        {GFX1_RO_BASE, 0},                       /* half a pair */
        {0, GFX1_RO_SIZE},                       /* half a pair */
        {GFX1_RO_BASE + 0x1000, GFX1_RO_SIZE},   /* base not 16 KiB aligned */
        {GFX1_RO_BASE, GFX1_RO_SIZE + 0x1000},   /* size not 16 KiB aligned */
        {GFX1_RO_BASE, 1},                       /* size not a page */
        {0xffffffffffffc000ull, 0x8000ull},      /* base + size wraps */
        {0x4000ull, 0xffffffffffffc000ull},      /* base + size wraps (to 0) */
    };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        gfx1_reply(o, bad[i].base, bad[i].size);
        memset(&r, 0xff, sizeof r);
    r.present = 1; /* a _Bool holding 0xff is not read (UBSan) */
        CHECK_EQ(agx_dsm_parse_gfx1_ro(o, 32, &r), AGX_EINVAL);
        gfx1_clear(&r);
        CHECK(r.present); /* function 1's fields stay as they were */
    }
    /* one byte of base + size short of the wrap is a legal pair */
    gfx1_reply(o, 0xffffffffffff4000ull, 0xc000ull);
    CHECK_EQ(agx_dsm_parse_gfx1_ro(o, 32, &r), AGX_EINVAL); /* ends exactly at 2^64: the planner's own wrapping rule */
    gfx1_reply(o, 0xffffffffffff0000ull, 0x8000ull);
    CHECK_EQ(agx_dsm_parse_gfx1_ro(o, 32, &r), AGX_OK);
    CHECK(r.gfx1_ro_present);
}

TEST(dsm_fn2_parse_rejects_malformed_envelopes) {
    struct agx_regions r;
    uint8_t o[64];

    gfx1_reply(o, GFX1_RO_BASE, GFX1_RO_SIZE);
    CHECK_EQ(agx_dsm_parse_gfx1_ro(o, 31, &r), AGX_EINVAL); /* the buffer is smaller than Length */
    CHECK_EQ(agx_dsm_parse_gfx1_ro(o, 11, &r), AGX_EINVAL);
    CHECK_EQ(agx_dsm_parse_gfx1_ro(NULL, 32, &r), AGX_EINVAL);
    CHECK_EQ(agx_dsm_parse_gfx1_ro(o, 32, NULL), AGX_EINVAL);
    put32(o + 4, 31); /* Length below 12 + 4 + 16 */
    CHECK_EQ(agx_dsm_parse_gfx1_ro(o, 32, &r), AGX_EINVAL);
    put32(o + 4, 40); /* Length beyond the buffer */
    CHECK_EQ(agx_dsm_parse_gfx1_ro(o, 32, &r), AGX_EINVAL);
    gfx1_reply(o, GFX1_RO_BASE, GFX1_RO_SIZE);
    put32(o + 8, 2); /* count */
    CHECK_EQ(agx_dsm_parse_gfx1_ro(o, 32, &r), AGX_EINVAL);
    gfx1_reply(o, GFX1_RO_BASE, GFX1_RO_SIZE);
    put32(o + 0, 0x43696541u); /* signature */
    CHECK_EQ(agx_dsm_parse_gfx1_ro(o, 32, &r), AGX_EINVAL);
    gfx1_reply(o, GFX1_RO_BASE, GFX1_RO_SIZE);
    put16(o + 12, 0); /* INTEGER, not BUFFER */
    CHECK_EQ(agx_dsm_parse_gfx1_ro(o, 32, &r), AGX_EINVAL);
    gfx1_reply(o, GFX1_RO_BASE, GFX1_RO_SIZE);
    put16(o + 14, 15);
    CHECK_EQ(agx_dsm_parse_gfx1_ro(o, 32, &r), AGX_EINVAL);
    put16(o + 14, 17);
    CHECK_EQ(agx_dsm_parse_gfx1_ro(o, 32, &r), AGX_EINVAL);
    put16(o + 14, 144); /* a function 1 reply is not a function 2 reply */
    CHECK_EQ(agx_dsm_parse_gfx1_ro(o, 32, &r), AGX_EINVAL);
    gfx1_clear(&r);
}

/* a fake evaluator that answers per function number: fn0 with `mask`, fn1 with the good 9-pair table, fn2 as `fn2_mode` says */
static struct {
    unsigned calls;
    unsigned fn[8], nargs[8];
    uint8_t mask;
    int fn1_ok;
    int fn2_mode; /* 0 good pair, 1 zero pair, 2 call fails (status < 0), 3 misaligned pair, 4 malformed reply (DataLength 15), 5 call fails but writes a valid reply, 6 positive status */
} e2;

static int32_t fake_eval2(void *ctx, uint8_t *in, uint32_t insz, uint8_t *o, uint32_t outsz)
{
    unsigned i = e2.calls++;
    uint32_t fn = (uint32_t)(in[48] | in[49] << 8);

    (void)insz;
    CHECK(ctx == &e2);
    if (i < 8) {
        e2.fn[i] = fn;
        e2.nargs[i] = in[12];
    }
    if (fn == 0) {
        memset(out, 0, 24);
        put32(out + 0, 0x426f6541u);
        put32(out + 4, 20);
        put32(out + 8, 1);
        put16(out + 12, 2);
        put16(out + 14, 1);
        out[16] = e2.mask;
        memcpy(o, out, outsz < 24 ? outsz : 24);
    } else if (fn == 1) {
        good_regions();
        if (!e2.fn1_ok)
            put16(out + 14, 143);
        memcpy(o, out, outsz < 160 ? outsz : 160);
    } else if (fn == 2) {
        uint8_t r[32];

        gfx1_reply(r, GFX1_RO_BASE, GFX1_RO_SIZE);
        if (e2.fn2_mode == 1)
            gfx1_reply(r, 0, 0);
        if (e2.fn2_mode == 3)
            gfx1_reply(r, GFX1_RO_BASE + 0x100, GFX1_RO_SIZE);
        if (e2.fn2_mode == 4)
            put16(r + 14, 15);
        if (e2.fn2_mode == 2)
            return (int32_t)0xc0000001;
        memcpy(o, r, outsz < 32 ? outsz : 32);
        if (e2.fn2_mode == 5)
            return (int32_t)0xc0000001;
        if (e2.fn2_mode == 6)
            return 0x103;
    }
    return 0;
}

/* the same, but a 4-argument first call fails (Windows refused the empty package): the 3-argument form is then used for every later call */
static int32_t fake_eval3(void *ctx, uint8_t *in, uint32_t insz, uint8_t *o, uint32_t outsz)
{
    if (e2.calls == 0) {
        e2.fn[0] = 0;
        e2.nargs[0] = in[12];
        e2.calls = 1;
        return (int32_t)0xc000000d;
    }
    return fake_eval2(ctx, in, insz, o, outsz); /* it numbers the call itself */
}

static void e2_setup(uint8_t mask, int fn2_mode)
{
    fake_os_init(&f);
    memset(&e2, 0, sizeof e2);
    e2.mask = mask;
    e2.fn1_ok = 1;
    e2.fn2_mode = fn2_mode;
}

TEST(dsm_fn2_fetch_reads_the_pair_when_function_0_advertises_it) {
    struct agx_regions r;

    e2_setup(0x07, 0);
    memset(&r, 0xff, sizeof r);
    CHECK_EQ(agx_dsm_fetch(&f.os, fake_eval2, &e2, &r), AGX_OK);
    CHECK_EQ(e2.calls, 3);
    CHECK_EQ(e2.fn[0], 0);
    CHECK_EQ(e2.fn[1], 1);
    CHECK_EQ(e2.fn[2], 2);
    CHECK_EQ(e2.nargs[2], 4);
    CHECK(r.present);
    CHECK_EQ(r.base[AGX_RG_HANDOFF], 0x10bfff20000ull);
    CHECK(r.gfx1_ro_present);
    CHECK_EQ(r.gfx1_ro_base, GFX1_RO_BASE);
    CHECK_EQ(r.gfx1_ro_size, GFX1_RO_SIZE);
    CHECK(has_log("fn=2 args=4 status=0x0"));
    CHECK(has_log("fn=2 r0 base 0x10002670000 size 0x8000"));
    CHECK(has_log("fn=2 gfx1-ro base 0x10002670000 size 0x8000"));
}

TEST(dsm_fn2_an_older_fd_takes_exactly_the_old_path) {
    struct agx_regions r, old;

    e2_setup(0x03, 0); /* function 0 says 0x03: function 2 is not advertised */
    memset(&r, 0xff, sizeof r);
    CHECK_EQ(agx_dsm_fetch(&f.os, fake_eval2, &e2, &r), AGX_OK);
    CHECK_EQ(e2.calls, 2); /* function 0 and function 1 only: function 2 is never evaluated */
    CHECK_EQ(e2.fn[0], 0);
    CHECK_EQ(e2.fn[1], 1);
    CHECK(r.present);
    gfx1_clear(&r);
    CHECK(!has_log("fn=2"));
    /* the same table as the code before function 2 produced: parse_regions of the same reply gives the same bytes in the function 1 part */
    good_regions();
    CHECK_EQ(agx_dsm_parse_regions(out, 160, &old), AGX_OK);
    CHECK_MEM(r.base, old.base, sizeof r.base);
    CHECK_MEM(r.size, old.size, sizeof r.size);
    /* bit 2 alone (without bit 1) is not a table: the query is rejected as before and function 2 is not tried */
    e2_setup(0x05, 0);
    CHECK_EQ(agx_dsm_fetch(&f.os, fake_eval2, &e2, &r), AGX_EINVAL);
    CHECK_EQ(e2.calls, 1);
    CHECK(!r.present);
    gfx1_clear(&r);
}

TEST(dsm_fn2_a_bad_function_2_never_changes_the_function_1_table) {
    struct agx_regions r;
    static const int modes[] = {2, 3, 4, 5, 6, 1};

    for (unsigned i = 0; i < sizeof modes / sizeof modes[0]; i++) {
        e2_setup(0x07, modes[i]);
        memset(&r, 0xff, sizeof r);
        CHECK_EQ(agx_dsm_fetch(&f.os, fake_eval2, &e2, &r), AGX_OK);
        CHECK_EQ(e2.calls, 3);
        CHECK(r.present);
        CHECK_EQ(r.base[AGX_RG_HANDOFF], 0x10bfff20000ull);
        CHECK_EQ(r.size[AGX_RG_RTKIT_PRIVATE_VM], 0x4000ull * 9);
        if (modes[i] == 6) {
            CHECK(r.gfx1_ro_present); /* a positive status is not a failure (as for functions 0 and 1) */
            continue;
        }
        gfx1_clear(&r);
    }
    e2_setup(0x07, 1);
    CHECK_EQ(agx_dsm_fetch(&f.os, fake_eval2, &e2, &r), AGX_OK);
    CHECK(has_log("gfx1-ro none"));
    e2_setup(0x07, 3);
    CHECK_EQ(agx_dsm_fetch(&f.os, fake_eval2, &e2, &r), AGX_OK);
    CHECK(has_log("gfx1-ro pair rejected"));
    e2_setup(0x07, 4);
    CHECK_EQ(agx_dsm_fetch(&f.os, fake_eval2, &e2, &r), AGX_OK);
    CHECK(has_log("gfx1-ro reply rejected (datalength)"));
}

TEST(dsm_fn2_is_not_tried_after_a_refused_function_1_and_uses_the_working_argument_form) {
    struct agx_regions r;

    e2_setup(0x07, 0);
    e2.fn1_ok = 0; /* function 1 reply with DataLength 143: the table is absent */
    CHECK_EQ(agx_dsm_fetch(&f.os, fake_eval2, &e2, &r), AGX_EINVAL);
    CHECK_EQ(e2.calls, 2);
    CHECK(!r.present);
    gfx1_clear(&r);
    /* three-argument form: function 2 keeps it, as function 1 does */
    e2_setup(0x07, 0);
    CHECK_EQ(agx_dsm_fetch(&f.os, fake_eval3, &e2, &r), AGX_OK);
    CHECK_EQ(e2.calls, 4);
    CHECK_EQ(e2.nargs[0], 4);
    CHECK_EQ(e2.nargs[1], 3);
    CHECK_EQ(e2.nargs[2], 3);
    CHECK_EQ(e2.nargs[3], 3);
    CHECK_EQ(e2.fn[3], 2);
    CHECK(r.gfx1_ro_present);
}
