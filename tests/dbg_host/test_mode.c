// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "dbg_test.h"
#include "dbg/dbg_mode.h"

TEST(mode_select_on_today) {
    CHECK_EQ(dbg_mode_select(), DBG_MODE_ON);
    CHECK_EQ(dbg_mode, DBG_MODE_ON);
}

TEST(pick_cpu_last_node) { CHECK_EQ(dbg_pick_cpu(18, 0), 17); }

TEST(pick_cpu_refuses_boot) { CHECK_EQ(dbg_pick_cpu(18, 17), -1); }

TEST(pick_cpu_single) { CHECK_EQ(dbg_pick_cpu(1, 0), -1); }

/* the hold verdict decides whether the boot keeps the reserved core (all-cores plan T3) */
TEST(dbg_core_wanted_dark_false) { CHECK(!dbg_core_wanted(HOLD_DARK, false)); }

TEST(dbg_core_wanted_debug_true) { CHECK(dbg_core_wanted(HOLD_DEBUG, false)); }

TEST(dbg_core_wanted_held_true) { CHECK(dbg_core_wanted(HOLD_HELD, false)); }

TEST(dbg_core_wanted_keep_forces) {
    CHECK(dbg_core_wanted(HOLD_DARK, true));
    CHECK(dbg_core_wanted(HOLD_DEBUG, true));
    CHECK(dbg_core_wanted(HOLD_HELD, true));
}
