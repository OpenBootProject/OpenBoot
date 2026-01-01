// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* usb_watch_core.c: when the main loop prints the debug core's USB counters on the console (a change, at most one line a second, none for the first reading)
 * and how the line reads. Taking the snapshot from the debug core's DBG region and printing it is glue (usb_watch.c): proven on the hardware, not here. */
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "usb_watch_core.h"

static struct usb_snap zero(void)
{
    struct usb_snap s;

    memset(&s, 0, sizeof s);
    return s;
}

static u32 *field(struct usb_snap *s, size_t off)
{
    return (u32 *)((u8 *)s + off);
}

TEST(the_first_reading_is_the_baseline_and_prints_nothing) {
    struct usb_watch w;
    struct usb_snap s = zero();

    memset(&w, 0, sizeof w);
    s.restarts = 3;
    CHECK(!usb_watch_step(&w, &s, 100));
    CHECK(!usb_watch_step(&w, &s, 5000)); /* unchanged since */
}

TEST(each_counter_that_changes_prints) {
    static const size_t offs[] = {offsetof(struct usb_snap, configured), offsetof(struct usb_snap, restarts),    offsetof(struct usb_snap, reenum),
                                  offsetof(struct usb_snap, cmd_fail),   offsetof(struct usb_snap, lost),        offsetof(struct usb_snap, recoveries),
                                  offsetof(struct usb_snap, disconnects), offsetof(struct usb_snap, resets),     offsetof(struct usb_snap, link)};

    for (size_t i = 0; i < sizeof offs / sizeof offs[0]; i++) {
        struct usb_watch w;
        struct usb_snap s = zero();

        memset(&w, 0, sizeof w);
        usb_watch_step(&w, &s, 0);
        *field(&s, offs[i]) = 1;
        CHECK(usb_watch_step(&w, &s, 10000));
        CHECK(!usb_watch_step(&w, &s, 20000)); /* shown once */
    }
}

TEST(events_alone_do_not_print) {
    struct usb_watch w;
    struct usb_snap s = zero();

    memset(&w, 0, sizeof w);
    usb_watch_step(&w, &s, 0);
    s.events = 5000;
    CHECK(!usb_watch_step(&w, &s, 10000));
}

TEST(lines_are_at_least_a_second_apart_and_a_pending_change_waits_for_its_turn) {
    struct usb_watch w;
    struct usb_snap s = zero();

    memset(&w, 0, sizeof w);
    usb_watch_step(&w, &s, 0);
    s.restarts = 1;
    CHECK(usb_watch_step(&w, &s, 5000));
    s.restarts = 2;
    CHECK(!usb_watch_step(&w, &s, 5000 + USB_WATCH_MIN_MS - 1)); /* too soon: kept */
    CHECK(usb_watch_step(&w, &s, 5000 + USB_WATCH_MIN_MS));      /* its turn */
    CHECK(!usb_watch_step(&w, &s, 5000 + 5 * USB_WATCH_MIN_MS));
}

TEST(a_change_that_is_undone_before_its_turn_prints_nothing) {
    struct usb_watch w;
    struct usb_snap s = zero();

    memset(&w, 0, sizeof w);
    usb_watch_step(&w, &s, 0);
    s.restarts = 1;
    usb_watch_step(&w, &s, 5000);
    s.link = 3;
    CHECK(!usb_watch_step(&w, &s, 5100)); /* suspended, too soon */
    s.link = 0;
    s.restarts = 1;
    CHECK(!usb_watch_step(&w, &s, 7000)); /* back to what was shown */
}

TEST(a_clock_that_wraps_keeps_the_spacing) {
    struct usb_watch w;
    struct usb_snap s = zero();

    memset(&w, 0, sizeof w);
    usb_watch_step(&w, &s, 0xfffffe00u);
    s.cmd_fail = 1;
    CHECK(usb_watch_step(&w, &s, 0xfffffe10u));
    s.cmd_fail = 2;
    CHECK(!usb_watch_step(&w, &s, 0xfffffe10u + USB_WATCH_MIN_MS - 1));
    CHECK(usb_watch_step(&w, &s, 0xfffffe10u + USB_WATCH_MIN_MS)); /* past the wrap */
}

TEST(the_line_names_every_counter_and_the_link_state) {
    char b[200];
    struct usb_snap s = zero();

    usb_snap_format(b, sizeof b, &s);
    CHECK_STR(b, "usb: cfg=0 restarts=0 reenum=0 cmd_fail=0 lost=0 recoveries=0 disconnects=0 resets=0 link=0(U0)");
    s.configured = 1;
    s.restarts = 2;
    s.reenum = 3;
    s.cmd_fail = 4;
    s.lost = 5;
    s.recoveries = 6;
    s.disconnects = 7;
    s.resets = 8;
    s.link = 3;
    usb_snap_format(b, sizeof b, &s);
    CHECK_STR(b, "usb: cfg=1 restarts=2 reenum=3 cmd_fail=4 lost=5 recoveries=6 disconnects=7 resets=8 link=3(U3)");
}

TEST(link_states_have_names) {
    CHECK_STR(usb_link_name(0), "U0");
    CHECK_STR(usb_link_name(2), "U2");
    CHECK_STR(usb_link_name(5), "DET");
    CHECK_STR(usb_link_name(7), "POLL");
    CHECK_STR(usb_link_name(8), "RECOV");
    CHECK_STR(usb_link_name(0xe), "RESET");
    CHECK_STR(usb_link_name(0xf), "RESUME");
    CHECK_STR(usb_link_name(0xc), "?");
    CHECK_STR(usb_link_name(0x30), "?");
}
