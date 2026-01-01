/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* memdvfs.h: the pure floor policy. Up at once, down one step per quiet second, the floor words of each level. */
#include "dbg_test.h"
#include "memdvfs.h"

TEST(memdvfs_floor_words)
{
    CHECK_EQ(memdvfs_floor_of(0), 0x24);
    CHECK_EQ(memdvfs_floor_of(1), 0x25);
    CHECK_EQ(memdvfs_floor_of(2), 0x26);
    CHECK_EQ(memdvfs_floor_of(9), 0x26);
}

TEST(memdvfs_up_at_once)
{
    u64 hold = 0;

    CHECK_EQ(memdvfs_step(0, 1, 1000, &hold), 1);
    CHECK_EQ(hold, 1000 + MEMDVFS_HOLD_MS);
    CHECK_EQ(memdvfs_step(0, 17, 1000, &hold), 2);
    CHECK_EQ(memdvfs_step(1, 2, 1100, &hold), 2);
}

TEST(memdvfs_down_one_step_per_quiet_second)
{
    u64 hold = 0;
    u32 level = memdvfs_step(2, 5, 0, &hold); /* busy: the quiet second starts at 0 */

    CHECK_EQ(level, 2);
    level = memdvfs_step(level, 0, 500, &hold);
    CHECK_EQ(level, 2); /* not yet */
    level = memdvfs_step(level, 0, 1000, &hold);
    CHECK_EQ(level, 1); /* one step, never two */
    level = memdvfs_step(level, 0, 1500, &hold);
    CHECK_EQ(level, 1);
    level = memdvfs_step(level, 0, 2000, &hold);
    CHECK_EQ(level, 0);
    level = memdvfs_step(level, 0, 9000, &hold);
    CHECK_EQ(level, 0);
}

TEST(memdvfs_load_at_the_wanted_level_restarts_the_quiet_second)
{
    u64 hold = 0;
    u32 level = memdvfs_step(2, 2, 0, &hold);

    level = memdvfs_step(level, 2, 900, &hold); /* still busy at 0.9 s */
    level = memdvfs_step(level, 0, 1000, &hold);
    CHECK_EQ(level, 2); /* the second counts from 0.9 s */
    level = memdvfs_step(level, 0, 1900, &hold);
    CHECK_EQ(level, 1);
    /* one running vCPU holds the middle level */
    level = memdvfs_step(level, 1, 5000, &hold);
    CHECK_EQ(level, 1);
    level = memdvfs_step(level, 1, 9000, &hold);
    CHECK_EQ(level, 1);
}

TEST(memdvfs_level_of_one_busy_p_vcpu_is_busy_one_busy_m_vcpu_is_mid)
{
    CHECK_EQ(memdvfs_level_of(0, 0), 0);
    CHECK_EQ(memdvfs_level_of(1, 0), 1);  /* one M vCPU alone: the middle floor, as before */
    CHECK_EQ(memdvfs_level_of(1, 1), 2);  /* one P vCPU alone: the busy floor (cpuperf-r2) */
    CHECK_EQ(memdvfs_level_of(2, 0), 2);
    CHECK_EQ(memdvfs_level_of(2, 1), 2);
    CHECK_EQ(memdvfs_level_of(17, 5), 2);
    CHECK_EQ(memdvfs_level_of(0, 1), 2);  /* a P count with no running count cannot happen; it still reads busy, never idle */
    CHECK_EQ(memdvfs_floor_of(memdvfs_level_of(1, 1)), 0x26);
    CHECK_EQ(memdvfs_floor_of(memdvfs_level_of(1, 0)), 0x25);
}

TEST(memdvfs_one_busy_p_vcpu_reaches_the_busy_floor_at_once_and_leaves_it_one_step_per_quiet_second)
{
    u64 hold = 0;
    u32 level = memdvfs_step(0, memdvfs_level_of(1, 1), 100, &hold);

    CHECK_EQ(level, 2);
    CHECK_EQ(memdvfs_floor_of(level), 0x26);
    level = memdvfs_step(level, memdvfs_level_of(1, 1), 900, &hold); /* still busy: the quiet second starts over */
    CHECK_EQ(level, 2);
    level = memdvfs_step(level, memdvfs_level_of(0, 0), 1500, &hold);
    CHECK_EQ(level, 2); /* 0.6 s of quiet only */
    level = memdvfs_step(level, memdvfs_level_of(0, 0), 1900, &hold);
    CHECK_EQ(level, 1);
    level = memdvfs_step(level, memdvfs_level_of(0, 0), 2900, &hold);
    CHECK_EQ(level, 0);
}

TEST(memdvfs_one_busy_m_vcpu_alone_still_holds_the_middle_floor_and_a_p_vcpu_lifts_it)
{
    u64 hold = 0;
    u32 level = memdvfs_step(0, memdvfs_level_of(1, 0), 100, &hold);

    CHECK_EQ(level, 1);
    level = memdvfs_step(level, memdvfs_level_of(1, 0), 5000, &hold);
    CHECK_EQ(level, 1);
    level = memdvfs_step(level, memdvfs_level_of(2, 1), 5100, &hold); /* a P core wakes: up at once */
    CHECK_EQ(level, 2);
}

TEST(memdvfs_gpu_irqs_make_a_period_busy)
{
    CHECK_EQ(memdvfs_gpu_running(0, MEMDVFS_GPU_IRQS), 2);
    CHECK_EQ(memdvfs_gpu_running(1, 50), 2);
    CHECK_EQ(memdvfs_gpu_running(0, MEMDVFS_GPU_IRQS - 1), 0); /* below the count: the vCPU count alone */
    CHECK_EQ(memdvfs_gpu_running(5, 0), 5);
}
