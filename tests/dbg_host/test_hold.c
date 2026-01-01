// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* hold_decide.h: the verdict of the debug hold over the windows of design B2 (KIS hold: a bus reset is a host, DEBUG at once). */
#include "dbg_test.h"
#include "hold_decide.h"
#include "hpm_arm_core.h"

#define IN(pk, pp, rs, now) &(struct hold_in){pk, pp, rs, now, false, false, false, 0, 0, 0}

static enum hold_verdict v;

TEST(hold_no_plug_is_dark_at_once) {
    CHECK(hold_decide(IN(1,0, 0, 0), &v));
    CHECK_EQ(v, HOLD_DARK);
}

TEST(hold_connect_window_edges) {
    CHECK(!hold_decide(IN(1,1, 0, 1499), &v));
    CHECK(hold_decide(IN(1,1, 0, 1500), &v));
    CHECK_EQ(v, HOLD_DARK);
    CHECK(!hold_decide(IN(0,0, 0, 100), &v)); /* status unreadable: wait the window */
}

/* host present: the first bus reset decides, no request and no further window are waited for */
TEST(hold_bus_reset_is_debug_at_once) {
    CHECK(hold_decide(IN(1,1, 1, 400), &v));
    CHECK_EQ(v, HOLD_DEBUG);
    CHECK(hold_decide(IN(0,0, 1, 400), &v)); /* plug status unreadable: the reset still proves a host */
    CHECK_EQ(v, HOLD_DEBUG);
    CHECK(hold_decide(IN(1,1, 1, 1499), &v));
    CHECK_EQ(v, HOLD_DEBUG);
}

TEST(hold_no_plug_stays_dark_with_a_reset) {
    CHECK(hold_decide(IN(1,0, 1, 500), &v));
    CHECK_EQ(v, HOLD_DARK);
}

/* hpm_debugusb (hpm0 read only: plug bit AND a debugusb record in 0x4d): a debug host in native mode never resets dwc3, and that alone decides DEBUG */
TEST(hold_hpm_debugusb_is_debug_at_once_in_every_state) {
    for (unsigned pk = 0; pk < 2; pk++)
        for (unsigned pp = 0; pp < 2; pp++)
            for (unsigned rs = 0; rs < 2; rs++)
                for (unsigned now = 0; now < 4000; now += 500) {
                    struct hold_in in = {pk, pp, rs, now, true, false, false, 0, 0, 0};

                    CHECK(hold_decide(&in, &v));
                    CHECK_EQ(v, HOLD_DEBUG);
                }
}

TEST(hold_without_hpm_debugusb_is_exactly_the_old_decision) {
    for (unsigned pk = 0; pk < 2; pk++)
        for (unsigned pp = 0; pp < 2; pp++)
            for (unsigned rs = 0; rs < 2; rs++)
                for (unsigned now = 0; now < 4000; now += 250) {
                    struct hold_in off = {pk, pp, rs, now, false, false, false, 0, 0, 0}, old = {pk, pp, rs, now, false, false, false, 0, 0, 0};
                    enum hold_verdict a, b;

                    CHECK_EQ(hold_decide(&off, &a), hold_decide(&old, &b));
                    if (hold_decide(&old, &b))
                        CHECK_EQ(a, b);
                }
    CHECK(!hold_decide(&(struct hold_in){1, 1, 0, 1499, false, false, false, 0, 0, 0}, &v)); /* no host, no record: waits the window, then DARK; the unattended path */
    CHECK(hold_decide(&(struct hold_in){1, 1, 0, 1500, false, false, false, 0, 0, 0}, &v));
    CHECK_EQ(v, HOLD_DARK);
}

/* the evidence itself: STATUS byte 0 bit 0 (plug) and the 0x4d record. 0x4d layout: byte 0 = seq/sop/n, then w0, w1 little-endian. */
static bool evidence(u8 status0, const u8 *rec, size_t len)
{
    u8 st[5] = {status0, 0x10, 0xb6, 0x1d, 0};

    return hpm_debugusb_record(st, sizeof st, rec, len);
}

TEST(hold_hpm_debugusb_truth_table) {
    const u8 empty[9] = {0};                                                           /* a fresh boot: seq=0 n=0 */
    const u8 dbg[9] = {0x22 /* seq 1 */, 0x12, 0x80, 0xac, 0x05, 0x06, 0x46, 0x82, 0x01}; /* w0=0x05ac8012 w1=0x01824606 */
    const u8 ext[9] = {0x42, 0x12, 0x80, 0xac, 0x05, 0x06, 0x46, 0x82, 0x03};          /* debugusb-exit */
    const u8 ser[9] = {0x22, 0x12, 0x80, 0xac, 0x05, 0x06, 0x03, 0x84, 0x01};          /* serial */

    CHECK(!evidence(0x00, empty, 9)); /* no plug, no record */
    CHECK(!evidence(0x00, dbg, 9));   /* no plug, a record left from before the cable went out (stale): never holds a cable-less boot */
    CHECK(!evidence(0x01, empty, 9)); /* plug, no record: the old window decides */
    CHECK(evidence(0x01, dbg, 9));    /* plug and a record */
    CHECK(evidence(0xdd, dbg, 9));    /* only bit 0 of STATUS is the plug */
    CHECK(!evidence(0xfe, dbg, 9));
    CHECK(!evidence(0x01, ext, 9));   /* debugusb-exit, serial: not a request for the debug link */
    CHECK(!evidence(0x01, ser, 9));
    CHECK(!evidence(0x01, dbg, 8));   /* a short read is not a record */
    CHECK(!hpm_debugusb_record(NULL, 0, dbg, 9));
    CHECK(!hpm_debugusb_record((const u8[]){1}, 0, dbg, 9));
    CHECK(!hpm_debugusb_record((const u8[]){1}, 1, NULL, 9));
    CHECK(hpm_debugusb_record((const u8[]){1}, 1, dbg, 9));
}

TEST(hold_never_decides_held) {
    /* HOLD_HELD (the m1n1-proxy hold) is not produced any more: no input reaches it */
    for (unsigned pk = 0; pk < 2; pk++)
        for (unsigned pp = 0; pp < 2; pp++)
            for (unsigned rs = 0; rs < 2; rs++)
                for (unsigned now = 0; now < 8000; now += 250)
                    if (hold_decide(IN(pk, pp, rs, now), &v))
                        CHECK(v != HOLD_HELD);
}

/* proxy_read.h: the read of a request's tail follows the hold's windows. The fake clock moves one millisecond per poll of an idle transport,
 * the way dbg_hold.c's hold_idle reads the real one in uartproxy's loop; the stop hook is that hook with hold_decide on a first bus reset at
 * reset_ms (reset_seen) or none. */
#include "proxy_read.h"
#include <string.h>

struct fake_host {
    u32 now_ms, reset_ms, polls;
    bool reset_seen;
    size_t have;        /* bytes the host has sent in total, grows by arrive_each every arrive_every ms */
    size_t consumed;
    size_t arrive_each;
    u32 arrive_every;
    bool decided;
    enum hold_verdict verdict;
    u32 stop_calls, last_arrival;
};

static void fh_events(void *c)
{
    struct fake_host *h = c;

    if (h->arrive_every && h->now_ms % h->arrive_every == 0 && h->last_arrival != h->now_ms) {
        h->last_arrival = h->now_ms;
        h->have += h->arrive_each;
    }
}
static ssize_t fh_can_read(void *c)
{
    struct fake_host *h = c;

    return h->have - h->consumed;
}
static ssize_t fh_read(void *c, void *buf, size_t len)
{
    struct fake_host *h = c;

    memset(buf, 0xa5, len);
    h->consumed += len;
    return len;
}
static bool fh_stop(void *c)
{
    struct fake_host *h = c;
    struct hold_in in;

    h->stop_calls++;
    h->polls++;
    h->now_ms++;
    in = (struct hold_in){.plug_known = true, .plug_present = true, .reset_seen = h->reset_seen, .now_ms = h->now_ms};
    h->decided = hold_decide(&in, &h->verdict);
    return h->decided;
}

static size_t fh_run(struct fake_host *h, size_t len)
{
    u8 buf[64];
    struct proxy_read_ops ops = {fh_events, fh_can_read, fh_read, fh_stop, h};

    return proxy_read_bounded(&ops, buf, len);
}

TEST(proxy_read_complete_request_never_asks_to_stop) {
    struct fake_host h = {.now_ms = 500, .reset_seen = true, .reset_ms = 400, .have = 60};

    CHECK_EQ(fh_run(&h, 60), 60);
    CHECK_EQ(h.stop_calls, 0);
}

TEST(proxy_read_stalled_host_after_a_reset_ends_debug_at_the_next_poll) {
    /* the sync bytes arrived, nothing after: the read of the other 60 bytes would block for ever; the host has reset the bus, so it is a host */
    struct fake_host h = {.now_ms = 450, .reset_seen = true, .reset_ms = 400, .have = 0};

    CHECK_EQ(fh_run(&h, 60), 0);
    CHECK(h.decided);
    CHECK_EQ(h.verdict, HOLD_DEBUG);
    CHECK_EQ(h.now_ms, 451);
}

TEST(proxy_read_half_request_then_stall_ends_debug) {
    struct fake_host h = {.now_ms = 450, .reset_seen = true, .reset_ms = 400, .have = 25};

    CHECK_EQ(fh_run(&h, 60), 25);
    CHECK_EQ(h.verdict, HOLD_DEBUG);
}

TEST(proxy_read_stall_before_a_reset_waits_the_connect_window_then_is_dark) {
    /* one byte every 100 ms never completes 60 bytes: no reset was seen, so the connect window ends it dark */
    struct fake_host h = {.now_ms = 450, .reset_seen = false, .arrive_each = 1, .arrive_every = 100};

    CHECK(fh_run(&h, 60) < 60);
    CHECK_EQ(h.verdict, HOLD_DARK);
    CHECK_EQ(h.now_ms, HOLD_CONNECT_MS);
}

TEST(proxy_read_request_that_completes_in_time_is_returned_whole) {
    /* 10 bytes every 100 ms: 60 bytes by 600 ms after the start, well inside the connect window; no reset yet */
    struct fake_host h = {.now_ms = 450, .reset_seen = false, .arrive_each = 10, .arrive_every = 100};

    CHECK_EQ(fh_run(&h, 60), 60);
    CHECK(!h.decided);
    CHECK(h.now_ms < HOLD_CONNECT_MS);
}

TEST(proxy_read_stall_before_any_bus_reset_ends_dark_at_the_connect_window) {
    struct fake_host h = {.now_ms = 10, .reset_seen = false};

    CHECK_EQ(fh_run(&h, 60), 0);
    CHECK_EQ(h.verdict, HOLD_DARK);
    CHECK_EQ(h.now_ms, HOLD_CONNECT_MS);
}

/* hold_debug_core_action: what each verdict does with cpu17. Only DARK leaves it unstarted (a started core cannot return to the park loop). */
TEST(hold_dark_leaves_the_debug_core_unstarted) {
    CHECK_EQ(hold_debug_core_action(HOLD_DARK), DBG_CORE_NOT_STARTED);
}

/* a NATIVE_KIS image: the native service (dart-rsm, the RSM header) is reached only through a running debug core, and a dark boot never starts one */
TEST(dark_starts_no_debug_core_with_native_kis) {
#ifndef NATIVE_KIS
    CHECK(0); /* the group is built with -DNATIVE_KIS=1 (tests/dbg_host/Makefile) */
#endif
    CHECK_EQ(hold_debug_core_action(HOLD_DARK), DBG_CORE_NOT_STARTED);
}

TEST(hold_debug_starts_the_debug_core) {
    CHECK_EQ(hold_debug_core_action(HOLD_DEBUG), DBG_CORE_START);
}

TEST(hold_every_decided_input_maps_to_one_action) {
    /* the end-to-end table: no plug, no reset in 1.5 s, a reset (host present: debug core, KIS, autoboot off) */
    enum hold_verdict got;
    struct hold_in cases[] = {{1, 0, 0, 0, 0, 0, 0, 0, 0, 0}, {1, 1, 0, 1500, 0, 0, 0, 0, 0, 0}, {1, 1, 1, 400, 0, 0, 0, 0, 0, 0}, {1, 1, 1, 1499, 0, 0, 0, 0, 0, 0}};
    enum hold_verdict want_v[] = {HOLD_DARK, HOLD_DARK, HOLD_DEBUG, HOLD_DEBUG};
    enum dbg_core_action want[] = {DBG_CORE_NOT_STARTED, DBG_CORE_NOT_STARTED, DBG_CORE_START, DBG_CORE_START};

    for (unsigned i = 0; i < 4; i++) {
        CHECK(hold_decide(&cases[i], &got));
        CHECK_EQ(got, want_v[i]);
        CHECK_EQ(hold_debug_core_action(got), want[i]);
    }
}

/* OBLink plain-USB hold: a bus reset needs the host's handshake (DTR) within HOLD_HANDSHAKE_MS, else DARK; no VDM involved */
TEST(hold_plain_reset_waits_for_handshake) {
    struct hold_in in = {.reset_seen = true, .hs_required = true, .reset_ms = 300, .now_ms = 300};

    CHECK(!hold_decide(&in, &v));
    in.now_ms = 300 + HOLD_HANDSHAKE_MS - 1;
    CHECK(!hold_decide(&in, &v));
    in.now_ms = 300 + HOLD_HANDSHAKE_MS;
    CHECK(hold_decide(&in, &v));
    CHECK_EQ(v, HOLD_DARK);
}

TEST(hold_plain_handshake_is_debug_at_once) {
    struct hold_in in = {.reset_seen = true, .hs_required = true, .hs_seen = true, .reset_ms = 300, .now_ms = 350};

    CHECK(hold_decide(&in, &v));
    CHECK_EQ(v, HOLD_DEBUG);
}

TEST(hold_plain_no_reset_is_still_the_connect_window) {
    struct hold_in in = {.hs_required = true, .hs_seen = true, .now_ms = 1499};

    CHECK(!hold_decide(&in, &v)); /* a handshake without a bus reset proves nothing */
    in.now_ms = 1500;
    CHECK(hold_decide(&in, &v));
    CHECK_EQ(v, HOLD_DARK);
}

TEST(hold_plain_never_needs_the_vdm_and_the_vdm_path_is_unchanged) {
    struct hold_in in = {.reset_seen = true, .hs_required = true, .hs_seen = true, .now_ms = 10, .hpm_debugusb = false};

    CHECK(hold_decide(&in, &v));
    CHECK_EQ(v, HOLD_DEBUG);
    in = (struct hold_in){.hpm_debugusb = true, .hs_required = true, .now_ms = 0}; /* the old VDM path still decides at once when it is read */
    CHECK(hold_decide(&in, &v));
    CHECK_EQ(v, HOLD_DEBUG);
}

TEST(hold_window_is_configurable) {
    struct hold_in in = {.now_ms = 1600, .connect_ms = 5000};
    enum hold_verdict v = HOLD_DEBUG;

    CHECK(!hold_decide(&in, &v)); /* the default window would be over at 1500 ms */
    in.now_ms = 5000;
    CHECK(hold_decide(&in, &v));
    CHECK_EQ(v, HOLD_DARK);
    struct hold_in d = {.now_ms = 1500};
    CHECK(hold_decide(&d, &v)); /* connect_ms 0 = HOLD_CONNECT_MS */
    CHECK_EQ(v, HOLD_DARK);
}

TEST(hold_handshake_window_is_configurable) {
    struct hold_in in = {.reset_seen = true, .hs_required = true, .reset_ms = 100, .now_ms = 5000, .handshake_ms = 6000};
    enum hold_verdict v = HOLD_DEBUG;

    CHECK(!hold_decide(&in, &v));
    in.now_ms = 6100;
    CHECK(hold_decide(&in, &v));
    CHECK_EQ(v, HOLD_DARK);
}
