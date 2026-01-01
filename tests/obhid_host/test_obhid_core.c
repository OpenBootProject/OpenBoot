// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "dbg_test.h"
#include "obhid.h"
#include "obhid_rig.h"
#include "fixtures.h"

static struct rig rig;
static struct obhid_core core;

static void start(uint32_t collections, uint32_t rec_flags)
{
    struct obhid_io io;
    memset(&rig, 0, sizeof rig);
    rig_io(&rig, &io);
    obhid_core_init(&core, &io, collections, rec_flags);
}

static void ptp_mode(void)
{
    uint8_t set[2] = {OBHID_RID_INPUT_MODE, 3};
    CHECK_EQ(obhid_feature_set(&core.ptp, set, 2), 0);
}

/* the fixtures hold the report body of iface 1/2; the device sends it behind the 8-byte inner header */
static void push_body(uint8_t iface, const uint8_t *body, uint32_t len)
{
    uint8_t p[8 + OBHID_MAX_PAYLOAD] = {0};
    p[2] = (uint8_t)len; p[3] = (uint8_t)(len >> 8);
    memcpy(p + 8, body, len);
    rig_dc_push_frame(&rig, iface, p, 8 + len);
}

TEST(test_core_fixtures_end_to_end)
{
    uint8_t out[OBHID_REPORT_MAX];
    uint32_t kbd = 0, if0_f0 = 0;
    int n;

    start(OBHID_COL_KBD | OBHID_COL_PTP, 0);
    ptp_mode();
    for (int i = 0; i < FX_TOUCH_N; i++) {
        push_body(1, fx_touch[i].data, fx_touch[i].len);
        if (i < FX_KEYLOG_N)
            push_body(2, fx_keylog[i].data, fx_keylog[i].len);
        if (i < FX_IF0_N) {
            rig_dc_push_frame(&rig, 0, fx_if0[i].data, fx_if0[i].len);
            if0_f0 += fx_if0[i].data[8] == 0xf0;
        }
    }
    while (rig.dc_rd != rig.dc_wr) {
        obhid_core_poll(&core);
        while ((n = obhid_queue_pop(&core.q, out, sizeof out)) > 0)
            if (out[0] == OBHID_RID_KBD) {
                CHECK_EQ(n, fx_keylog[kbd].len);
                CHECK_MEM(out, fx_keylog[kbd].data, 10);
                kbd++;
            }
    }
    CHECK_EQ(kbd, FX_KEYLOG_N);
    CHECK_EQ(core.diag.rep_kbd, 39);
    CHECK_EQ(core.diag.rep_touch, 61);
    CHECK_EQ(core.diag.if0_msgs, 14);
    CHECK_EQ(core.diag.if0_f0, if0_f0);
    CHECK_EQ(core.diag.rx_desync, 0);
    CHECK_EQ(core.diag.dropped, 0);
    CHECK_EQ(rig.dc_tx_writes, 0);
}

TEST(test_core_budget)
{
    uint8_t p[12] = {0};

    start(0, 0);
    for (int i = 0; i < 100; i++)
        rig_dc_push_frame(&rig, 0, p, sizeof p);
    obhid_core_poll(&core);
    CHECK_EQ(core.diag.rx_frames, 16);
    CHECK_EQ(core.diag.rx_max, 100 * 24);
}

TEST(test_core_mbox_echo)
{
    start(0, 0);
    rig_mb_push(&rig, 2, 5ULL << 52 | 0x1234);   /* syslog */
    rig_mb_push(&rig, 2, 1ULL << 52 | 4ULL << 44); /* buffer request */
    obhid_core_poll(&core);
    CHECK_EQ(rig.nsent, 1);
    CHECK_EQ(rig.sent[0].ep, 2);
    CHECK_EQ(rig.sent[0].msg, 5ULL << 52 | 0x1234);
    CHECK_EQ(core.diag.mbox_rx, 2);
    CHECK_EQ(core.diag.mbox_echo, 1);
    CHECK_EQ(core.diag.mbox_ignored, 1);
}

TEST(test_core_collections_gate)
{
    uint8_t out[OBHID_REPORT_MAX];

    start(OBHID_COL_KBD, 0);
    ptp_mode();
    for (int i = 0; i < FX_TOUCH_N; i++)
        push_body(1, fx_touch[i].data, fx_touch[i].len);
    for (int i = 0; i < 8; i++)
        obhid_core_poll(&core);
    CHECK_EQ(core.diag.rep_touch, 61);
    CHECK_EQ(obhid_queue_pop(&core.q, out, sizeof out), 0);
}

TEST(test_queue_overflow_keeps_newest_state)
{
    uint8_t r[10] = {1}, out[OBHID_REPORT_MAX], last[10] = {1};

    start(0, 0);
    for (int i = 0; i < 39; i++) {
        r[3] = (uint8_t)(4 + i);
        obhid_queue_push(&core.q, r, 10, &core.diag);
    }
    obhid_queue_push(&core.q, last, 10, &core.diag);
    CHECK_EQ(core.diag.dropped, 8);
    int n, got = 0;
    while ((n = obhid_queue_pop(&core.q, out, sizeof out)) > 0)
        got++;
    CHECK_EQ(got, OBHID_QUEUE);
    CHECK_MEM(out, last, 10);
}

TEST(test_core_reinit_drops_partial)
{
    uint8_t p[8 + 10] = {0}, out[OBHID_REPORT_MAX];
    struct obhid_io io;

    start(OBHID_COL_KBD, 0);
    p[2] = 10; p[8] = 1;
    rig_dc_push_frame(&rig, 2, p, sizeof p);
    rig.dc_wr -= 8;                           /* the FIFO holds the front half of a frame */
    obhid_core_poll(&core);
    CHECK_EQ(core.diag.rx_frames, 0);

    memset(&rig, 0, sizeof rig);
    rig_io(&rig, &io);
    obhid_core_init(&core, &io, OBHID_COL_KBD, 0);
    rig_dc_push_frame(&rig, 2, p, sizeof p);
    obhid_core_poll(&core);
    CHECK_EQ(core.diag.rx_frames, 1);
    CHECK_EQ(core.diag.rx_desync, 0);
    CHECK_EQ(obhid_queue_pop(&core.q, out, sizeof out), 10);
}

TEST(test_core_init_keeps_flags)
{
    start(OBHID_COL_KBD, 0x7);
    CHECK_EQ(core.diag.rec_flags, 0x7);
    CHECK_EQ(core.diag.collections, OBHID_COL_KBD);
}

/* ---- Input Mode switch (C2): one all-up report in the old mode, then silence until all contacts are up ---- */

static int pop(uint8_t *out) { return obhid_queue_pop(&core.q, out, OBHID_REPORT_MAX); }

static void feed_touch(int i)
{
    push_body(1, fx_touch[i].data, fx_touch[i].len);
    obhid_core_poll(&core);
}

TEST(test_core_mode_switch_all_up_once)
{
    uint8_t out[OBHID_REPORT_MAX], set[2] = {OBHID_RID_INPUT_MODE, 0};

    start(OBHID_COL_KBD | OBHID_COL_PTP, 0);
    ptp_mode();
    feed_touch(0);                       /* id 1 state 1: created, not touching, no report (CU1-1) */
    CHECK_EQ(pop(out), 0);
    feed_touch(1);                       /* id 1 state 4, button 1: a Tip */
    CHECK_EQ(pop(out), 35);
    CHECK_EQ(out[0], OBHID_RID_PTP);
    CHECK_EQ(out[2], 1);
    CHECK_EQ(out[1] & 3, 3);
    CHECK_EQ(out[34], 1);
    CHECK_EQ(pop(out), 0);

    CHECK_EQ(obhid_core_feature_set(&core, set, 2), 0);
    CHECK_EQ(core.ptp.mode, 0);          /* the new mode is in force */
    CHECK_EQ(pop(out), 35);              /* the all-up is in the OLD (PTP) format */
    CHECK_EQ(out[0], OBHID_RID_PTP);
    CHECK_EQ(out[1], 0x01);              /* Tip 0 */
    CHECK_EQ(out[2], 1);
    CHECK_EQ(out[33], 1);
    CHECK_EQ(out[34], 0);                /* button up */
    CHECK_EQ(pop(out), 0);               /* exactly one */

    feed_touch(2);                       /* id 1 state 4: still touching, held back */
    CHECK_EQ(pop(out), 0);
    feed_touch(3);                       /* n = 0: clears wait_up, still nothing */
    CHECK_EQ(pop(out), 0);
    CHECK_EQ(core.ptp.wait_up, 0);
    for (int i = 4; i <= 14; i++) {      /* state-1 records and empty frames: not touching, nothing */
        feed_touch(i);
        CHECK_EQ(pop(out), 0);
    }
    feed_touch(15);                      /* id 6 state 4 (and id 7 state 1): reported, in mouse format */
    CHECK_EQ(pop(out), 6);
    CHECK_EQ(out[0], OBHID_RID_MOUSE);
    CHECK_EQ(pop(out), 0);
    CHECK_EQ(rig.dc_tx_writes, 0);
}

TEST(test_core_mode_switch_mouse_to_ptp_all_up_in_old_format)
{
    uint8_t out[OBHID_REPORT_MAX], set[2] = {OBHID_RID_INPUT_MODE, 3};

    start(OBHID_COL_PTP, 0);
    feed_touch(1);                       /* mode 0: a mouse report */
    CHECK_EQ(pop(out), 6);
    CHECK_EQ(obhid_core_feature_set(&core, set, 2), 0);
    CHECK_EQ(core.ptp.mode, 3);
    CHECK_EQ(pop(out), 6);               /* old format: mouse report, button up */
    CHECK_EQ(out[0], OBHID_RID_MOUSE);
    CHECK_EQ(out[1], 0);
    CHECK_EQ(pop(out), 0);
    CHECK_EQ(core.ptp.wait_up, 1);
}

TEST(test_core_mode_same_no_report)
{
    uint8_t out[OBHID_REPORT_MAX], set[2] = {OBHID_RID_INPUT_MODE, 3};

    start(OBHID_COL_PTP, 0);
    ptp_mode();
    feed_touch(1);   /* id 1 state 4 (fx_touch[0] is state 1: not touching since CU1-1) */
    CHECK_EQ(pop(out), 35);
    CHECK_EQ(obhid_core_feature_set(&core, set, 2), 0);   /* 3 while in 3 */
    CHECK_EQ(pop(out), 0);
    CHECK_EQ(core.ptp.wait_up, 0);
    CHECK_EQ(core.ptp.ndown, 1);
}

TEST(test_core_sel_no_all_up)
{
    uint8_t out[OBHID_REPORT_MAX], set[2] = {OBHID_RID_FUNC_SWITCH, 1};

    start(OBHID_COL_PTP, 0);
    ptp_mode();
    feed_touch(1);   /* id 1 state 4 (fx_touch[0] is state 1: not touching since CU1-1) */
    CHECK_EQ(pop(out), 35);
    CHECK_EQ(obhid_core_feature_set(&core, set, 2), 0);
    CHECK_EQ(pop(out), 0);
    CHECK_EQ(core.ptp.wait_up, 0);
    CHECK_EQ(core.ptp.sel, 1);
}

TEST(test_core_feature_set_errors_and_nothing_held)
{
    uint8_t out[OBHID_REPORT_MAX], set[2] = {OBHID_RID_INPUT_MODE, 3}, bad[2] = {OBHID_RID_CAPS, 1};

    start(OBHID_COL_PTP, 0);
    CHECK_EQ(obhid_core_feature_set(&core, set, 2), 0);   /* nothing held: no report, no wait */
    CHECK_EQ(pop(out), 0);
    CHECK_EQ(core.ptp.wait_up, 0);
    CHECK_EQ(obhid_core_feature_set(&core, bad, 2), -1);
    CHECK_EQ(obhid_core_feature_set(&core, set, 1), -1);
    CHECK_EQ(pop(out), 0);
}

TEST(test_core_mode_switch_no_ptp_collection)
{
    uint8_t out[OBHID_REPORT_MAX], set[2] = {OBHID_RID_INPUT_MODE, 3};

    start(OBHID_COL_KBD, 0);
    CHECK_EQ(obhid_core_feature_set(&core, set, 2), 0);
    CHECK_EQ(core.ptp.mode, 3);
    CHECK_EQ(pop(out), 0);
    CHECK_EQ(core.ptp.wait_up, 0);
}

/* ---- C4: GET_INPUT_REPORT data, resume all-up ---- */

static void route_kbd_fx(int i)
{
    uint8_t p[8 + 10] = {0};

    p[2] = 10;
    memcpy(p + 8, fx_keylog[i].data, 10);
    obhid_core_route(&core, 2, p, sizeof p);
}

TEST(test_core_input_report_ids)
{
    uint8_t out[OBHID_REPORT_MAX];

    start(OBHID_COL_KBD, 0);
    CHECK_EQ(obhid_core_input_report(&core, 1, out, sizeof out), 10);   /* before any key: all-zero state */
    CHECK_EQ(out[0], 1);
    for (int i = 1; i < 10; i++)
        CHECK_EQ(out[i], 0);
    route_kbd_fx(0);                                                     /* 'a' down */
    memset(out, 0xee, sizeof out);
    CHECK_EQ(obhid_core_input_report(&core, 1, out, sizeof out), 10);
    CHECK_MEM(out, fx_keylog[0].data, 10);
    CHECK_EQ(obhid_core_input_report(&core, 1, out, 5), -1);             /* cap too small */
    CHECK_EQ(obhid_core_input_report(&core, 1, out, 10), 10);            /* exact cap */
    CHECK_EQ(obhid_core_input_report(&core, 7, out, sizeof out), -1);    /* consumer collection off */
    CHECK_EQ(obhid_core_input_report(&core, 3, out, sizeof out), -1);    /* ptp collection off */
    CHECK_EQ(obhid_core_input_report(&core, 2, out, sizeof out), -1);
    CHECK_EQ(obhid_core_input_report(&core, 9, out, sizeof out), -1);
    CHECK_EQ(obhid_core_input_report(&core, 0, out, sizeof out), -1);
    CHECK_EQ(obhid_core_input_report(&core, 4, out, sizeof out), -1);    /* feature ids are not input reports */

    start(OBHID_COL_CONSUMER, 0);
    CHECK_EQ(obhid_core_input_report(&core, 1, out, sizeof out), -1);    /* keyboard collection off */
    CHECK_EQ(obhid_core_input_report(&core, 7, out, sizeof out), 2);
    CHECK_EQ(out[0], 7);
    CHECK_EQ(out[1], 0);
    CHECK_EQ(obhid_core_input_report(&core, 7, out, 1), -1);
    core.consumer = 0x05;
    CHECK_EQ(obhid_core_input_report(&core, 7, out, sizeof out), 2);
    CHECK_EQ(out[1], 0x05);
}

TEST(test_core_input_report_ptp)
{
    uint8_t out[OBHID_REPORT_MAX];

    start(OBHID_COL_PTP, 0);
    ptp_mode();
    CHECK_EQ(obhid_core_input_report(&core, 3, out, sizeof out), 35);    /* nothing yet: no contacts, button up */
    CHECK_EQ(out[0], 3);
    for (int i = 1; i < 35; i++)
        CHECK_EQ(out[i], 0);
    feed_touch(0);
    feed_touch(1);                                                       /* button 1 */
    CHECK_EQ(core.ptp.button, 1);
    memset(out, 0xee, sizeof out);
    CHECK_EQ(obhid_core_input_report(&core, 3, out, sizeof out), 35);
    CHECK_EQ(out[0], 3);
    for (int i = 1; i < 31; i++)
        CHECK_EQ(out[i], 0);                                             /* no contacts */
    CHECK_EQ(out[31] | out[32] << 8, core.ptp.last_scan);
    CHECK(core.ptp.last_scan != 0);
    CHECK_EQ(out[33], 0);                                                /* Contact Count 0 */
    CHECK_EQ(out[34], 1);                                                /* button */
    CHECK_EQ(obhid_core_input_report(&core, 3, out, 34), -1);
    CHECK_EQ(obhid_core_input_report(&core, 2, out, sizeof out), 6);
    CHECK_EQ(out[0], 2);
    CHECK_EQ(out[1], 1);
    for (int i = 2; i < 6; i++)
        CHECK_EQ(out[i], 0);
    CHECK_EQ(obhid_core_input_report(&core, 2, out, 5), -1);
    CHECK_EQ(obhid_core_input_report(&core, 1, out, sizeof out), -1);    /* keyboard collection off */
    CHECK_EQ(rig.dc_tx_writes, 0);
}

TEST(test_core_input_report_const_and_state)
{
    uint8_t out[OBHID_REPORT_MAX];
    struct obhid_core before;

    start(OBHID_COL_KBD | OBHID_COL_PTP | OBHID_COL_CONSUMER, 0);
    route_kbd_fx(0);
    memcpy(&before, &core, sizeof core);
    CHECK_EQ(obhid_core_input_report(&core, 1, out, sizeof out), 10);
    CHECK_EQ(obhid_core_input_report(&core, 3, out, sizeof out), 35);
    CHECK_EQ(obhid_core_input_report(&core, 7, out, 1), -1);
    CHECK_MEM(&before, &core, sizeof core);                              /* a read changes nothing */
}

TEST(test_core_resume_releases)
{
    uint8_t out[OBHID_REPORT_MAX], zero[10] = {1, 0};

    /* key held -> one all-zero report 1 */
    start(OBHID_COL_KBD, 0);
    route_kbd_fx(0);
    CHECK_EQ(pop(out), 10);                                              /* the key-down itself */
    CHECK_EQ(pop(out), 0);
    obhid_core_resume(&core);
    CHECK_EQ(pop(out), 10);
    CHECK_MEM(out, zero, 10);
    CHECK_EQ(pop(out), 0);
    CHECK_MEM(core.kbd_last, zero, 10);                                  /* stored */
    CHECK_EQ(obhid_core_input_report(&core, 1, out, sizeof out), 10);
    CHECK_MEM(out, zero, 10);

    /* modifier alone also counts as held */
    start(OBHID_COL_KBD, 0);
    {
        uint8_t p[8 + 10] = {0};
        p[2] = 10; p[8] = 1; p[9] = 0x02;                                /* left shift */
        obhid_core_route(&core, 2, p, sizeof p);
    }
    CHECK_EQ(pop(out), 10);
    obhid_core_resume(&core);
    CHECK_EQ(pop(out), 10);
    CHECK_MEM(out, zero, 10);

    /* a key in the sixth slot (byte 8, the last byte resume looks at) counts too */
    start(OBHID_COL_KBD, 0);
    {
        uint8_t p[8 + 10] = {0};
        p[2] = 10; p[8] = 1; p[8 + 8] = 0x05;
        obhid_core_route(&core, 2, p, sizeof p);
    }
    CHECK_EQ(pop(out), 10);
    obhid_core_resume(&core);
    CHECK_EQ(pop(out), 10);
    CHECK_MEM(out, zero, 10);

    /* nothing held -> nothing pushed */
    start(OBHID_COL_KBD | OBHID_COL_PTP | OBHID_COL_CONSUMER, 0);
    obhid_core_resume(&core);
    CHECK_EQ(pop(out), 0);
    route_kbd_fx(0);
    route_kbd_fx(1);                                                     /* released */
    while (pop(out) > 0)
        ;
    obhid_core_resume(&core);
    CHECK_EQ(pop(out), 0);
}

TEST(test_core_resume_consumer_and_ptp)
{
    uint8_t out[OBHID_REPORT_MAX];

    /* order: report 1, report 7, ptp all-up */
    start(OBHID_COL_KBD | OBHID_COL_PTP | OBHID_COL_CONSUMER, 0);
    ptp_mode();
    feed_touch(1);                                                       /* id 1 held */
    CHECK_EQ(pop(out), 35);
    route_kbd_fx(0);
    CHECK_EQ(pop(out), 10);
    core.consumer = 0x04;
    obhid_core_resume(&core);
    CHECK_EQ(pop(out), 10);
    CHECK_EQ(out[0], 1);
    CHECK_EQ(out[3], 0);
    CHECK_EQ(pop(out), 2);
    CHECK_EQ(out[0], 7);
    CHECK_EQ(out[1], 0);
    CHECK_EQ(core.consumer, 0);
    CHECK_EQ(pop(out), 35);
    CHECK_EQ(out[0], OBHID_RID_PTP);
    CHECK_EQ(out[1], 0x01);                                              /* Tip 0, Confidence 1 */
    CHECK_EQ(out[2], 1);
    CHECK_EQ(out[33], 1);
    CHECK_EQ(pop(out), 0);
    CHECK_EQ(core.ptp.ndown, 0);
    CHECK_EQ(core.ptp.wait_up, 1);

    /* the button alone is held in mode 3 */
    start(OBHID_COL_PTP, 0);
    ptp_mode();
    core.ptp.button = 1;
    obhid_core_resume(&core);
    CHECK_EQ(pop(out), 35);
    CHECK_EQ(out[34], 0);
    CHECK_EQ(out[33], 0);
    CHECK_EQ(pop(out), 0);

    /* mouse mode: the all-up is a mouse report */
    start(OBHID_COL_PTP, 0);
    feed_touch(1);   /* id 1 state 4 (fx_touch[0] is state 1: not touching since CU1-1) */
    CHECK_EQ(pop(out), 6);
    obhid_core_resume(&core);
    CHECK_EQ(pop(out), 6);
    CHECK_EQ(out[0], OBHID_RID_MOUSE);
    CHECK_EQ(out[1], 0);
    CHECK_EQ(pop(out), 0);
}

TEST(test_core_resume_disabled_collections)
{
    uint8_t out[OBHID_REPORT_MAX];

    start(OBHID_COL_KBD, 0);
    ptp_mode();
    route_kbd_fx(0);
    core.consumer = 0x01;
    core.ptp.ndown = 1;                  /* cannot happen with the collection off; resume must still not touch it */
    core.ptp.down_id[0] = 1;
    while (pop(out) > 0)
        ;
    obhid_core_resume(&core);
    CHECK_EQ(pop(out), 10);              /* only the keyboard */
    CHECK_EQ(pop(out), 0);
    CHECK_EQ(core.consumer, 1);          /* consumer collection off: untouched */
    CHECK_EQ(core.ptp.ndown, 1);

    start(OBHID_COL_CONSUMER, 0);
    core.kbd_last[3] = 4;                /* keyboard collection off: no report 1 */
    core.consumer = 0x01;
    obhid_core_resume(&core);
    CHECK_EQ(pop(out), 2);
    CHECK_EQ(out[0], 7);
    CHECK_EQ(pop(out), 0);
}

TEST(test_core_resume_twice_quiet)
{
    uint8_t out[OBHID_REPORT_MAX];

    start(OBHID_COL_KBD | OBHID_COL_PTP | OBHID_COL_CONSUMER, 0);
    ptp_mode();
    feed_touch(1);   /* id 1 state 4 (fx_touch[0] is state 1: not touching since CU1-1) */
    route_kbd_fx(0);
    core.consumer = 0x02;
    while (pop(out) > 0)
        ;
    obhid_core_resume(&core);
    CHECK_EQ(pop(out), 10);
    CHECK_EQ(pop(out), 2);
    CHECK_EQ(pop(out), 35);
    CHECK_EQ(pop(out), 0);
    obhid_core_resume(&core);
    CHECK_EQ(pop(out), 0);               /* second resume pushes nothing */
    obhid_core_resume(&core);
    CHECK_EQ(pop(out), 0);
}

TEST(test_core_resume_drops_partial_frame)
{
    uint8_t p[8 + 10] = {0}, out[OBHID_REPORT_MAX];

    start(OBHID_COL_KBD, 0);
    p[2] = 10; p[8] = 1; p[11] = 0x04;
    rig_dc_push_frame(&rig, 2, p, sizeof p);
    rig.dc_wr -= 8;                      /* the FIFO holds the front half of a frame: rx is mid-frame after the poll */
    obhid_core_poll(&core);
    CHECK_EQ(core.diag.rx_frames, 0);
    CHECK(core.rx.have != 0);            /* a partial frame is held */
    obhid_core_resume(&core);
    CHECK_EQ(core.rx.have, 0);
    CHECK_EQ(core.rx.need, 0);
    CHECK_EQ(pop(out), 0);               /* no key was held */

    memset(&rig, 0, sizeof rig);         /* the device side restarts at a frame boundary */
    {
        struct obhid_io io;
        rig_io(&rig, &io);
        core.io = io;
    }
    rig_dc_push_frame(&rig, 2, p, sizeof p);
    obhid_core_poll(&core);
    CHECK_EQ(core.diag.rx_frames, 1);
    CHECK_EQ(core.diag.rx_desync, 0);
    CHECK_EQ(core.diag.rx_badcsum, 0);
    CHECK_EQ(pop(out), 10);
    CHECK_EQ(out[3], 0x04);
    CHECK_EQ(rig.dc_tx_writes, 0);       /* resume sends nothing to the device */
    CHECK_EQ(rig.nsent, 0);
}

/* ---- C6: Fn layer in the core ---- */

TEST(test_core_fn_consumer_reports)
{
    uint8_t out[OBHID_REPORT_MAX];

    start(OBHID_COL_KBD | OBHID_COL_PTP | OBHID_COL_CONSUMER, 0);
    CHECK_EQ(core.fn.mode, OBHID_FN_MODE_FKEYS);
    CHECK_EQ(core.fn.consumer_on, 1);

    route_kbd_fx(26);                                                    /* Fn */
    CHECK_EQ(pop(out), 10);
    CHECK_EQ(out[0], 1);
    CHECK_EQ(out[3], 0);
    CHECK_EQ(out[9], 0x02);
    CHECK_EQ(pop(out), 0);                                               /* consumer unchanged: no report 7 */

    route_kbd_fx(38);                                                    /* Fn + F12 */
    CHECK_EQ(pop(out), 10);
    CHECK_EQ(out[0], 1);
    CHECK_EQ(out[3], 0);                                                 /* the media key is not a keyboard usage */
    CHECK_EQ(pop(out), 2);
    CHECK_EQ(out[0], 7);
    CHECK_EQ(out[1], 0x10);
    CHECK_EQ(pop(out), 0);
    CHECK_EQ(core.consumer, 0x10);

    route_kbd_fx(26);                                                    /* F12 up, Fn still down */
    CHECK_EQ(pop(out), 10);
    CHECK_EQ(pop(out), 2);
    CHECK_EQ(out[0], 7);
    CHECK_EQ(out[1], 0);
    CHECK_EQ(pop(out), 0);

    route_kbd_fx(1);                                                     /* everything up */
    CHECK_EQ(pop(out), 10);
    CHECK_EQ(out[0], 1);
    CHECK_EQ(out[3] | out[9], 0);
    CHECK_EQ(pop(out), 0);
    CHECK_EQ(core.consumer, 0);
    CHECK_MEM(core.kbd_last, out, 10);
    CHECK_EQ(obhid_core_input_report(&core, 7, out, sizeof out), 2);
    CHECK_EQ(out[1], 0);
}

TEST(test_core_fn_consumer_disabled)
{
    uint8_t out[OBHID_REPORT_MAX];

    start(OBHID_COL_KBD, 0);
    CHECK_EQ(core.fn.consumer_on, 0);
    route_kbd_fx(38);                                                    /* Fn + F12 */
    CHECK_EQ(pop(out), 10);
    CHECK_EQ(out[3], 0x45);                                              /* passes as the F12 key */
    CHECK_EQ(pop(out), 0);                                               /* never a report 7 */
    route_kbd_fx(26);
    route_kbd_fx(1);
    while (pop(out) > 0)
        CHECK_EQ(out[0], 1);
    CHECK_EQ(core.consumer, 0);
}

TEST(test_core_fn_media_mode_in_core)
{
    uint8_t out[OBHID_REPORT_MAX];

    start(OBHID_COL_KBD | OBHID_COL_CONSUMER, 0);
    obhid_fn_init(&core.fn, OBHID_FN_MODE_MEDIA, 1);                     /* what the glue does after ReadFnMode */
    route_kbd_fx(25);                                                    /* F12, no Fn: Volume Up */
    CHECK_EQ(pop(out), 10);
    CHECK_EQ(out[3], 0);
    CHECK_EQ(pop(out), 2);
    CHECK_EQ(out[1], 0x10);
}

TEST(test_core_fn_consumer_without_kbd_collection)
{
    uint8_t out[OBHID_REPORT_MAX];

    start(OBHID_COL_CONSUMER, 0);                                        /* report 1 is disabled, report 7 still flows */
    route_kbd_fx(38);
    CHECK_EQ(pop(out), 2);
    CHECK_EQ(out[0], 7);
    CHECK_EQ(out[1], 0x10);
    CHECK_EQ(pop(out), 0);
}

TEST(test_core_resume_consumer)
{
    uint8_t out[OBHID_REPORT_MAX];

    start(OBHID_COL_KBD | OBHID_COL_CONSUMER, 0);
    route_kbd_fx(38);                                                    /* Fn + F12 held */
    CHECK_EQ(pop(out), 10);
    CHECK_EQ(pop(out), 2);
    CHECK_EQ(pop(out), 0);
    obhid_core_resume(&core);
    CHECK_EQ(pop(out), 10);                                              /* report 1: Fn bit (byte 9) was set, all zero now */
    CHECK_EQ(out[0], 1);
    CHECK_EQ(out[3] | out[9], 0);
    CHECK_EQ(pop(out), 2);
    CHECK_EQ(out[0], 7);
    CHECK_EQ(out[1], 0);
    CHECK_EQ(pop(out), 0);
    CHECK_EQ(core.consumer, 0);
    CHECK_EQ(core.fn.nkeys, 0);
    CHECK_EQ(core.fn.consumer, 0);

    /* media key held without Fn bit in byte 9 (MEDIA mode): report 1 byte 1..8 are zero, report 7 is released */
    start(OBHID_COL_KBD | OBHID_COL_CONSUMER, 0);
    obhid_fn_init(&core.fn, OBHID_FN_MODE_MEDIA, 1);
    route_kbd_fx(25);
    CHECK_EQ(pop(out), 10);
    CHECK_EQ(pop(out), 2);
    obhid_core_resume(&core);
    CHECK_EQ(pop(out), 2);
    CHECK_EQ(out[0], 7);
    CHECK_EQ(out[1], 0);
    CHECK_EQ(pop(out), 0);
    route_kbd_fx(25);                                                    /* the key is still down after resume: a new press */
    CHECK_EQ(pop(out), 10);
    CHECK_EQ(pop(out), 2);
    CHECK_EQ(out[1], 0x10);
}

/* C4 review L1: resume looks at report 1 byte 9 too (Fn bits 1-7 and Eject): a byte-9-only state is released */
TEST(test_core_resume_byte9_only)
{
    uint8_t out[OBHID_REPORT_MAX];

    start(OBHID_COL_KBD, 0);
    route_kbd_fx(26);                                                    /* Fn alone: only byte 9 is nonzero */
    CHECK_EQ(pop(out), 10);
    CHECK_EQ(out[9], 0x02);
    obhid_core_resume(&core);
    CHECK_EQ(pop(out), 10);
    CHECK_EQ(out[0], 1);
    CHECK_EQ(out[9], 0);
    CHECK_EQ(core.kbd_last[9], 0);
    CHECK_EQ(pop(out), 0);
}

/* FR-M3-fix1: the single-deliverer ownership protocol (obhid_deliver_enter/leave); the glue calls each under Dev->lock */
TEST(test_deliver_enter_busy_sets_again)
{
    struct obhid_deliver d = {0, 0};

    CHECK_EQ(obhid_deliver_enter(&d), 1);                /* first caller owns */
    CHECK_EQ(d.delivering, 1);
    CHECK_EQ(d.again, 0);
    CHECK_EQ(obhid_deliver_enter(&d), 0);                /* second caller is not an owner and leaves a note */
    CHECK_EQ(d.again, 1);
    CHECK_EQ(d.delivering, 1);
}

TEST(test_deliver_leave_again_keeps_ownership)
{
    struct obhid_deliver d = {0, 0};

    CHECK_EQ(obhid_deliver_enter(&d), 1);
    CHECK_EQ(obhid_deliver_enter(&d), 0);
    CHECK_EQ(obhid_deliver_leave(&d), 1);                /* one more pass, still the owner */
    CHECK_EQ(d.delivering, 1);
    CHECK_EQ(d.again, 0);
    CHECK_EQ(obhid_deliver_enter(&d), 0);                /* still owned: a new caller is not an owner */
    CHECK_EQ(obhid_deliver_leave(&d), 1);
    CHECK_EQ(obhid_deliver_leave(&d), 0);                /* again clear: released */
    CHECK_EQ(d.delivering, 0);
}

TEST(test_deliver_leave_clear_releases)
{
    struct obhid_deliver d = {0, 0};

    CHECK_EQ(obhid_deliver_enter(&d), 1);
    CHECK_EQ(obhid_deliver_leave(&d), 0);
    CHECK_EQ(d.delivering, 0);
    CHECK_EQ(obhid_deliver_enter(&d), 1);                /* the next caller owns again */
    CHECK_EQ(d.again, 0);
}
