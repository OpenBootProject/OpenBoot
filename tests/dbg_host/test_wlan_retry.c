// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* wlan_retry.h: the bounded retry of the gP13 read at the launch, and of the module's re-enumeration. */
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

TEST(reenum_bounds)
{
    CHECK(wlan_reenum_again(1, 0));
    CHECK(wlan_reenum_again(WLAN_REENUM_MAX - 1, WLAN_REENUM_BOUND_MS));
    CHECK(!wlan_reenum_again(1, WLAN_REENUM_BOUND_MS + 1));
    CHECK(!wlan_reenum_again(WLAN_REENUM_MAX, 0));
    CHECK(!wlan_reenum_again(1, 0xffffffffu));
}

TEST(id_ready)
{
    CHECK(wlan_id_ready(0x1901106bu, 0x1901106bu) && wlan_id_ready(0x1901106bu, 0) && wlan_id_ready(0x1900106bu, 0));
    CHECK(!wlan_id_ready(0xffffffffu, 0x1901106bu) && !wlan_id_ready(0xffffffffu, 0));
    CHECK(!wlan_id_ready(0xffff0001u, 0) && !wlan_id_ready(0xffff0001u, 0x1902106bu)); /* configuration request retry status */
    CHECK(!wlan_id_ready(0, 0) && !wlan_id_ready(0x1900106bu, 0x1901106bu)); /* the ROM stage's function is not the firmware's */
}
