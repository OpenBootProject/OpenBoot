// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* core/agx_gbh.h (R29(b)): the policy of the GPU-busy hint to the OpenBoot monitor's memory floor. One BUSY when the first job starts, a refresh at most every AGX_GBH_REFRESH_MS while the
 * thread goes on (well under the monitor's 2 s staleness), one IDLE when the queue runs empty, never an IDLE without a BUSY, and the probe answer rule. */
#include "agx_test.h"
#include "agx_gbh.h"

TEST(gbh_first_job_sends_busy_the_rest_within_the_refresh_send_nothing)
{
    struct agx_gbh g = {0};

    CHECK_EQ(agx_gbh_job_start(&g, 1000), AGX_GBH_SEND_BUSY);
    for (uint64_t t = 1001; t < 1000 + AGX_GBH_REFRESH_MS; t += 7) /* thousands of jobs a second: no more hypercalls */
        CHECK_EQ(agx_gbh_job_start(&g, t), AGX_GBH_NONE);
    CHECK_EQ(g.n_busy, 1);
}

TEST(gbh_refresh_is_sent_every_interval_while_jobs_go_on)
{
    struct agx_gbh g = {0};

    CHECK_EQ(agx_gbh_job_start(&g, 0), AGX_GBH_SEND_BUSY);
    CHECK_EQ(agx_gbh_job_start(&g, AGX_GBH_REFRESH_MS - 1), AGX_GBH_NONE);
    CHECK_EQ(agx_gbh_job_start(&g, AGX_GBH_REFRESH_MS), AGX_GBH_SEND_BUSY);
    CHECK_EQ(agx_gbh_job_start(&g, AGX_GBH_REFRESH_MS + 1), AGX_GBH_NONE);
    CHECK_EQ(g.n_busy, 2);
    CHECK(AGX_GBH_REFRESH_MS < 2000); /* the monitor drops a BUSY that is 2000 ms old (memdvfs.h MEMDVFS_GPU_STALE_MS) */
}

TEST(gbh_idle_follows_a_busy_once_and_never_alone)
{
    struct agx_gbh g = {0};

    CHECK_EQ(agx_gbh_queue_empty(&g), AGX_GBH_NONE); /* no job ran: nothing to release */
    CHECK_EQ(agx_gbh_job_start(&g, 10), AGX_GBH_SEND_BUSY);
    CHECK_EQ(agx_gbh_queue_empty(&g), AGX_GBH_SEND_IDLE);
    CHECK_EQ(agx_gbh_queue_empty(&g), AGX_GBH_NONE);
    CHECK_EQ(g.n_idle, 1);
    CHECK_EQ(agx_gbh_job_start(&g, 11), AGX_GBH_SEND_BUSY); /* the next burst: BUSY at once, not rate limited behind the IDLE */
}

TEST(gbh_ops_are_the_monitors_ops)
{
    CHECK_EQ(AGX_GBH_SEND_BUSY, 1); /* openboot/src/memdvfs.h MEMDVFS_GPU_OP_BUSY */
    CHECK_EQ(AGX_GBH_SEND_IDLE, 2); /* MEMDVFS_GPU_OP_IDLE */
    CHECK_EQ(AGX_EL2_GPU_BUSY_OP_PROBE, 0);
    CHECK_EQ(AGX_EL2_GPU_BUSY_FID, 0xC6000008u); /* el2_guest_cfg.h EL2_HVC_FID_GPU_BUSY, ABI-NUMBERS.md */
}

TEST(gbh_probe_answer)
{
    CHECK(agx_gbh_probe_ok(1));
    CHECK(!agx_gbh_probe_ok(0));
    CHECK(!agx_gbh_probe_ok((uint64_t)-1)); /* NOT_SUPPORTED */
    CHECK(!agx_gbh_probe_ok(0x100));
    CHECK(!agx_gbh_probe_ok((uint64_t)-2));
}
