// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* usbpt_phykick_due: when a passed port's USB2 PHY is due a replay. PORTSC bits: CCS 0x1, PR 0x10; the rest of a real value (PP 0x200, speed, change bits) rides along. */
#include "dbg_test.h"
#include "usbpt_phykick.h"

#define CCS 0x1u
#define PR 0x10u
#define PP 0x200u
#define EMPTY (PP | 0xa0u) /* 0x2a0, the dead port as read on hardware */
#define HS (PP | CCS | 0x2u | 0x400u) /* a connected, enabled high-speed port */
#define U3_EMPTY 0xe0002a0u
#define U3_UP (U3_EMPTY | CCS)

TEST(usb2_disconnect_kicks)
{
    CHECK(usbpt_phykick_due(HS, EMPTY, U3_EMPTY, U3_EMPTY));
}

TEST(usb2_disconnect_with_change_bits_kicks)
{
    CHECK(usbpt_phykick_due(HS, EMPTY | 0x20000u /* CSC */, U3_EMPTY, U3_EMPTY));
}

TEST(usb2_still_connected_never_kicks)
{
    CHECK(!usbpt_phykick_due(HS, HS, U3_EMPTY, U3_EMPTY));
}

TEST(usb2_connect_never_kicks)
{
    CHECK(!usbpt_phykick_due(EMPTY, HS, U3_EMPTY, U3_EMPTY));
}

TEST(already_empty_does_not_kick_again)
{
    CHECK(!usbpt_phykick_due(EMPTY, EMPTY, U3_EMPTY, U3_EMPTY));
}

TEST(usb2_in_reset_never_kicks)
{
    CHECK(!usbpt_phykick_due(HS, EMPTY | PR, U3_EMPTY, U3_EMPTY));
    CHECK(!usbpt_phykick_due(HS, EMPTY | PR, U3_UP, U3_EMPTY));
}

TEST(usb3_disconnect_with_usb2_empty_kicks)
{
    CHECK(usbpt_phykick_due(EMPTY, EMPTY, U3_UP, U3_EMPTY));
}

TEST(usb3_disconnect_with_usb2_connected_never_kicks)
{
    CHECK(!usbpt_phykick_due(HS, HS, U3_UP, U3_EMPTY));
}

TEST(usb3_still_connected_never_kicks)
{
    CHECK(!usbpt_phykick_due(EMPTY, EMPTY, U3_UP, U3_UP));
}

TEST(both_gone_kicks_once_as_one_decision)
{
    CHECK(usbpt_phykick_due(HS, EMPTY, U3_UP, U3_EMPTY));
}

TEST(recheck_cancels_when_a_device_is_back)
{
    /* the deferred half calls the same function with the request's previous sample and a fresh current one */
    CHECK(usbpt_phykick_due(HS, EMPTY, U3_EMPTY, U3_EMPTY));
    CHECK(!usbpt_phykick_due(HS, HS, U3_EMPTY, U3_EMPTY));
    CHECK(!usbpt_phykick_due(HS, EMPTY | PR, U3_EMPTY, U3_EMPTY));
}

TEST(usb3_disconnect_while_usb3_in_reset_never_kicks)
{
    CHECK(!usbpt_phykick_due(EMPTY, EMPTY, U3_UP, U3_EMPTY | PR));
}

TEST(request_inside_the_gap_is_deferred_to_its_end)
{
    CHECK_EQ(usbpt_phykick_run_at(120, 100, 50), 150);
}

TEST(request_outside_the_gap_runs_after_the_settle)
{
    CHECK_EQ(usbpt_phykick_run_at(200, 100, 50), 200);
    CHECK_EQ(usbpt_phykick_run_at(120, 0, 50), 120);
}
