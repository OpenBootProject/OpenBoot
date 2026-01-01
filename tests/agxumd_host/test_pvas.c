// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_pvas.h: the process VA set (P9HANG round 19).  Two devices of one process (dwm) place at the same fixed VAs; the run-167 cases. */
#include "agx_test.h"
#include "agxumd_pvas.h"

static agx_pvas pv;
static const int dev_a = 1, dev_b = 2;

TEST(a_target_of_device_b_over_device_a_s_live_primary_is_taken)
{
    pv.n = 0;
    CHECK_EQ(agx_pvas_add(&pv, &dev_a, 0x40002300, 0x10000080000ull, 0x10001e90000ull, AGX_PVAS_RES), 0);       /* primary 18 of device A */
    CHECK_EQ(agx_pvas_verdict(&pv, &dev_b, 0x10000080000ull, 0x10000120000ull, 0, NULL), AGX_PVAS_TAKEN);   /* the 384x384 of device B */
    CHECK_EQ(agx_pvas_verdict(&pv, &dev_b, 0x100000a0000ull, 0x10000370000ull, 1, NULL), AGX_PVAS_TAKEN);   /* its pools inside the primary */
    CHECK_EQ(agx_pvas_other_res(&pv, &dev_b, 0x10000080000ull, 0x10000090000ull), 1);
    CHECK_EQ(agx_pvas_other_res(&pv, &dev_a, 0x10000080000ull, 0x10000090000ull), 0);                       /* own entries: the maintainer's tables decide */
    CHECK_EQ(agx_pvas_verdict(&pv, &dev_a, 0x10000080000ull, 0x10000090000ull, 0, NULL), AGX_PVAS_FREE);
}

TEST(another_device_s_pools_are_evicted_when_parked_and_busy_while_placed)
{
    int hit = -2;

    pv.n = 0;
    CHECK_EQ(agx_pvas_add(&pv, &dev_a, 0x10, 0x3000010000ull, 0x3000020000ull, AGX_PVAS_POOL), 0);   /* device A's STREAM at the low-window alias */
    CHECK_EQ(agx_pvas_verdict(&pv, &dev_b, 0x3000010000ull, 0x3000020000ull, 1, &hit), AGX_PVAS_BUSY);
    CHECK_EQ(hit, 0);
    CHECK_EQ(agx_pvas_verdict(&pv, &dev_b, 0x3000010000ull, 0x3000020000ull, 0, NULL), AGX_PVAS_TAKEN);   /* a resource never takes a placed pool */
    agx_pvas_park(&pv, &dev_a, 0x10, 1);
    CHECK_EQ(agx_pvas_verdict(&pv, &dev_b, 0x3000010000ull, 0x3000020000ull, 1, NULL), AGX_PVAS_EVICT);
    CHECK_EQ(agx_pvas_verdict(&pv, &dev_b, 0x3000010000ull, 0x3000020000ull, 0, NULL), AGX_PVAS_EVICT);
    CHECK_EQ(agx_pvas_verdict(&pv, &dev_b, 0x3000020000ull, 0x3000030000ull, 1, &hit), AGX_PVAS_FREE);   /* the next page: no overlap */
    CHECK_EQ(hit, -1);
    agx_pvas_del(&pv, &dev_a, 0x10);
    CHECK_EQ(pv.n, 0u);
}

TEST(a_resource_wins_over_a_parked_pool_in_the_verdict)
{
    int hit = -2;

    pv.n = 0;
    CHECK_EQ(agx_pvas_add(&pv, &dev_a, 0x20, 0x10008d10000ull, 0x10008d80000ull, AGX_PVAS_POOL), 0);
    agx_pvas_park(&pv, &dev_a, 0x20, 1);
    CHECK_EQ(agx_pvas_add(&pv, &dev_a, 0x21, 0x10008d80000ull, 0x10008d90000ull, AGX_PVAS_RES), 0);
    CHECK_EQ(agx_pvas_verdict(&pv, &dev_b, 0x10008d20000ull, 0x10008d90000ull, 1, &hit), AGX_PVAS_TAKEN);
    CHECK_EQ(hit, 1);
}
