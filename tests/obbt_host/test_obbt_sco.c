// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* SCO core of win/network/obbt-n1/core: HCI SCO packet framing, the 0x2C/0x2D/0x05 passive tracking, the eight-entry
 * software FIFOs and the direct-interface query rules (v1.1.0, the HFP mic/speaker path for obbtaud). */
#include <string.h>
#include "dbg_test.h"
#include "obbt_core.h"

static void conn_complete(u8 *evt, u8 status, u16 handle, u8 linkType, u16 rxLen, u16 txLen, u8 airMode)
{
    u8 i;

    evt[0] = 0x2c;
    evt[1] = 0x11;
    evt[2] = status;
    evt[3] = (u8)handle;
    evt[4] = (u8)(handle >> 8);
    for (i = 0; i < 6; i++) /* the bd addr: a tracker must never need it */
        evt[5 + i] = (u8)(0xa0 + i);
    evt[11] = linkType;
    evt[12] = 12;  /* tx interval */
    evt[13] = 1;   /* retransmission effort */
    evt[14] = (u8)rxLen;
    evt[15] = (u8)(rxLen >> 8);
    evt[16] = (u8)txLen;
    evt[17] = (u8)(txLen >> 8);
    evt[18] = airMode;
}

/* 0x2D Synchronous_Connection_Changed: plen 9 — status, handle, tx interval, retransmission window,
 * rx/tx packet length; it has NO Air_Mode (include/net/bluetooth/hci.h, evt_sync_conn_changed) */
static void conn_changed(u8 *evt, u8 status, u16 handle, u16 rxLen, u16 txLen)
{
    evt[0] = 0x2d;
    evt[1] = 0x09;
    evt[2] = status;
    evt[3] = (u8)handle;
    evt[4] = (u8)(handle >> 8);
    evt[5] = 12;
    evt[6] = 1;
    evt[7] = (u8)rxLen;
    evt[8] = (u8)(rxLen >> 8);
    evt[9] = (u8)txLen;
    evt[10] = (u8)(txLen >> 8);
}

TEST(sco_packet_framing)
{
    u8 p[OBBT_SCO_PKT_MAX];
    u8 i;

    for (i = 0; i < 30; i++)
        p[3 + i] = (u8)(0x40 + i);
    p[0] = 0x40;
    p[1] = 0x20; /* flags in bits 12:13: packet status */
    p[2] = 30;
    CHECK(obbt_sco_ok(p, 33, OBBT_SCO_PKT_MAX));
    CHECK(!obbt_sco_ok(p, 32, OBBT_SCO_PKT_MAX));  /* length byte disagrees */
    CHECK(!obbt_sco_ok(p, 34, OBBT_SCO_PKT_MAX));
    CHECK(!obbt_sco_ok(p, 2, OBBT_SCO_PKT_MAX));   /* no header */
    CHECK(!obbt_sco_ok(NULL, 33, OBBT_SCO_PKT_MAX));
    p[2] = (u8)(OBBT_SCO_PKT_MAX - 2);             /* 3 + N > max */
    CHECK(!obbt_sco_ok(p, OBBT_SCO_PKT_MAX, OBBT_SCO_PKT_MAX));
    p[2] = 30;
    CHECK(!obbt_sco_ok(p, 33, 32));                /* over a smaller bound */
    CHECK_EQ(obbt_sco_handle(p), 0x040);
    p[1] = 0x30;                                    /* flags set */
    CHECK_EQ(obbt_sco_handle(p), 0x040);            /* the handle is the low 12 bits */
}

TEST(sco_packet_build)
{
    u8 p[OBBT_SCO_PKT_MAX], payload[60];
    u8 i;

    for (i = 0; i < 60; i++)
        payload[i] = i;
    CHECK_EQ(obbt_sco_build(p, OBBT_SCO_PKT_MAX, 0x123, 2, payload, 30), 33);
    CHECK_EQ(p[0], 0x23);
    CHECK_EQ(p[1], 0x01 | 0x20); /* the handle's high nibble and the flags */
    CHECK_EQ(p[2], 30);
    CHECK(!memcmp(p + 3, payload, 30));
    CHECK(obbt_sco_ok(p, 33, OBBT_SCO_PKT_MAX));
    CHECK_EQ(obbt_sco_handle(p), 0x123);
    CHECK_EQ(obbt_sco_build(p, 100, 0x123, 0, payload, 98), 0); /* 3 + plen > max: no room for the header */
    CHECK_EQ(obbt_sco_build(p, 8, 0x123, 0, payload, 6), 0);
    CHECK_EQ(obbt_sco_build(p, 8, 0x123, 0, payload, 5), 8);
}

TEST(sco_connection_event_parse)
{
    u8 evt[19];
    struct obbt_sco_conn c;

    conn_complete(evt, 0, 0x0041, 0x02, 60, 60, 0);
    CHECK(obbt_sco_conn_evt(evt, sizeof evt, &c));
    CHECK_EQ(c.code, 0x2c);
    CHECK_EQ(c.status, 0);
    CHECK_EQ(c.handle, 0x41);
    CHECK_EQ(c.linkType, 2);
    CHECK_EQ(c.rxLen, 60);
    CHECK_EQ(c.txLen, 60);
    CHECK_EQ(c.airMode, 0);
    evt[1] = 0x10; /* wrong plen */
    CHECK(!obbt_sco_conn_evt(evt, sizeof evt, &c));
    CHECK(!obbt_sco_conn_evt(evt, 18, &c));
    conn_changed(evt, 0, 0x41, 60, 57);
    CHECK(obbt_sco_conn_evt(evt, 11, &c)); /* exactly plen 9: never reads beyond the event */
    CHECK_EQ(c.code, 0x2d);
    CHECK_EQ(c.txLen, 57);
    CHECK_EQ(c.airMode, OBBT_SCO_AIR_NONE); /* the changed event carries no air mode */
    evt[1] = 0x08;
    CHECK(!obbt_sco_conn_evt(evt, 10, &c));
    evt[1] = 0x0a; /* plen 10 is not 0x2D either */
    CHECK(!obbt_sco_conn_evt(evt, 12, &c));
    /* not SCO events at all */
    CHECK(!obbt_sco_conn_evt((const u8 *)"\x0e\x04\x01\x03\x0c\x00", 6, &c));
    CHECK(!obbt_sco_conn_evt(NULL, 19, &c));
}

TEST(sco_state_tracking)
{
    struct obbt_sco_state s;
    u8 cc[19], ch[12], dc[6];
    int chg = -1;

    obbt_sco_reset(&s);
    CHECK(!s.active);
    CHECK_EQ(s.airMode, 0); /* a fully reset state: no field is left uninitialized */
    conn_complete(cc, 0, 0x42, 0x02, 60, 60, 2); /* air mode 2 = CVSD */
    CHECK_EQ(obbt_sco_track(&s, cc, sizeof cc, &chg), 1);
    CHECK_EQ(chg, 1);
    CHECK(s.active);
    CHECK_EQ(s.handle, 0x42);
    CHECK_EQ(s.txLen, 60);
    CHECK_EQ(s.airMode, 2);
    /* a failure does not change the state */
    conn_complete(cc, 0x0c, 0x43, 0x02, 60, 60, 2);
    CHECK_EQ(obbt_sco_track(&s, cc, sizeof cc, &chg), 1);
    CHECK_EQ(chg, 0);
    CHECK_EQ(s.handle, 0x42);
    /* 0x2D updates the negotiated lengths but carries no air mode: the 0x2C's value is preserved */
    conn_changed(ch, 0, 0x42, 60, 57);
    CHECK_EQ(obbt_sco_track(&s, ch, 11, &chg), 1);
    CHECK_EQ(chg, 1);
    CHECK_EQ(s.txLen, 57);
    CHECK_EQ(s.airMode, 2);
    conn_changed(ch, 0x0c, 0x43, 60, 57); /* a failed change for another handle: ignored */
    CHECK_EQ(obbt_sco_track(&s, ch, 11, &chg), 1);
    CHECK_EQ(chg, 0);
    /* disconnect of another link: not SCO-relevant */
    dc[0] = 0x05; dc[1] = 0x04; dc[2] = 0; dc[3] = 0x10; dc[4] = 0; dc[5] = 0x13;
    CHECK_EQ(obbt_sco_track(&s, dc, sizeof dc, &chg), 0);
    CHECK(s.active);
    /* disconnect of the live handle: cleared */
    dc[3] = 0x42;
    CHECK_EQ(obbt_sco_track(&s, dc, sizeof dc, &chg), 2);
    CHECK_EQ(chg, 1);
    CHECK(!s.active);
    CHECK_EQ(s.handle, 0);
    /* malformed and foreign input */
    CHECK_EQ(obbt_sco_track(&s, cc, 18, &chg), 0);
    CHECK_EQ(obbt_sco_track(&s, (const u8 *)"\x03\x0b\x00\x43\x00", 5, &chg), 0);
}

TEST(sco_fifo_bounds)
{
    struct obbt_sco_fifo q;
    u8 p[OBBT_SCO_PKT_MAX], out[OBBT_SCO_PKT_MAX];
    u32 len = 0;
    u8 i;

    obbt_sco_fifo_reset(&q);
    CHECK_EQ(obbt_sco_fifo_used(&q), 0);
    CHECK_EQ(obbt_sco_pop(&q, out, sizeof out, &len), 1); /* empty */
    for (i = 0; i < 8; i++) {
        p[0] = i;
        p[2] = 10;
        CHECK_EQ(obbt_sco_push(&q, p, 13), 0);
    }
    CHECK_EQ(obbt_sco_fifo_used(&q), 8);
    p[2] = (u8)(OBBT_SCO_PKT_MAX - 2);
    CHECK_EQ(obbt_sco_push(&q, p, OBBT_SCO_PKT_MAX + 1), -1); /* never trust a length field */
    p[2] = 10;
    p[0] = 8;
    CHECK_EQ(obbt_sco_push(&q, p, 13), 1); /* full: the oldest is dropped, the overrun counted by the caller */
    CHECK_EQ(obbt_sco_fifo_used(&q), 8);
    for (i = 0; i < 8; i++) { /* packet 0 fell out */
        CHECK_EQ(obbt_sco_pop(&q, out, sizeof out, &len), 0);
        CHECK_EQ(len, 13);
        CHECK_EQ(out[0], i + 1);
    }
    CHECK_EQ(obbt_sco_pop(&q, out, sizeof out, &len), 1);
    /* wraparound past the u16 counters' wrap is fine at 16 bits only over 65536 pushes: push/pop across the
     * full buffer many times */
    for (i = 0; i < 40; i++) {
        p[0] = i;
        p[2] = 1;
        CHECK_EQ(obbt_sco_push(&q, p, 4), 0);
        CHECK_EQ(obbt_sco_pop(&q, out, sizeof out, &len), 0);
        CHECK_EQ(out[0], i);
    }
    /* a pop into a too-small buffer drops the packet */
    p[2] = 20;
    CHECK_EQ(obbt_sco_push(&q, p, 23), 0);
    CHECK_EQ(obbt_sco_pop(&q, out, 10, &len), -1);
    CHECK_EQ(obbt_sco_fifo_used(&q), 0);
}

TEST(sco_tx_fifo_full_refuses_without_dropping)
{
    struct obbt_sco_fifo q;
    u8 p[8], out[OBBT_SCO_PKT_MAX];
    u32 len = 0;
    u8 i;

    obbt_sco_fifo_reset(&q);
    for (i = 0; i < 8; i++) {
        p[0] = i;
        CHECK_EQ(obbt_sco_put(&q, p, 8), 0);
    }
    CHECK_EQ(obbt_sco_fifo_used(&q), 8);
    p[0] = 8;
    CHECK_EQ(obbt_sco_put(&q, p, 8), -1); /* full: refused, nothing dropped, nothing replaced (DESIGN 4) */
    CHECK_EQ(obbt_sco_put(&q, p, OBBT_SCO_PKT_MAX + 1), -2); /* a bad length is not a full queue */
    CHECK_EQ(obbt_sco_fifo_used(&q), 8);
    for (i = 0; i < 8; i++) { /* the eight oldest are intact */
        CHECK_EQ(obbt_sco_pop(&q, out, sizeof out, &len), 0);
        CHECK_EQ(out[0], i);
    }
    CHECK_EQ(obbt_sco_put(&q, p, 8), 0); /* space again after the drain */
    /* RX stays drop-oldest: one push call covers both policies */
    obbt_sco_fifo_reset(&q);
    for (i = 0; i < 9; i++) {
        p[0] = i;
        CHECK(i < 8 ? obbt_sco_push(&q, p, 8) == 0 : obbt_sco_push(&q, p, 8) == 1);
    }
    CHECK_EQ(obbt_sco_pop(&q, out, sizeof out, &len), 0);
    CHECK_EQ(out[0], 1); /* packet 0 fell out */
}

TEST(sco_codec_matches_air_mode)
{
    CHECK(obbt_sco_codec_ok(1, 2));  /* codec 1 (8 kHz) needs CVSD air mode 2 */
    CHECK(!obbt_sco_codec_ok(1, 0)); /* u-law */
    CHECK(!obbt_sco_codec_ok(1, 3)); /* transparent is wideband */
    CHECK(obbt_sco_codec_ok(2, 3));  /* codec 2 (16 kHz mSBC) needs transparent air mode 3 */
    CHECK(!obbt_sco_codec_ok(2, 2)); /* CVSD is narrowband */
    CHECK(!obbt_sco_codec_ok(3, 3)); /* no such codec */
    CHECK(!obbt_sco_codec_ok(1, OBBT_SCO_AIR_NONE)); /* before any 0x2C: no match, no uninitialized read */
}

TEST(sco_interface_query_rules)
{
    const u32 ifSize = 72; /* any size: the rule is exactness */

    CHECK(obbt_sco_query_ok(1, 0, ifSize, ifSize));   /* kernel caller, no input, exactly the struct */
    CHECK(!obbt_sco_query_ok(0, 0, ifSize, ifSize));  /* a user-mode caller never gets kernel pointers */
    CHECK(!obbt_sco_query_ok(1, 1, ifSize, ifSize));  /* input must be empty */
    CHECK(!obbt_sco_query_ok(1, 0, ifSize + 8, ifSize));
    CHECK(!obbt_sco_query_ok(1, 0, ifSize - 8, ifSize));
    CHECK(!obbt_sco_query_ok(1, 0, 0, ifSize));
}
