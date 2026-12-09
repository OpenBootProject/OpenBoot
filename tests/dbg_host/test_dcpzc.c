// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dcp_zc_proto.c: the AFK/EPIC frames the zero-copy GOP sends to the DCP's disp0-service, and the
 * entries it reads back, pinned to the bytes the M5 Pro's DCP took and answered on HW (probes 2e, 2g).
 * Every hex string below is a `tx:` or `raw:` line of those console logs, concatenated. */
#include <stdlib.h>
#include <string.h>
#include "dbg_test.h"
#include "dcp_zc_proto.h"

#define CH 3 /* the disp0-service's channel on HW */

static u32 unhex(u8 *out, const char *s)
{
    u32 n = 0;

    for (; *s; s += 3)
        out[n++] = (u8)strtoul(s, NULL, 16);
    return n;
}

/* p2g-1: TX OPEN */
#define OPEN_TX "00 00 03 00 10 00 00 00 00 00 00 00 00 00 00 00 12 00 01 00 00 00 00 00 "

/* p2g-1: TX set_power(1), seq 4: inline, no OOB, rx size 0x1000 */
#define SET_POWER_TX                                                                                       \
    "04 00 03 00 2c 00 00 00 00 00 00 00 00 00 00 00 c0 01 00 00 00 00 00 00 00 04 00 00 00 10 00 00 "   \
    "02 00 00 00 14 00 00 00 00 00 00 00 00 00 00 00 01 00 00 00 "

/* p2e-b: TX get_hpd, seq 1: OOB, txbuf 0x1000b018000, rxbuf 0x1000b020000, rx size 0x4000 */
#define GET_HPD_TX                                                                                         \
    "01 00 03 00 40 00 00 00 00 00 00 00 00 00 00 00 c0 01 00 00 00 00 00 00 01 01 00 00 00 40 00 00 "   \
    "00 00 02 0b 00 01 00 00 00 80 01 0b 00 01 00 00 00 40 00 00 10 00 00 00 03 00 00 00 10 00 00 00 "   \
    "00 00 00 00 00 00 00 00 "

/* p2g-1: TX swap_begin, seq 5: OOB like get_hpd, op 0xf, no body */
#define SWAP_BEGIN_TX                                                                                      \
    "05 00 03 00 40 00 00 00 00 00 00 00 00 00 00 00 c0 01 00 00 00 00 00 00 01 05 00 00 00 40 00 00 "   \
    "00 00 02 0b 00 01 00 00 00 80 01 0b 00 01 00 00 00 40 00 00 10 00 00 00 0f 00 00 00 10 00 00 00 "   \
    "00 00 00 00 00 00 00 00 "

/* p2g-1: TX swap_end, seq 7: inline, op 0x12, a 12-byte zero body */
#define SWAP_END_TX                                                                                        \
    "07 00 03 00 34 00 00 00 00 00 00 00 00 00 00 00 c0 01 00 00 00 00 00 00 00 07 00 00 00 10 00 00 "   \
    "12 00 00 00 1c 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 "

/* p2g-1: TX swap_set_layer to the bars, seq 6: the surface at iova 0x10010000000, 3456x2234, stride
 * 13824, format code 2; the payload is everything from +0x20 */
#define SET_LAYER_TX                                                                                       \
    "06 00 03 00 00 01 00 00 00 00 00 00 00 00 00 00 c0 01 00 00 00 00 00 00 00 06 00 00 00 10 00 00 "   \
    "10 00 00 00 e8 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 10 "   \
    "00 01 00 00 00 00 00 00 00 36 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 01 00 00 00 "   \
    "00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 "   \
    "00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 "   \
    "00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 "   \
    "01 00 00 00 80 0d 00 00 ba 08 00 00 02 00 00 00 01 00 00 00 01 00 00 00 00 00 00 00 00 00 00 00 "   \
    "00 00 00 00 80 0d 00 00 ba 08 00 00 00 00 00 00 00 00 00 00 80 0d 00 00 ba 08 00 00 00 00 00 00 "   \
    "00 00 00 00 00 00 00 00 "

/* p2g-1: RX reply to swap_begin, seq 5: OOB, retcode 0, 0x1c body bytes in our rxbuf */
#define SWAP_BEGIN_REPLY                                                                                   \
    "12 00 03 00 30 00 00 00 c4 b3 74 4c 01 00 00 00 c0 02 00 06 00 00 00 00 01 05 00 00 00 00 00 00 "   \
    "00 00 02 0b 00 01 00 00 00 80 01 0b 00 01 00 00 1c 00 00 00 10 00 00 00 "

/* p2g-1: RX reply to swap_set_layer, seq 6: inline, retcode 0, no body */
#define SET_LAYER_REPLY                                                                                    \
    "13 8d 03 00 18 00 00 00 f4 7a 1d 4d 01 00 00 00 c0 02 00 06 00 00 00 00 00 06 00 00 00 00 00 00 "

/* p2g-1: RX announce of disp0-service (probe 2c's bytes), 0x5c bytes */
#define ANNOUNCE                                                                                           \
    "0d fa 03 00 54 00 00 00 00 00 00 00 00 00 00 00 11 00 01 06 00 00 00 00 64 69 73 70 30 2d 73 65 "   \
    "72 76 69 63 65 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 d3 00 00 00 01 00 00 81 "   \
    "0c 00 00 09 69 6e 74 65 72 66 61 63 65 2d 69 64 40 00 00 84 03 00 00 00 00 00 00 00 "

#define TXBUF 0x1000b018000ull
#define RXBUF 0x1000b020000ull

TEST(open_frame_matches_p2g_capture)
{
    u8 want[24], out[64];

    CHECK_EQ(unhex(want, OPEN_TX), 24);
    CHECK_EQ(dcpzc_frame_open(out, sizeof out, 0, CH), 24);
    CHECK_MEM(out, want, 24);
}

TEST(inline_cmd_set_power_matches_p2g_capture)
{
    u8 want[0x34], pay[16 + 4], out[128];
    const u32 on = 1;

    CHECK_EQ(unhex(want, SET_POWER_TX), 0x34);
    CHECK_EQ(dcpzc_ib_payload(pay, sizeof pay, DCPZC_OP_SET_POWER, &on, 4), 20);
    CHECK_EQ(dcpzc_frame_cmd_inline(out, sizeof out, 4, CH, 4, pay, 20), 0x34);
    CHECK_MEM(out, want, 0x34);
}

TEST(inline_cmd_swap_end_matches_p2g_capture)
{
    u8 want[0x3c], pay[16 + 12], out[128];
    const u8 body[12] = {0};

    CHECK_EQ(unhex(want, SWAP_END_TX), 0x3c);
    CHECK_EQ(dcpzc_ib_payload(pay, sizeof pay, DCPZC_OP_SWAP_END, body, sizeof body), 28);
    CHECK_EQ(dcpzc_frame_cmd_inline(out, sizeof out, 7, CH, 7, pay, 28), 0x3c);
    CHECK_MEM(out, want, 0x3c);
}

TEST(oob_cmd_get_hpd_matches_p2e_capture)
{
    u8 want[0x48], pay[16], out[128];

    CHECK_EQ(unhex(want, GET_HPD_TX), 0x48);
    CHECK_EQ(dcpzc_ib_payload(pay, sizeof pay, DCPZC_OP_GET_HPD, NULL, 0), 16);
    CHECK_EQ(dcpzc_frame_cmd_oob(out, sizeof out, 1, CH, 1, TXBUF, RXBUF, 16, pay, 16), 0x48);
    CHECK_MEM(out, want, 0x48);
}

TEST(oob_cmd_swap_begin_matches_p2g_capture)
{
    u8 want[0x48], pay[16], out[128];

    CHECK_EQ(unhex(want, SWAP_BEGIN_TX), 0x48);
    CHECK_EQ(dcpzc_ib_payload(pay, sizeof pay, DCPZC_OP_SWAP_BEGIN, NULL, 0), 16);
    CHECK_EQ(dcpzc_frame_cmd_oob(out, sizeof out, 5, CH, 5, TXBUF, RXBUF, 16, pay, 16), 0x48);
    CHECK_MEM(out, want, 0x48);
}

TEST(layer_v13_3_is_0xe8_and_matches_p2g_capture)
{
    u8 want[0x108], pay[0xe8], out[0x200];

    CHECK_EQ(unhex(want, SET_LAYER_TX), 0x108);
    CHECK_EQ(dcpzc_layer_v13_3(pay, sizeof pay, 0x10010000000ull, 3456, 2234, 13824, DCPZC_FMT_BGRA), 0xe8);
    CHECK_MEM(pay, want + 0x20, 0xe8);
    CHECK_EQ(dcpzc_frame_cmd_inline(out, sizeof out, 6, CH, 6, pay, 0xe8), 0x108);
    CHECK_MEM(out, want, 0x108);
}

TEST(tx_advance_rounds_to_128)
{
    CHECK_EQ(dcpzc_tx_advance(0x18), 0x80);  /* OPEN */
    CHECK_EQ(dcpzc_tx_advance(0x48), 0x80);  /* get_hpd */
    CHECK_EQ(dcpzc_tx_advance(0x70), 0x80);  /* 16 + 0x70 fills the line */
    CHECK_EQ(dcpzc_tx_advance(0x71), 0x100);
    CHECK_EQ(dcpzc_tx_advance(0x108), 0x180); /* swap_set_layer */
}

TEST(parse_entry_decodes_class2_reply_retcode_and_seq)
{
    u8 d[0x20];
    struct dcpzc_entry e;

    CHECK_EQ(unhex(d, SET_LAYER_REPLY), 0x20);
    CHECK_EQ(dcpzc_parse_entry(d, 0x20, &e), 0);
    CHECK_EQ(e.channel, CH);
    CHECK_EQ(e.type, 0xc0);
    CHECK_EQ(e.class, 2);
    CHECK_EQ(e.seq, 6);
    CHECK_EQ(e.retcode, 0);
    CHECK_EQ(e.blen, 0);
    CHECK(e.name == NULL);

    d[0x1c] = 0x01; /* a failed command: the retcode field is the head's last word */
    d[0x1f] = 0xe0;
    CHECK_EQ(dcpzc_parse_entry(d, 0x20, &e), 0);
    CHECK_EQ(e.retcode, 0xe0000001);
}

TEST(parse_entry_oob_reply_has_no_inline_body_and_reports_the_rx_length)
{
    u8 d[0x38];
    struct dcpzc_entry e;

    CHECK_EQ(unhex(d, SWAP_BEGIN_REPLY), 0x38);
    CHECK_EQ(dcpzc_parse_entry(d, 0x38, &e), 0);
    CHECK_EQ(e.seq, 5);
    CHECK_EQ(e.retcode, 0);
    CHECK(e.body == NULL);
    CHECK_EQ(e.blen, 0x1c);
}

TEST(parse_entry_clamps_the_oob_rx_length_to_the_buffer)
{
    u8 d[0x38];
    struct dcpzc_entry e;

    CHECK_EQ(unhex(d, SWAP_BEGIN_REPLY), 0x38);
    d[0x30] = 0x00; /* rxlen 0x4000: the whole buffer */
    d[0x31] = 0x40;
    CHECK_EQ(dcpzc_parse_entry(d, 0x38, &e), 0);
    CHECK_EQ(e.blen, DCPZC_IB_BUF);
    d[0x30] = 0x01; /* rxlen 0x4001: more than the buffer holds */
    CHECK_EQ(dcpzc_parse_entry(d, 0x38, &e), 0);
    CHECK_EQ(e.blen, DCPZC_IB_BUF);
}

TEST(announce_channel_is_3_for_disp0_service)
{
    u8 d[0x5c];

    CHECK_EQ(unhex(d, ANNOUNCE), 0x5c);
    CHECK_EQ(dcpzc_announce_channel(d, 0x5c, "disp0-service"), 3);
    CHECK_EQ(dcpzc_announce_channel(d, 0x5c, "disp0-servic"), -1);
    CHECK_EQ(dcpzc_announce_channel(d, 0x5c, "disp1-service"), -1);
}

TEST(parse_entry_rejects_short_entry)
{
    u8 d[0x5c];
    struct dcpzc_entry e;

    CHECK_EQ(unhex(d, ANNOUNCE), 0x5c);
    CHECK_EQ(dcpzc_parse_entry(d, 0x17, &e), -1);
    CHECK_EQ(dcpzc_announce_channel(d, 0x17, "disp0-service"), -1);
}

TEST(parse_entry_rejects_a_reply_cut_before_its_head_or_oob_block)
{
    u8 d[0x38];
    struct dcpzc_entry e;

    CHECK_EQ(unhex(d, SET_LAYER_REPLY), 0x20);
    CHECK_EQ(dcpzc_parse_entry(d, 0x1f, &e), -1); /* the reply head ends at 0x20 */
    CHECK_EQ(dcpzc_parse_entry(d, 0x20, &e), 0);
    CHECK_EQ(unhex(d, SWAP_BEGIN_REPLY), 0x38);
    CHECK_EQ(dcpzc_parse_entry(d, 0x37, &e), -1); /* an OOB reply's block ends at 0x38 */
    CHECK_EQ(dcpzc_parse_entry(d, 0x38, &e), 0);
}

TEST(frame_returns_0_when_cap_too_small)
{
    u8 out[0x200], pay[16] = {0};

    CHECK_EQ(dcpzc_frame_open(out, 23, 0, CH), 0);
    CHECK_EQ(dcpzc_frame_open(out, 24, 0, CH), 24);
    CHECK_EQ(dcpzc_frame_cmd_inline(out, 0x2f, 1, CH, 1, pay, 16), 0);
    CHECK_EQ(dcpzc_frame_cmd_inline(out, 0x30, 1, CH, 1, pay, 16), 0x30);
    CHECK_EQ(dcpzc_frame_cmd_oob(out, 0x47, 1, CH, 1, TXBUF, RXBUF, 16, pay, 16), 0);
    CHECK_EQ(dcpzc_frame_cmd_oob(out, 0x48, 1, CH, 1, TXBUF, RXBUF, 16, pay, 16), 0x48);
    CHECK_EQ(dcpzc_ib_payload(out, 19, DCPZC_OP_SET_POWER, pay, 4), 0);
    CHECK_EQ(dcpzc_ib_payload(out, 20, DCPZC_OP_SET_POWER, pay, 4), 20);
    CHECK_EQ(dcpzc_layer_v13_3(out, 0xe7, 0x10010000000ull, 3456, 2234, 13824, DCPZC_FMT_BGRA), 0);
    CHECK_EQ(dcpzc_layer_v13_3(out, 0xe8, 0x10010000000ull, 3456, 2234, 13824, DCPZC_FMT_BGRA), 0xe8);
}

/* get_timing_modes / get_color_modes replies as the rx buffer holds them: {op, len, count, entries of 24 bytes},
 * entry = {valid, w, h, fps (16.16), pad, pad}; the shapes of this panel's lists (timing[0] 120 Hz, timing[1] 60 Hz) */
static u32 put_list(u8 *out, u32 op, u32 n, const u32 (*e)[6])
{
    u32 hdr[3] = {op, 12 + 24 * n, n};

    memcpy(out, hdr, 12);
    memcpy(out + 12, e, 24 * n);
    return 12 + 24 * n;
}

static const u32 COLOR0[6] = {1, 1, 1, 1, 32, 0x11223344};

TEST(pick_mode_takes_the_120hz_entry_of_the_panel_size_and_colour0_verbatim)
{
    const u32 t[2][6] = {{1, 3456, 2234, 0x780001, 0xdeadbeef, 0x01020304}, {1, 3456, 2234, 0x3c0000, 0xaaaa, 0xbbbb}};
    const u32 c[2][6] = {{1, 1, 1, 1, 32, 0x11223344}, {1, 2, 2, 2, 30, 0x55}};
    u8 tm[0x100], cm[0x100], body[DCPZC_MODE_BODY], want[DCPZC_MODE_BODY];
    u32 tl = put_list(tm, DCPZC_OP_GET_TIMING, 2, t), cl = put_list(cm, DCPZC_OP_GET_COLOR, 2, c);

    memcpy(want, t[0], 24);
    memcpy(want + 24, c[0], 24);
    memset(body, 0xee, sizeof body);
    CHECK_EQ(dcpzc_pick_mode(tm, tl, cm, cl, 3456, 2234, 0x780001, body), DCPZC_PICK_OK);
    CHECK(!memcmp(body, want, sizeof body));
}

TEST(pick_mode_takes_the_120hz_entry_wherever_it_sits_in_the_list)
{
    const u32 t[3][6] = {{1, 3456, 2234, 0x3c0000, 1, 2}, {1, 3456, 2234, 0x780001, 3, 4}, {1, 1920, 1080, 0x780001, 5, 6}};
    const u32 c[1][6] = {{1, 1, 1, 1, 32, 7}};
    u8 tm[0x100], cm[0x100], body[DCPZC_MODE_BODY];
    u32 tl = put_list(tm, DCPZC_OP_GET_TIMING, 3, t), cl = put_list(cm, DCPZC_OP_GET_COLOR, 1, c);

    CHECK_EQ(dcpzc_pick_mode(tm, tl, cm, cl, 3456, 2234, 0x780001, body), DCPZC_PICK_OK);
    CHECK(!memcmp(body, t[1], 24));
}

TEST(pick_mode_finds_no_match_when_there_is_no_120hz_entry)
{
    const u32 t[1][6] = {{1, 3456, 2234, 0x3c0000, 0, 0}};
    u8 tm[0x100], cm[0x100], body[DCPZC_MODE_BODY];
    u32 tl = put_list(tm, DCPZC_OP_GET_TIMING, 1, t), cl = put_list(cm, DCPZC_OP_GET_COLOR, 1, (const u32(*)[6]) & COLOR0);

    memset(body, 0xee, sizeof body);
    CHECK_EQ(dcpzc_pick_mode(tm, tl, cm, cl, 3456, 2234, 0x780001, body), DCPZC_PICK_NO_MATCH);
    CHECK_EQ(body[0], 0xee); /* untouched */
}

TEST(pick_mode_ignores_fps_0x780000_and_other_sizes)
{
    const u32 t[3][6] = {{1, 3456, 2234, 0x780000, 0, 0}, {1, 3456, 2160, 0x780001, 0, 0}, {1, 1728, 1117, 0x780001, 0, 0}};
    u8 tm[0x100], cm[0x100], body[DCPZC_MODE_BODY];
    u32 tl = put_list(tm, DCPZC_OP_GET_TIMING, 3, t), cl = put_list(cm, DCPZC_OP_GET_COLOR, 1, (const u32(*)[6]) & COLOR0);

    CHECK_EQ(dcpzc_pick_mode(tm, tl, cm, cl, 3456, 2234, 0x780001, body), DCPZC_PICK_NO_MATCH);
}

TEST(pick_mode_ignores_an_entry_that_is_not_valid)
{
    const u32 t[1][6] = {{0, 3456, 2234, 0x780001, 0, 0}};
    u8 tm[0x100], cm[0x100], body[DCPZC_MODE_BODY];
    u32 tl = put_list(tm, DCPZC_OP_GET_TIMING, 1, t), cl = put_list(cm, DCPZC_OP_GET_COLOR, 1, (const u32(*)[6]) & COLOR0);

    CHECK_EQ(dcpzc_pick_mode(tm, tl, cm, cl, 3456, 2234, 0x780001, body), DCPZC_PICK_NO_MATCH);
}

TEST(pick_mode_reports_a_missing_or_short_list)
{
    const u32 t[1][6] = {{1, 3456, 2234, 0x780001, 0, 0}};
    u8 tm[0x100], cm[0x100], body[DCPZC_MODE_BODY];
    u32 tl = put_list(tm, DCPZC_OP_GET_TIMING, 1, t), cl = put_list(cm, DCPZC_OP_GET_COLOR, 1, (const u32(*)[6]) & COLOR0);

    CHECK_EQ(dcpzc_pick_mode(NULL, 0, cm, cl, 3456, 2234, 0x780001, body), DCPZC_PICK_NO_TIMING);
    CHECK_EQ(dcpzc_pick_mode(tm, 11, cm, cl, 3456, 2234, 0x780001, body), DCPZC_PICK_NO_TIMING);
    CHECK_EQ(dcpzc_pick_mode(tm, tl, NULL, 0, 3456, 2234, 0x780001, body), DCPZC_PICK_NO_COLOR);
    /* a count that states more entries than the bytes hold is cut to the bytes: the entry is cut off, no match */
    CHECK_EQ(dcpzc_pick_mode(tm, tl - 1, cm, cl, 3456, 2234, 0x780001, body), DCPZC_PICK_NO_TIMING);
}

/* the RX ring of endpoint 0x23 (bufsz 0x1e80 on the M5 Pro, probe 2c; DISPLAY.md 10.12) */
#define RXSZ 0x1e80u

TEST(rx_next_steps_64_or_128_and_wraps_at_the_ring_end)
{
    CHECK_EQ(dcpzc_rx_next(0x30, 0x80, RXSZ, false, true), 0x80);   /* the IOP put the next entry at 128 */
    CHECK_EQ(dcpzc_rx_next(0x30, 0x40, RXSZ, false, false), 0x40);  /* 64: the writer's own pointer */
    CHECK_EQ(dcpzc_rx_next(0x30, 0x200, RXSZ, true, false), 0x40);  /* 64: an entry is there */
    CHECK_EQ(dcpzc_rx_next(0x48, 0x200, RXSZ, false, true), 0x80);  /* one step: c64 == c128 */
    /* s6: a small entry in the last 128-byte line, the IOP's next at 0: the old rule stepped to bufsz - 64 and stopped the ring */
    CHECK_EQ(dcpzc_rx_next(RXSZ - 0x80 + 0x30, 0x100, RXSZ, false, false), 0);
    CHECK_EQ(dcpzc_rx_next(RXSZ - 0x80 + 0x30, 0, RXSZ, false, false), 0);
    CHECK_EQ(dcpzc_rx_next(RXSZ - 0x80 + 0x30, 0x100, RXSZ, true, false), RXSZ - 0x40); /* a 64-aligned writer's marker */
    CHECK_EQ(dcpzc_rx_next(RXSZ - 0x10, 0x100, RXSZ, false, false), 0);
}

TEST(rx_wraps_when_header_and_body_do_not_fit)
{
    CHECK(!dcpzc_rx_wraps(0, 0x38, RXSZ));
    CHECK(!dcpzc_rx_wraps(RXSZ - 0x80, 0x70, RXSZ)); /* 16 + 0x70 fills the line exactly */
    CHECK(dcpzc_rx_wraps(RXSZ - 0x80, 0x71, RXSZ));
    CHECK(dcpzc_rx_wraps(RXSZ - 0x40, 0x38, RXSZ));  /* afk.c's rptr + size test reads this marker as an entry */
    CHECK(dcpzc_rx_wraps(RXSZ - 0x40, 0x100, RXSZ));
    CHECK(dcpzc_rx_wraps(RXSZ, 0, RXSZ));
}
