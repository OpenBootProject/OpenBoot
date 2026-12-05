// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Audio-link readers of win/network/obbt-n1/core (bt12): latency buckets, the AVDTP marks, SBC frames, the link policy rewrite. */
#include <string.h>
#include "dbg_test.h"
#include "obbt_core.h"

TEST(hist_buckets_and_max)
{
    struct obbt_hist h;

    memset(&h, 0, sizeof h);
    obbt_hist_add(&h, 0);
    obbt_hist_add(&h, 999);
    obbt_hist_add(&h, 1000);
    obbt_hist_add(&h, 63999);
    obbt_hist_add(&h, 64000);
    obbt_hist_add(&h, 0x200000000ull);
    CHECK_EQ(h.b[0], 2);
    CHECK_EQ(h.b[1], 1);
    CHECK_EQ(h.b[6], 1);
    CHECK_EQ(h.b[7], 2);
    CHECK_EQ(h.max, 0xffffffffu);
}

/* bt11 trace pull3/m1.xml: the host's AVDTP START, the headset's accept, the host's SUSPEND */
TEST(avdtp_start_suspend_from_trace)
{
    static const u8 start[] = {0x01, 0x00, 0x07, 0x00, 0x03, 0x00, 0x42, 0x00, 0x70, 0x07, 0x04};
    static const u8 acc[] = {0x01, 0x20, 0x06, 0x00, 0x02, 0x00, 0x42, 0x00, 0x72, 0x07};
    static const u8 susp[] = {0x01, 0x00, 0x07, 0x00, 0x03, 0x00, 0x42, 0x00, 0x80, 0x09, 0x04};
    static const u8 delay[] = {0x01, 0x20, 0x09, 0x00, 0x05, 0x00, 0x42, 0x00, 0x80, 0x0d, 0xd0, 0x09, 0xc4};

    CHECK_EQ(obbt_acl_avdtp_sig(start, sizeof start), 7);
    CHECK_EQ(obbt_acl_avdtp_sig(acc, sizeof acc), 0x107);
    CHECK_EQ(obbt_acl_avdtp_sig(susp, sizeof susp), 9);
    CHECK_EQ(obbt_acl_avdtp_sig(delay, sizeof delay), 0);
    CHECK_EQ(obbt_acl_avdtp_sig(start, sizeof start - 1), 0);
}

TEST(avdtp_channel_request_marks_the_handle)
{
    static const u8 req[] = {0x01, 0x20, 0x0c, 0x00, 0x08, 0x00, 0x01, 0x00, 0x02, 0x05, 0x04, 0x00, 0x19, 0x00, 0x42, 0x00};
    u8 other[sizeof req], map[OBBT_HANDLE_MAP];

    CHECK_EQ(obbt_acl_avdtp_conn(req, sizeof req), 1);
    memcpy(other, req, sizeof req);
    other[12] = 0x17; /* AVCTP */
    CHECK_EQ(obbt_acl_avdtp_conn(other, sizeof other), 0);
    memcpy(other, req, sizeof req);
    other[1] = 0x10; /* a continuing fragment */
    CHECK_EQ(obbt_acl_avdtp_conn(other, sizeof other), 0);
    memset(map, 0, sizeof map);
    obbt_handle_set(map, obbt_acl_handle(req, sizeof req), 1);
    CHECK_EQ(obbt_handle_get(map, 1), 1);
    CHECK_EQ(obbt_handle_get(map, 2), 0);
    obbt_handle_set(map, 1, 0);
    CHECK_EQ(obbt_handle_get(map, 1), 0);
}

/* the headset's configuration in bt11: 44.1 kHz, 16 blocks, joint stereo, 8 subbands, bitpool 53: 119-byte frames */
TEST(sbc_frames_and_loud_ones)
{
    u8 p[8 + 12 + 1 + 3 * 119];
    u32 fr, loud, first, last, i;

    memset(p, 0, sizeof p);
    p[0] = 0x01;
    p[2] = (u8)(sizeof p - 4);
    p[3] = (u8)((sizeof p - 4) >> 8);
    p[4] = (u8)(sizeof p - 8);
    p[5] = (u8)((sizeof p - 8) >> 8);
    p[6] = 0x43;
    p[8] = 0x80;
    p[9] = 0x60;
    p[20] = 3;
    for (i = 0; i < 3; i++) {
        p[21 + 119 * i] = 0x9c;
        p[22 + 119 * i] = 0xbd;
        p[23 + 119 * i] = 53;
    }
    CHECK_EQ(obbt_acl_sbc(p, sizeof p, &fr, &loud, &first, &last), 0);
    CHECK_EQ(fr, 3);
    CHECK_EQ(loud, 0);
    p[21 + 119 + 5] = 0x11; /* frame 1: dither level scale factors */
    CHECK_EQ(obbt_acl_sbc(p, sizeof p, &fr, &loud, &first, &last), 0);
    CHECK_EQ(loud, 0);
    p[21 + 119 + 12] = 0x07; /* frame 1, the last scale factor (16 nibbles behind the join byte) */
    p[21 + 2 * 119 + 5] = 0x90; /* frame 2, the first */
    CHECK_EQ(obbt_acl_sbc(p, sizeof p, &fr, &loud, &first, &last), 0);
    CHECK_EQ(loud, 2);
    CHECK_EQ(first, 1);
    CHECK_EQ(last, 2);
    p[21 + 119] = 0x9d; /* no sync word */
    CHECK_EQ(obbt_acl_sbc(p, sizeof p, &fr, &loud, &first, &last), -1);
    p[21 + 119] = 0x9c;
    p[20] = 4; /* more frames than bytes */
    CHECK_EQ(obbt_acl_sbc(p, sizeof p, &fr, &loud, &first, &last), -1);
    CHECK_EQ(obbt_acl_sbc(p, 20, &fr, &loud, &first, &last), -1);
}

TEST(link_policy_loses_sniff_on_an_audio_link_only)
{
    u8 map[OBBT_HANDLE_MAP], c[7] = {0x0d, 0x08, 0x04, 0x01, 0x00, 0x05, 0x00}, d[7];

    memset(map, 0, sizeof map);
    memcpy(d, c, 7);
    CHECK_EQ(obbt_cmd_nosniff(d, 7, map), 0);
    CHECK_EQ(d[5], 0x05);
    obbt_handle_set(map, 1, 1);
    CHECK_EQ(obbt_cmd_nosniff(d, 7, map), 1);
    CHECK_EQ(d[5], 0x01); /* role switch stays */
    CHECK_EQ(obbt_cmd_nosniff(d, 7, map), 0);
    memcpy(d, c, 7);
    d[3] = 2; /* another link */
    CHECK_EQ(obbt_cmd_nosniff(d, 7, map), 0);
    memcpy(d, c, 7);
    d[0] = 0x03; /* HCI_Sniff_Mode is not touched */
    CHECK_EQ(obbt_cmd_nosniff(d, 7, map), 0);
    CHECK_EQ(obbt_cmd_nosniff(c, 6, map), 0);
}

/* the host's command in run bt12-obbt108: handle 1, max 0x0640, min 0x04b0, attempt 0x20, timeout 0x20 */
TEST(sniff_mode_gets_a_short_interval_on_an_audio_link)
{
    static const u8 c[13] = {0x03, 0x08, 0x0a, 0x01, 0x00, 0x40, 0x06, 0xb0, 0x04, 0x20, 0x00, 0x20, 0x00};
    static const u8 want[13] = {0x03, 0x08, 0x0a, 0x01, 0x00, 40, 0, 20, 0, 4, 0, 1, 0};
    u8 map[OBBT_HANDLE_MAP], d[13];

    memset(map, 0, sizeof map);
    memcpy(d, c, 13);
    CHECK_EQ(obbt_cmd_sniff_short(d, 13, map, 0), 0);
    CHECK_EQ(memcmp(d, c, 13), 0);
    obbt_handle_set(map, 1, 1);
    CHECK_EQ(obbt_cmd_sniff_short(d, 13, map, 0), 1);
    CHECK_EQ(memcmp(d, want, 13), 0);
    CHECK_EQ(obbt_cmd_sniff_short(d, 13, map, 0), 0); /* already short */
    memcpy(d, c, 13);
    CHECK_EQ(obbt_cmd_sniff_short(d, 13, map, 1), 1);
    CHECK_EQ(d[5] | d[6], 0);
    CHECK_EQ(d[7], 0xb0);
    CHECK_EQ(obbt_cmd_sniff_short(d, 12, map, 0), 0);
}
