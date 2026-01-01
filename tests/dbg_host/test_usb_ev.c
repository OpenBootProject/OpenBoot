// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* usb_ev_core.c: the one line each record of the debug link's event log gets on the screen, its level, the per-kind rate limit with the held-back events
 * counted, and the ring the driver writes and the main loop reads (dbg_usb_evlog.h: order, overflow, a log that starts over). Draining it into the UI log is
 * glue (usb_ev.c): proven on the hardware, not here. */
#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "dbg/dbg_dwc3.h"
#include "dbg/dbg_usb_evlog.h"
#include "usb_ev_core.h"
#include "usb_watch_core.h"

static struct dwc3_evrec rec(u32 kind, u32 a, u32 b, u32 c, u32 n, u32 arg)
{
    struct dwc3_evrec r;

    memset(&r, 0, sizeof r);
    r.kind = (u8)kind;
    r.a = (u8)a;
    r.b = (u8)b;
    r.c = (u8)c;
    r.n = n;
    r.arg = arg;
    return r;
}

static const char *line(const struct dwc3_evrec *r, u32 age)
{
    static char b[200];

    usb_ev_format(b, sizeof b, r, age);
    return b;
}

TEST(every_kind_reads_as_one_short_line_with_its_cause) {
    struct dwc3_evrec r;

    r = rec(DWC3_EV_CONNECT, 0, 0, 0, 0, 0);
    CHECK_STR(line(&r, 0), "connected (HS)");
    r = rec(DWC3_EV_CONNECT, 4, 0, 0, 0, 0);
    CHECK_STR(line(&r, 0), "connected (SS)");
    r = rec(DWC3_EV_BUS_RESET, 0, 0, 0, 5, 0);
    CHECK_STR(line(&r, 0), "bus reset #5");
    r = rec(DWC3_EV_DISCONNECT, DWC3_LINK_STATE_RX_DET, 1, 0, 3, 0);
    CHECK_STR(line(&r, 0), "disconnect (link DET, session up) #3");
    r = rec(DWC3_EV_DISCONNECT, DWC3_LINK_STATE_U0, 0, 0, 4, 0);
    CHECK_STR(line(&r, 0), "disconnect (link U0) #4");
    r = rec(DWC3_EV_LINK, DWC3_LINK_STATE_U0, DWC3_LINK_STATE_U2, 0, 17, 0);
    CHECK_STR(line(&r, 0), "link U0->U2 #17");
    r = rec(DWC3_EV_ERRATIC, DWC3_LINK_STATE_U0, 0, 0, 1, 0);
    CHECK_STR(line(&r, 0), "PHY error event (link U0) #1");
    r = rec(DWC3_EV_OUT_KICK, 0, 0, 0, 2, 0xff);
    CHECK_STR(line(&r, 0), "OUT endpoint quiet, UpdateTransfer issued (hwo 0xff) #2");
    r = rec(DWC3_EV_OUT_KICK, 1, 0, 0, 3, 0x0f);
    CHECK_STR(line(&r, 0), "OUT endpoint quiet, UpdateTransfer failed, ring armed again (hwo 0xf) #3");
    r = rec(DWC3_EV_IN_KICK, 3, DWC3_INK_UPDATE, 0, 1, 0x3);
    CHECK_STR(line(&r, 0), "EP 0x81 quiet with data queued, UpdateTransfer issued (hwo 0x3) #1");
    r = rec(DWC3_EV_IN_KICK, 5, DWC3_INK_UPDATE_FAILED, 2, 2, 0x1);
    CHECK_STR(line(&r, 0), "EP 0x82 quiet, UpdateTransfer failed (status 2), transfer ended and started again (hwo 0x1) #2");
    r = rec(DWC3_EV_IN_KICK, 3, DWC3_INK_QUIET_RESTART, 0, 3, 0x7);
    CHECK_STR(line(&r, 0), "EP 0x81 still quiet, transfer ended and started again (hwo 0x7) #3");
    r = rec(DWC3_EV_IN_KICK, 3, DWC3_INK_START_FAILED, 1, 4, 0);
    CHECK_STR(line(&r, 0), "EP 0x81 StartTransfer keeps failing (status 1), transfer ended and started again (hwo 0x0) #4");
    r = rec(DWC3_EV_CMD_FAIL, 3, 1, 0, 2, 0x407);
    CHECK_STR(line(&r, 0), "endpoint 3 command 0x407 timed out #2");
    r = rec(DWC3_EV_CMD_FAIL, 2, 0, 2, 1, 0x406);
    CHECK_STR(line(&r, 0), "endpoint 2 command 0x406 failed, status 0x2 #1");
    r = rec(DWC3_EV_LOST, 0, 0, 0, 1, 4096);
    CHECK_STR(line(&r, 0), "events lost: event ring overflow (4096 bytes) #1");
    r = rec(DWC3_EV_RESTART, DWC3_TRIG_REENUM, 0, 0, 2, 0);
    CHECK_STR(line(&r, 0), "core restart by reenum_tick (#2)");
    r = rec(DWC3_EV_RESTART, DWC3_TRIG_RETRY, 0, 0, 3, 0);
    CHECK_STR(line(&r, 0), "core restart by restart retry (#3)");
    r = rec(DWC3_EV_RESTART, DWC3_TRIG_MONITOR, 0, 0, 4, 0);
    CHECK_STR(line(&r, 0), "core restart by monitor usb reset (#4)");
    r = rec(DWC3_EV_RESTART, DWC3_TRIG_RECOVER, DWC3_RC_DISCONNECT, 0, 5, 0);
    CHECK_STR(line(&r, 0), "core restart by recovery from disconnect (#5)");
    r = rec(DWC3_EV_RESTART_FAIL, DWC3_TRIG_REENUM, 0, 0, 2, (u32)DWC3_ETIMEDOUT);
    CHECK_STR(line(&r, 0), "core restart by reenum_tick failed, rc -110, retry in 1 s (#2)");
    r = rec(DWC3_EV_INIT, DWC3_TRIG_START, 0, 0, 0, 0);
    CHECK_STR(line(&r, 0), "core init by debug core start");
    r = rec(DWC3_EV_INIT, DWC3_TRIG_HANDOVER_ABORT, 0, 0, 0, (u32)DWC3_EIO);
    CHECK_STR(line(&r, 0), "core init by sideload handover aborted failed, rc -5");
    r = rec(DWC3_EV_HALT, 0, 0, 0, 0, 0);
    CHECK_STR(line(&r, 0), "core halted for the sideload handover");
    r = rec(DWC3_EV_SESSION_OPEN, 0, 0, 0, 4, 0);
    CHECK_STR(line(&r, 0), "KIS session open #4");
    r = rec(DWC3_EV_RESTART, DWC3_TRIG_REATTACH, 0, 0, 3, 0);
    CHECK_STR(line(&r, 0), "core restart by Type-C re-attach (#3)");
    r = rec(DWC3_EV_RESTART, DWC3_TRIG_VDM, 0, 0, 4, 0);
    CHECK_STR(line(&r, 0), "core restart by debug-USB VDM (#4)");
    r = rec(DWC3_EV_RECONNECT, DWC3_RECONN_DONE, 1, 0, 2, 0);
    CHECK_STR(line(&r, 0), "reconnect done (USB2 PHY suspend was set, cleared) #2");
    CHECK_EQ(usb_ev_level(&r), USB_EV_WARN);
    r = rec(DWC3_EV_RECONNECT, DWC3_RECONN_DONE, 0, 0, 2, 0);
    CHECK_STR(line(&r, 0), "reconnect done (USB2 PHY suspend was clear) #2");
    r = rec(DWC3_EV_RECONNECT, DWC3_RECONN_FAILED, 0, 0, 2, (u32)DWC3_ETIMEDOUT);
    CHECK_STR(line(&r, 0), "reconnect failed, rc -110, retry in 1 s (USB2 PHY suspend was clear) #2");
    CHECK_EQ(usb_ev_level(&r), USB_EV_ERROR);
    r = rec(DWC3_EV_RECONNECT, DWC3_RECONN_LIVE, 0, 0, 0, 0);
    CHECK_STR(line(&r, 0), "reconnect declined: session live");
    CHECK_EQ(usb_ev_level(&r), USB_EV_INFO);
    r = rec(DWC3_EV_RECONNECT, DWC3_RECONN_RESET_SEEN, 0, 0, 0, 0);
    CHECK_STR(line(&r, 0), "reconnect declined: the host's bus reset has come");
    r = rec(DWC3_EV_RECONNECT, DWC3_RECONN_BUSY, 0, 0, 0, 0);
    CHECK_STR(line(&r, 0), "reconnect declined: a restart is pending");
    r = rec(DWC3_EV_RECONNECT, DWC3_RECONN_DARK, 0, 0, 0, 0);
    CHECK_STR(line(&r, 0), "reconnect declined: dark boot");
    for (u32 e = 0; e < DWC3_END_N; e++) {
        static const char *const want[] = {"bus reset", "disconnect", "core restart", "handover halt", "new configuration"};
        char t[80];

        r = rec(DWC3_EV_SESSION_CLOSE, e, 0, 0, 4, 0);
        snprintf(t, sizeof t, "KIS session closed by %s #4", want[e]);
        CHECK_STR(line(&r, 0), t);
    }
}

TEST(the_frozen_event_and_its_snapshot_read_as_screen_lines) {
    struct dwc3_evrec r = rec(DWC3_EV_FROZEN, DWC3_FRZ_PUSH_WEDGED | DWC3_FRZ_IN_QUEUE, 0, 0, 2, 0xf);
    struct dwc3_frozen f;
    char b[300];

    CHECK_STR(line(&r, 0), "frozen both ways (OUT hwo 0xf, TADFU push stalled, IN queue unread), recovering (#2)");
    r = rec(DWC3_EV_FROZEN, DWC3_FRZ_IN_QUEUE, 0, 0, 3, 0x3);
    CHECK_STR(line(&r, 0), "frozen both ways (OUT hwo 0x3, IN queue unread), recovering (#3)");
    memset(&f, 0, sizeof f);
    f.n = 2;
    f.gsts = 0x1;
    f.dsts = 0x00020000;
    f.depcmd[0] = 0x8;
    f.hwo[0] = 0xf;
    f.used[0] = 1;
    f.idle_ms[0] = 3100;
    f.idle_ms[1] = DWC3_DIAG_NEVER;
    f.dart_ok = 1;
    f.dart_err[0] = 0x80000010;
    usb_ev_format_frozen(b, sizeof b, &f, 0, false);
    CHECK_STR(b, "frozen #2 record: GSTS 0x00000001 DSTS 0x00020000 GEVNTCOUNT 0x0 DEPCMD ep2 0x00000008 ep3 0x00000000 ep5 0x00000000");
    usb_ev_format_frozen(b, sizeof b, &f, 1, true);
    CHECK_STR(b, "frozen #2 rings: HWO out 0xf 0x81 0x0 0x82 0x0, queued 0x81 1 0x82 0, last completion out 3100 ms 0x81 never 0x82 0 ms");
    usb_ev_format_frozen(b, sizeof b, &f, 2, false);
    CHECK_STR(b, "frozen #2 dart-usb0 +0x40..: 80000010 00000000 00000000 00000000 00000000 00000000 00000000 00000000 +0x1100..: 00000000 00000000 00000000 00000000 00000000 00000000 00000000 00000000");
    f.dart_ok = 0;
    usb_ev_format_frozen(b, sizeof b, &f, 2, false);
    CHECK_STR(b, "frozen #2 dart-usb0: not read (no base, or the guarded read faulted)");
    usb_ev_format_frozen(b, sizeof b, &f, 0, true);
    CHECK(strstr(b, "record (after re-enumeration):") != NULL);
}

TEST(a_record_that_is_no_known_kind_still_prints_something) {
    struct dwc3_evrec r = rec(200, 1, 2, 3, 9, 0);

    CHECK_STR(line(&r, 0), "event 200 (1 2 3) #9");
    r = rec(DWC3_EV_RESTART, 99, 0, 0, 1, 0);
    CHECK_STR(line(&r, 0), "core restart by ? (#1)");
}

TEST(the_levels_warn_on_trouble_and_error_on_failure) {
    struct dwc3_evrec r;

    for (u32 k = DWC3_EV_NONE; k < DWC3_EV_N; k++) {
        int want = USB_EV_INFO;

        r = rec(k, 0, 0, 0, 1, 0);
        if (k == DWC3_EV_DISCONNECT || k == DWC3_EV_ERRATIC || k == DWC3_EV_CMD_FAIL || k == DWC3_EV_LOST || k == DWC3_EV_RESTART || k == DWC3_EV_RECONNECT || k == DWC3_EV_OUT_KICK || k == DWC3_EV_IN_KICK || k == DWC3_EV_FROZEN) /* a = 0 is DWC3_RECONN_DONE */
            want = USB_EV_WARN;
        if (k == DWC3_EV_RESTART_FAIL)
            want = USB_EV_ERROR;
        CHECK_EQ(usb_ev_level(&r), want);
    }
    r = rec(DWC3_EV_INIT, DWC3_TRIG_START, 0, 0, 0, (u32)DWC3_EIO);
    CHECK_EQ(usb_ev_level(&r), USB_EV_ERROR);
}

TEST(a_record_that_waited_for_the_main_loop_says_how_long_ago_it_happened) {
    struct dwc3_evrec r = rec(DWC3_EV_BUS_RESET, 0, 0, 0, 5, 0);

    CHECK_STR(line(&r, 0), "bus reset #5");
    CHECK_STR(line(&r, USB_EV_AGE_NOTE_MS - 1), "bus reset #5");
    CHECK_STR(line(&r, 1500), "bus reset #5 (1.5 s ago)");
    CHECK_STR(line(&r, 4234), "bus reset #5 (4.2 s ago)");
}

TEST(the_text_is_cut_not_overrun_in_a_short_buffer) {
    struct dwc3_evrec r = rec(DWC3_EV_RESTART, DWC3_TRIG_RECOVER, DWC3_RC_DISCONNECT, 0, 5, 0);
    char b[12];

    memset(b, 'x', sizeof b);
    CHECK(usb_ev_format(b, 8, &r, 9000) > 8);
    CHECK_EQ(b[7], 0);
    CHECK_EQ(b[8], 'x');
    CHECK_STR(b, "core re");
}

TEST(the_lost_line_counts) {
    char b[80];

    usb_ev_format_lost(b, sizeof b, 7);
    CHECK_STR(b, "7 USB events lost before the screen saw them");
}

/* ---- the rate limit ---- */

TEST(the_first_event_of_a_kind_prints_and_the_rest_within_the_window_are_held_and_counted) {
    struct usb_ev_limit l;
    struct dwc3_evrec r = rec(DWC3_EV_LINK, 0, 2, 0, 1, 0), last;
    u32 held;

    memset(&l, 0, sizeof l);
    CHECK(usb_ev_admit(&l, &r, 100));
    r.n = 2;
    CHECK(!usb_ev_admit(&l, &r, 200));
    r.n = 3;
    CHECK(!usb_ev_admit(&l, &r, 300));
    r.n = 4;
    r.b = 3;
    CHECK(!usb_ev_admit(&l, &r, 400));
    CHECK(!usb_ev_held_due(&l, 100 + EV_GATE_MIN_MS - 1, &last, &held)); /* not yet */
    CHECK(usb_ev_held_due(&l, 100 + EV_GATE_MIN_MS, &last, &held));
    CHECK_EQ(held, 3);
    CHECK_EQ(last.n, 4); /* the newest */
    CHECK_EQ(last.b, 3);
    CHECK(!usb_ev_held_due(&l, 100 + EV_GATE_MIN_MS, &last, &held)); /* once */
    {
        char b[120];

        usb_ev_format_held(b, sizeof b, &last, held);
        CHECK_STR(b, "link U0->U3 #4 (+2 more held back)");
    }
}

TEST(one_held_event_comes_out_as_its_own_line_without_a_count) {
    struct usb_ev_limit l;
    struct dwc3_evrec r = rec(DWC3_EV_BUS_RESET, 0, 0, 0, 1, 0), last;
    u32 held;
    char b[120];

    memset(&l, 0, sizeof l);
    CHECK(usb_ev_admit(&l, &r, 0));
    r.n = 2;
    CHECK(!usb_ev_admit(&l, &r, 10));
    CHECK(usb_ev_held_due(&l, EV_GATE_MIN_MS, &last, &held));
    CHECK_EQ(held, 1);
    usb_ev_format_held(b, sizeof b, &last, held);
    CHECK_STR(b, "bus reset #2");
}

TEST(kinds_are_limited_apart_and_a_quiet_kind_prints_again_at_once) {
    struct usb_ev_limit l;
    struct dwc3_evrec a = rec(DWC3_EV_LINK, 0, 2, 0, 1, 0), b = rec(DWC3_EV_BUS_RESET, 0, 0, 0, 1, 0);

    memset(&l, 0, sizeof l);
    CHECK(usb_ev_admit(&l, &a, 0));
    CHECK(usb_ev_admit(&l, &b, 1)); /* another kind: its own gate */
    CHECK(!usb_ev_admit(&l, &a, 2));
    CHECK(!usb_ev_admit(&l, &b, 3));
    a.n = 9;
    CHECK(usb_ev_admit(&l, &a, 100 * EV_GATE_MIN_MS) == false); /* held ones are still owed: the window passing does not skip the summary */
    {
        struct dwc3_evrec last;
        u32 held, kinds = 0;

        while (usb_ev_held_due(&l, 100 * EV_GATE_MIN_MS, &last, &held))
            kinds |= 1u << last.kind;
        CHECK_EQ(kinds, (1u << DWC3_EV_LINK) | (1u << DWC3_EV_BUS_RESET));
    }
    CHECK(usb_ev_admit(&l, &a, 200 * EV_GATE_MIN_MS)); /* nothing held, the window long past */
}

TEST(the_limit_survives_a_wrap_of_the_millisecond_clock) {
    struct ev_gate g;
    u32 t = 0xfffffff0u;

    memset(&g, 0, sizeof g);
    CHECK(ev_gate_admit(&g, t));
    CHECK(!ev_gate_admit(&g, t + 0x10 + 5)); /* wrapped, 21 ms later */
    CHECK_EQ(ev_gate_due(&g, t + 0x10 + 5), 0);
    CHECK_EQ(ev_gate_due(&g, t + EV_GATE_MIN_MS), 1);
}

TEST(a_storm_of_one_kind_is_a_line_every_window_with_the_count) {
    struct usb_ev_limit l;
    struct dwc3_evrec r = rec(DWC3_EV_LINK, 0, 2, 0, 0, 0), last;
    u32 printed = 0, counted = 0, held;

    memset(&l, 0, sizeof l);
    for (u32 t = 0; t < 10000; t += 10) { /* 1000 events in ten seconds */
        r.n++;
        if (usb_ev_admit(&l, &r, t))
            printed++, counted++;
        while (usb_ev_held_due(&l, t, &last, &held))
            printed++, counted += held;
    }
    CHECK(printed <= 6);
    while (usb_ev_held_due(&l, 20000, &last, &held)) /* the window after the storm */
        printed++, counted += held;
    CHECK_EQ(counted, 1000); /* nothing is lost, only held */
}

/* ---- the ring ---- */

static struct dwc3_evlog L;

static void reset_log(void)
{
    memset(&L, 0, sizeof L);
}

TEST(the_ring_hands_records_over_in_order_and_empty_means_none) {
    struct dwc3_evrec r;
    u32 tail = 0, lost;

    reset_log();
    CHECK(!dwc3_evlog_take(&L, &tail, &r, &lost));
    CHECK_EQ(lost, 0);
    for (u32 i = 1; i <= 5; i++)
        dwc3_evlog_push(&L, 1000 + i, DWC3_EV_BUS_RESET, 1, 2, 3, i, 77);
    for (u32 i = 1; i <= 5; i++) {
        CHECK(dwc3_evlog_take(&L, &tail, &r, &lost));
        CHECK_EQ(lost, 0);
        CHECK_EQ(r.n, i);
        CHECK_EQ(r.at, 1000 + i);
        CHECK_EQ(r.kind, DWC3_EV_BUS_RESET);
        CHECK_EQ(r.a, 1);
        CHECK_EQ(r.b, 2);
        CHECK_EQ(r.c, 3);
        CHECK_EQ(r.arg, 77);
    }
    CHECK(!dwc3_evlog_take(&L, &tail, &r, &lost));
}

TEST(a_reader_that_falls_behind_loses_the_oldest_and_is_told_how_many) {
    struct dwc3_evrec r;
    u32 tail = 0, lost, got = 0, total_lost = 0, first = 0;

    reset_log();
    for (u32 i = 1; i <= 3 * DWC3_EVLOG_N; i++)
        dwc3_evlog_push(&L, i, DWC3_EV_LINK, 0, 0, 0, i, 0);
    while (dwc3_evlog_take(&L, &tail, &r, &lost)) {
        if (!got)
            first = r.n;
        total_lost += lost;
        got++;
        CHECK_EQ(r.n, 3 * DWC3_EVLOG_N - (DWC3_EVLOG_N - 1) + got); /* the newest DWC3_EVLOG_N - 1 survive, in order */
    }
    total_lost += lost;
    CHECK_EQ(got, DWC3_EVLOG_N - 1);
    CHECK_EQ(total_lost + got, 3 * DWC3_EVLOG_N);
    CHECK_EQ(first, 3 * DWC3_EVLOG_N - (DWC3_EVLOG_N - 1) + 1);
    CHECK_EQ(tail, 3 * DWC3_EVLOG_N);
}

TEST(a_reader_that_keeps_up_across_the_wrap_loses_nothing) {
    struct dwc3_evrec r;
    u32 tail = 0, lost, n = 0;

    reset_log();
    for (u32 round = 0; round < 10; round++) {
        for (u32 i = 0; i < 20; i++)
            dwc3_evlog_push(&L, 0, DWC3_EV_LINK, 0, 0, 0, ++n, 0);
        for (u32 i = 0; i < 20; i++) {
            CHECK(dwc3_evlog_take(&L, &tail, &r, &lost));
            CHECK_EQ(lost, 0);
            CHECK_EQ(r.n, round * 20 + i + 1);
        }
        CHECK(!dwc3_evlog_take(&L, &tail, &r, &lost));
    }
}

TEST(a_log_that_starts_over_under_the_reader_resynchronises_without_a_lost_report) {
    struct dwc3_evrec r;
    u32 tail = 0, lost;

    reset_log();
    for (u32 i = 1; i <= 8; i++)
        dwc3_evlog_push(&L, 0, DWC3_EV_LINK, 0, 0, 0, i, 0);
    while (dwc3_evlog_take(&L, &tail, &r, &lost))
        ;
    CHECK_EQ(tail, 8);
    reset_log(); /* the region was cleared */
    CHECK(!dwc3_evlog_take(&L, &tail, &r, &lost));
    CHECK_EQ(lost, 0);
    CHECK_EQ(tail, 0);
    dwc3_evlog_push(&L, 0, DWC3_EV_HALT, 0, 0, 0, 1, 0);
    CHECK(dwc3_evlog_take(&L, &tail, &r, &lost));
    CHECK_EQ(r.kind, DWC3_EV_HALT);
}

TEST(pushing_to_no_log_does_nothing) {
    reset_log();
    dwc3_evlog_push(NULL, 1, DWC3_EV_HALT, 0, 0, 0, 0, 0);
    CHECK_EQ(L.head, 0);
}
