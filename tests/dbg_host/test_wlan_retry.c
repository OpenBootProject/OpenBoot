// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* wlan_retry.h: the bounded retry of the gP13 read at the launch. */
#include "dbg_test.h"

#include "wlan_retry.h"

TEST(retry_bounds)
{
    CHECK(wlan_retry_again(1, 0));
    CHECK(wlan_retry_again(1, WLAN_RETRY_BOUND_MS - WLAN_RETRY_GAP_MS));
    CHECK(!wlan_retry_again(1, WLAN_RETRY_BOUND_MS - WLAN_RETRY_GAP_MS + 1));
    CHECK(!wlan_retry_again(WLAN_RETRY_MAX, 0));
    CHECK(wlan_retry_again(WLAN_RETRY_MAX - 1, 100));
    CHECK(!wlan_retry_again(5, 0xffffffffu - 10)); /* no wrap */
}
