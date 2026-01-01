// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* sideload_rec.c and rtkit_pwr.h: the handover record the sideloading image leaves in the tail of the boot-args page, and the RTKit shutdown messages the
 * MTP handover sends (their on-wire values are the ones in hardware logs: `tx ep 0 60000000000220` is the init message, `b0000000000020` AP power on). */
#include <string.h>
#include "dbg_test.h"
#include "rtkit_pwr.h"
#include "sideload_rec.h"
#include "xnuboot.h"

static u32 crc32_zlib(const u8 *p, u32 n)
{
    u32 c = 0xffffffffu;

    while (n--) {
        c ^= *p++;
        for (int i = 0; i < 8; i++)
            c = c >> 1 ^ (c & 1 ? 0xedb88320u : 0);
    }
    return ~c;
}

TEST(rec_round_trip_and_fits_the_boot_args_page) {
    u8 p[SL_REC_SIZE];
    struct sl_rec in = {.mtp = SL_MTP_LIVE, .dbg = SL_DBG_PARKED, .xhci = 2, .dbg_ms = 7, .park_cpu = 17, .park_abi = 1, .pool_off = 0x350000, .pool_size = 0x40000,
                        .mtp_st_off = 0x3a0000, .mtp_st_size = 6000, .mtp_abi = 1}, out;

    memset(&out, 0xee, sizeof out);
    sl_rec_encode(p, &in);
    CHECK_EQ(memcmp(p, "OBHANDOV", 8), 0);
    CHECK(sl_rec_decode(p, &out));
    CHECK_EQ(out.mtp, SL_MTP_LIVE);
    CHECK_EQ(out.dbg, SL_DBG_PARKED);
    CHECK_EQ(out.xhci, 2);
    CHECK_EQ(out.dbg_ms, 7);
    CHECK_EQ(out.mtp_st_off, 0x3a0000);
    CHECK_EQ(out.mtp_st_size, 6000);
    CHECK_EQ(out.mtp_abi, 1);
    CHECK_EQ(out.park_cpu, 17);
    CHECK_EQ(out.park_abi, 1);
    CHECK_EQ(out.pool_off, 0x350000);
    CHECK_EQ(out.pool_size, 0x40000);
    /* the record lies inside the 16 KiB page behind the struct iBoot fills */
    CHECK(SL_REC_OFF > sizeof(struct boot_args));
    CHECK(SL_REC_OFF + SL_REC_SIZE <= 0x4000);
    CHECK_EQ(sizeof p, SL_REC_SIZE);
}

TEST(rec_refuses_anything_but_a_whole_record_of_this_version) {
    u8 p[SL_REC_SIZE], z[SL_REC_SIZE] = {0}, f[SL_REC_SIZE];
    struct sl_rec in = {.mtp = SL_MTP_NO_ACK, .dbg = SL_DBG_UNCONFIRMED, .xhci = 0, .dbg_ms = 2000, .park_cpu = 17}, out;

    sl_rec_encode(p, &in);
    CHECK(!sl_rec_decode(z, &out)); /* a boot-args page iBoot wrote: zeros */
    memset(f, 0xff, sizeof f);
    CHECK(!sl_rec_decode(f, &out));
    for (u32 i = 0; i < SL_REC_SIZE; i++) { /* one bit flipped anywhere: refused */
        u8 q[SL_REC_SIZE];

        memcpy(q, p, sizeof q);
        q[i] ^= 1;
        CHECK(!sl_rec_decode(q, &out));
    }
    /* another version with a correct CRC is not this record */
    {
        u8 q[SL_REC_SIZE];

        u32 c;

        memcpy(q, p, sizeof q);
        q[8] = SL_REC_VERSION + 1;
        c = crc32_zlib(q, 60); /* sealed: only the version is wrong */
        memcpy(q + 60, &c, 4);
        CHECK(!sl_rec_decode(q, &out));
        q[8] = SL_REC_VERSION;
        c = crc32_zlib(q, 60);
        memcpy(q + 60, &c, 4);
        CHECK(sl_rec_decode(q, &out)); /* and the same bytes sealed with the right version decode */
    }
    /* clearing the record (what the new image does) makes it a non-record */
    memset(p, 0, sizeof p);
    CHECK(!sl_rec_decode(p, &out));
}

TEST(rec_v6_round_trip_keeps_native) {
    u8 p[SL_REC_SIZE];
    struct sl_rec in = {.dbg = SL_DBG_PARKED, .park_cpu = 17, .native = 1}, out;

    sl_rec_encode(p, &in);
    CHECK(sl_rec_decode(p, &out));
    CHECK_EQ(out.native, 1);
    CHECK(sl_rec_native(&out));
}

TEST(rec_v6_native_other_than_0_or_1_refused) {
    u8 p[SL_REC_SIZE];
    struct sl_rec in = {.native = 2}, out;

    sl_rec_encode(p, &in);
    CHECK(!sl_rec_decode(p, &out));
}

/* A version 5 record (the MTP state block, before native): 60 bytes, the eleven fields from mtp to mtp_abi, CRC-32 of the first 56 bytes. */
TEST(rec_version_5_decodes_with_native_zero) {
    u8 p[SL_REC_SIZE] = {0};
    u32 w[11] = {SL_MTP_LIVE, SL_DBG_PARKED, 2, 7, 17, 1, 0x350000, 0x40000, 0x3a0000, 6000, 1}, five = 5, c;
    struct sl_rec r;

    memcpy(p, "OBHANDOV", 8);
    memcpy(p + 8, &five, 4);
    memcpy(p + 12, w, 44);
    c = crc32_zlib(p, 56);
    memcpy(p + 56, &c, 4);
    CHECK(sl_rec_decode(p, &r));
    CHECK_EQ(r.native, 0);
    CHECK_EQ(r.mtp, SL_MTP_LIVE);
    CHECK_EQ(r.dbg, SL_DBG_PARKED);
    CHECK_EQ(r.xhci, 2);
    CHECK_EQ(r.dbg_ms, 7);
    CHECK_EQ(r.park_cpu, 17);
    CHECK_EQ(r.park_abi, 1);
    CHECK_EQ(r.pool_off, 0x350000);
    CHECK_EQ(r.pool_size, 0x40000);
    CHECK_EQ(r.mtp_st_off, 0x3a0000);
    CHECK_EQ(r.mtp_st_size, 6000);
    CHECK_EQ(r.mtp_abi, 1);
}

/* A version 4 record (c3cfb93 to c36a674): 48 bytes, the version 3 fields, pool_off, pool_size, CRC-32 of the first 44 bytes. Its MTP session was quiesced. */
static void v4_record(u8 *p, u32 mtp, u32 pool_off, u32 pool_size)
{
    u32 w[8] = {mtp, SL_DBG_PARKED, 2, 7, 17, 1, pool_off, pool_size}, four = 4, c;

    memset(p, 0, SL_REC_SIZE);
    memcpy(p, "OBHANDOV", 8);
    memcpy(p + 8, &four, 4);
    memcpy(p + 12, w, 32);
    c = crc32_zlib(p, 44);
    memcpy(p + 44, &c, 4);
}

TEST(rec_version_4_decodes_with_the_pool_and_no_session_to_adopt) {
    u8 p[SL_REC_SIZE];
    struct sl_rec r;

    v4_record(p, SL_MTP_QUIESCED, 0x350000, 0x40000);
    CHECK(sl_rec_decode(p, &r));
    CHECK_EQ(r.mtp, SL_MTP_QUIESCED);
    CHECK_EQ(r.pool_off, 0x350000);
    CHECK_EQ(r.pool_size, 0x40000);
    CHECK_EQ(r.mtp_st_off, 0);
    CHECK_EQ(r.mtp_st_size, 0);
    CHECK_EQ(r.mtp_abi, 0);
    CHECK(sl_rec_pool_kept(&r, 0x350000, 0x40000));
    p[20] ^= 1;
    CHECK(!sl_rec_decode(p, &r));
}

/* A version 3 record (0a57c47 to 4880e79): 40 bytes, magic, version 3, mtp, dbg, xhci, dbg_ms, park_cpu, park_abi, CRC-32 of the first 36 bytes. Its MTP pool was in the image's .bss. */
static void v3_record(u8 *p, u32 mtp, u32 dbg, u32 cpu, u32 abi)
{
    u32 w[6] = {mtp, dbg, 2, 7, cpu, abi}, three = 3, c;

    memset(p, 0, SL_REC_SIZE);
    memcpy(p, "OBHANDOV", 8);
    memcpy(p + 8, &three, 4);
    memcpy(p + 12, w, 24);
    c = crc32_zlib(p, 36);
    memcpy(p + 36, &c, 4);
}

TEST(rec_version_3_decodes_with_a_debug_core_to_restart_and_no_pool_to_keep) {
    u8 p[SL_REC_SIZE];
    struct sl_rec r;

    v3_record(p, SL_MTP_QUIESCED, SL_DBG_PARKED, 17, 1);
    CHECK(sl_rec_decode(p, &r));
    CHECK_EQ(r.mtp, SL_MTP_QUIESCED);
    CHECK_EQ(r.dbg, SL_DBG_PARKED);
    CHECK_EQ(r.park_cpu, 17);
    CHECK_EQ(r.park_abi, 1);
    CHECK_EQ(r.pool_off, 0);
    CHECK_EQ(r.pool_size, 0);
    CHECK(sl_rec_restartable(&r, 17, 1));
    CHECK(!sl_rec_pool_kept(&r, 0x350000, 0x40000)); /* its pool died with its image: the IOP is handed a zeroed one */
    p[30] ^= 1;
    CHECK(!sl_rec_decode(p, &r));
}

/* The new image maps the previous image's pool again only when the record names this image's place and size. */
TEST(rec_a_pool_is_kept_only_where_and_as_big_as_this_image_has_it) {
    struct sl_rec r = {.pool_off = 0x350000, .pool_size = 0x40000};

    CHECK(sl_rec_pool_kept(&r, 0x350000, 0x40000));
    CHECK(!sl_rec_pool_kept(&r, 0x360000, 0x40000)); /* a layout that moved it */
    CHECK(!sl_rec_pool_kept(&r, 0x350000, 0x80000)); /* or resized it */
    r.pool_size = 0;
    CHECK(!sl_rec_pool_kept(&r, 0x350000, 0));       /* no pool named: never kept, even if the image's own size were 0 */
    r = (struct sl_rec){.pool_off = 0, .pool_size = 0x40000};
    CHECK(!sl_rec_pool_kept(&r, 0x350000, 0x40000));
}

/* A version 1 record, as e51f817 and earlier write it: 32 bytes, magic, version 1, mtp, dbg, xhci, dbg_ms, CRC-32 of the first 28 bytes. */
static void v1_record(u8 *p, u32 mtp, u32 dbg, u32 xhci, u32 ms)
{
    u32 w[4] = {mtp, dbg, xhci, ms}, one = 1, c;

    memset(p, 0, SL_REC_SIZE);
    memcpy(p, "OBHANDOV", 8);
    memcpy(p + 8, &one, 4);
    memcpy(p + 12, w, 16);
    c = crc32_zlib(p, 28);
    memcpy(p + 28, &c, 4);
}

TEST(rec_version_1_has_a_stopped_debug_core_that_does_not_restart) {
    u8 p[SL_REC_SIZE];
    struct sl_rec out;

    v1_record(p, SL_MTP_QUIESCED, 1, 2, 0); /* the record of hardware run sl-c15: debug core "powered down (0 ms)" */
    CHECK(sl_rec_decode(p, &out));
    CHECK_EQ(out.mtp, SL_MTP_QUIESCED);
    CHECK_EQ(out.dbg, SL_DBG_STOPPED);
    CHECK_EQ(out.xhci, 2);
    CHECK(!sl_rec_restartable(&out, 17, 1));
    v1_record(p, SL_MTP_NOT_RUN, 2, 0, 2000); /* it still read running */
    CHECK(sl_rec_decode(p, &out));
    CHECK_EQ(out.dbg, SL_DBG_STOPPED);
    v1_record(p, SL_MTP_NOT_RUN, SL_DBG_NONE, 0, 0); /* there was no debug core */
    CHECK(sl_rec_decode(p, &out));
    CHECK_EQ(out.dbg, SL_DBG_NONE);
    v1_record(p, SL_MTP_QUIESCED, 1, 2, 0);
    p[20] ^= 1; /* a flipped bit: not a record */
    CHECK(!sl_rec_decode(p, &out));
}

/* A version 2 record (48e7c1c): 36 bytes, magic, version 2, mtp, dbg, xhci, dbg_ms, burned mask, CRC-32 of the first 32 bytes. Its core parks for good. */
static void v2_record(u8 *p, u32 mtp, u32 dbg, u32 burned)
{
    u32 w[5] = {mtp, dbg, 0, 0, burned}, two = 2, c;

    memset(p, 0, SL_REC_SIZE);
    memcpy(p, "OBHANDOV", 8);
    memcpy(p + 8, &two, 4);
    memcpy(p + 12, w, 20);
    c = crc32_zlib(p, 32);
    memcpy(p + 32, &c, 4);
}

TEST(rec_version_2_parked_without_a_go_word_does_not_restart) {
    u8 p[SL_REC_SIZE];
    struct sl_rec out;

    v2_record(p, SL_MTP_QUIESCED, SL_DBG_PARKED, 0x20000);
    CHECK(sl_rec_decode(p, &out));
    CHECK_EQ(out.dbg, SL_DBG_PARKED_FOREVER);
    CHECK_EQ(out.park_abi, 0);
    CHECK(!sl_rec_restartable(&out, 17, 1));
    v2_record(p, SL_MTP_NOT_RUN, SL_DBG_UNCONFIRMED, 0x20000);
    CHECK(sl_rec_decode(p, &out));
    CHECK_EQ(out.dbg, SL_DBG_UNCONFIRMED);
    v2_record(p, SL_MTP_NOT_RUN, SL_DBG_NONE, 0);
    CHECK(sl_rec_decode(p, &out));
    CHECK_EQ(out.dbg, SL_DBG_NONE);
    v2_record(p, SL_MTP_NOT_RUN, SL_DBG_PARKED, 0);
    p[12] ^= 1;
    CHECK(!sl_rec_decode(p, &out));
}

/* The new image starts the same core from its park only when everything says so: the core is parked, the routine has the go word of this ABI, and it is the core
 * this image reserves. Anything else is a core only a power cycle brings back, and the start is not tried. */
TEST(rec_restartable_only_for_a_parked_core_of_this_abi_and_this_cpu) {
    struct sl_rec r = {.dbg = SL_DBG_PARKED, .park_cpu = 17, .park_abi = 1};

    CHECK(sl_rec_restartable(&r, 17, 1));
    CHECK(!sl_rec_restartable(&r, 16, 1));    /* another core */
    CHECK(!sl_rec_restartable(&r, -1, 1));    /* no reserved core */
    CHECK(sl_rec_restartable(&r, 17, 2));     /* an ABI 2 image restarts an ABI 1 park: the same go word at slot + 8 */
    r.park_abi = 2;
    CHECK(sl_rec_restartable(&r, 17, 2));     /* the park pad */
    CHECK(!sl_rec_restartable(&r, 17, 1));    /* an ABI 1 image does not know a newer routine */
    r.park_abi = 3;
    CHECK(!sl_rec_restartable(&r, 17, 2));
    r.park_abi = 1;
    r.park_abi = 0;
    CHECK(!sl_rec_restartable(&r, 17, 1));
    r.park_abi = 1;
    r.dbg = SL_DBG_UNCONFIRMED;
    CHECK(!sl_rec_restartable(&r, 17, 1));
    r.dbg = SL_DBG_NONE;
    CHECK(!sl_rec_restartable(&r, 17, 1));
}

/* A sideload comes from a debug-hold session: its record says the previous image had a debug core, and the new image takes the hold verdict from that instead of racing the
 * host's bus reset in the 1500 ms window (sl-c22 went dark: the reset came later). The field is in every record version. */
TEST(rec_a_debug_core_means_a_debug_hold_session) {
    u8 p[SL_REC_SIZE];
    struct sl_rec r, in = {.mtp = SL_MTP_QUIESCED, .dbg = SL_DBG_PARKED, .xhci = 2, .dbg_ms = 7, .park_cpu = 17, .park_abi = 1};

    sl_rec_encode(p, &in);
    CHECK(sl_rec_decode(p, &r));
    CHECK(sl_rec_debug_hold(&r)); /* v3, the record of sl-c20 and sl-c22: parked */
    in.dbg = SL_DBG_UNCONFIRMED;
    sl_rec_encode(p, &in);
    CHECK(sl_rec_decode(p, &r));
    CHECK(sl_rec_debug_hold(&r)); /* it was told to park and did not say so: the host was there all the same */
    v1_record(p, SL_MTP_QUIESCED, 1, 2, 0); /* v1: stopped by PMGR, no start brings it back, but it was a debug session */
    CHECK(sl_rec_decode(p, &r));
    CHECK(sl_rec_debug_hold(&r));
    v2_record(p, SL_MTP_QUIESCED, SL_DBG_PARKED, 0x20000); /* v2: parked for good */
    CHECK(sl_rec_decode(p, &r));
    CHECK(sl_rec_debug_hold(&r));
    in.dbg = SL_DBG_NONE; /* no debug core: nothing says a host was there, the detection window runs */
    sl_rec_encode(p, &in);
    CHECK(sl_rec_decode(p, &r));
    CHECK(!sl_rec_debug_hold(&r));
    v1_record(p, SL_MTP_NOT_RUN, SL_DBG_NONE, 0, 0);
    CHECK(sl_rec_decode(p, &r));
    CHECK(!sl_rec_debug_hold(&r));
    v2_record(p, SL_MTP_NOT_RUN, SL_DBG_NONE, 0);
    CHECK(sl_rec_decode(p, &r));
    CHECK(!sl_rec_debug_hold(&r));
}

TEST(rec_names_say_what_happened) {
    CHECK(strstr(sl_rec_mtp_name(SL_MTP_NOT_RUN), "not started"));
    CHECK(strstr(sl_rec_mtp_name(SL_MTP_QUIESCED), "quiesced"));
    CHECK(strstr(sl_rec_mtp_name(SL_MTP_AP_ONLY), "IOP power not"));
    CHECK(strstr(sl_rec_mtp_name(SL_MTP_NO_ACK), "live session"));
    CHECK(strstr(sl_rec_mtp_name(SL_MTP_LIVE), "keeps running"));
    CHECK(strstr(sl_rec_mtp_name(99), "unknown"));
    CHECK(strstr(sl_rec_dbg_name(SL_DBG_NONE), "none"));
    CHECK(strstr(sl_rec_dbg_name(SL_DBG_PARKED), "parked"));
    CHECK(strstr(sl_rec_dbg_name(SL_DBG_UNCONFIRMED), "no confirmation"));
    CHECK(strstr(sl_rec_dbg_name(SL_DBG_STOPPED), "does not start again"));
    CHECK(strstr(sl_rec_dbg_name(SL_DBG_PARKED_FOREVER), "without a go word"));
}

TEST(rtkit_pwr_messages_are_the_ones_on_the_wire) {
    CHECK_EQ(rtkit_pwr_iop_msg(RTKIT_PWR_INIT), 0x60000000000220ULL);      /* the first message of a boot, in every MTP console log */
    CHECK_EQ(rtkit_pwr_ap_msg(0x20), 0xb0000000000020ULL);                 /* AP power on */
    CHECK_EQ(rtkit_pwr_ap_msg(RTKIT_PWR_QUIESCED), 0xb0000000000010ULL);
    CHECK_EQ(rtkit_pwr_iop_msg(RTKIT_PWR_QUIESCED), 0x60000000000010ULL);
}

TEST(rtkit_pwr_acks_are_told_from_other_management_messages) {
    u32 st = 0;

    CHECK_EQ(rtkit_pwr_ack_kind(0, 0xb0000000000010ULL, &st), RTKIT_ACK_AP);
    CHECK_EQ(st, 0x10);
    CHECK_EQ(rtkit_pwr_ack_kind(0, 0x70000000000010ULL, &st), RTKIT_ACK_IOP);
    CHECK_EQ(st, 0x10);
    CHECK_EQ(rtkit_pwr_ack_kind(0, 0x70000000000020ULL, &st), RTKIT_ACK_IOP);
    CHECK_EQ(st, 0x20);
    CHECK_EQ(rtkit_pwr_ack_kind(0, 0x10000000c000cULL, &st), RTKIT_ACK_NONE); /* HELLO */
    CHECK_EQ(rtkit_pwr_ack_kind(0, 0x88000000000517ULL, &st), RTKIT_ACK_NONE);
    CHECK_EQ(rtkit_pwr_ack_kind(0, 0x60000000000220ULL, &st), RTKIT_ACK_NONE); /* our own IOP_PWR_STATE (type 6) is not its ack (7) */
    CHECK_EQ(rtkit_pwr_ack_kind(1, 0xb0000000000010ULL, &st), RTKIT_ACK_NONE); /* another endpoint */
    CHECK_EQ(rtkit_pwr_ack_kind(4, 0x70000000000010ULL, &st), RTKIT_ACK_NONE);
}
