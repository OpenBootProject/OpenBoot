// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "dbg_test.h"
#include "fixtures.h"

TEST(test_fixture_counts)
{
    CHECK_EQ(FX_KEYLOG_N, 39);
    CHECK_EQ(FX_TOUCH_N, 61);
    CHECK_EQ(FX_IF0_N, 14);
}

TEST(test_fixture_keylog_first)
{
    static const uint8_t first[10] = {0x01, 0, 0, 0x04, 0, 0, 0, 0, 0, 0};
    CHECK_EQ(fx_keylog[0].iface, 2);
    CHECK_EQ(fx_keylog[0].len, 10);
    CHECK_MEM(fx_keylog[0].data, first, 10);
}

TEST(test_fixture_touch_shape)
{
    static const uint8_t head[6] = {0x75, 0x13, 0x20, 0x04, 0xe2, 0x32};
    for (int i = 0; i < FX_TOUCH_N; i++) {
        const uint8_t *d = fx_touch[i].data;
        CHECK_EQ(fx_touch[i].iface, 1);
        CHECK_EQ(d[0], 0x75);
        CHECK_EQ(fx_touch[i].len, 38 + 30 * d[22]);
    }
    CHECK_EQ(fx_touch[0].len, 68);
    CHECK_MEM(fx_touch[0].data, head, 6);
}

TEST(test_fixture_if0_init)
{
    CHECK_EQ(fx_if0[0].data[8], 0xf0);
    CHECK(memcmp(fx_if0[1].data + 12, "multi-touch", 11) == 0);
}
