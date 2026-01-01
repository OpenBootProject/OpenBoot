// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* cpuperf_boot.h cpuperf_probe_ui_due: the timing rule of the SMC_PROBE_UI probe-stage call site (test/m5-pro-thermal-probe).
 * The first walk is due at the delay and never before; the repeat walk is due the repeat delay after the first one ended, and a
 * clock that ran backwards or wrapped is not due (no early second walk). Header only: the walk itself is hardware glue. */
#include "dbg_test.h"
#include "cpuperf_boot.h"

TEST(first_walk_due_at_delay)
{
    CHECK(!cpuperf_probe_ui_due(false, 0, 0, CPUPERF_PROBE_UI_DELAY_MS));
    CHECK(!cpuperf_probe_ui_due(false, CPUPERF_PROBE_UI_DELAY_MS - 1, 0, CPUPERF_PROBE_UI_DELAY_MS));
    CHECK(cpuperf_probe_ui_due(false, CPUPERF_PROBE_UI_DELAY_MS, 0, CPUPERF_PROBE_UI_DELAY_MS));
    CHECK(cpuperf_probe_ui_due(false, 0xffffffffu, 0, CPUPERF_PROBE_UI_DELAY_MS));
}

TEST(repeat_walk_due_after_gap)
{
    u32 t = 50000;

    CHECK(!cpuperf_probe_ui_due(true, t, t, CPUPERF_PROBE_UI_REPEAT_MS));
    CHECK(!cpuperf_probe_ui_due(true, t + CPUPERF_PROBE_UI_REPEAT_MS - 1, t, CPUPERF_PROBE_UI_REPEAT_MS));
    CHECK(cpuperf_probe_ui_due(true, t + CPUPERF_PROBE_UI_REPEAT_MS, t, CPUPERF_PROBE_UI_REPEAT_MS));
}

TEST(repeat_walk_not_due_when_clock_ran_backwards)
{
    CHECK(!cpuperf_probe_ui_due(true, 100, 50000, CPUPERF_PROBE_UI_REPEAT_MS));
    CHECK(!cpuperf_probe_ui_due(true, 0, 0xfffffff0u, CPUPERF_PROBE_UI_REPEAT_MS));
}

TEST(delays_are_the_documented_values)
{
    CHECK_EQ(CPUPERF_PROBE_UI_DELAY_MS, 40000);
    CHECK_EQ(CPUPERF_PROBE_UI_REPEAT_MS, 8000);
}
