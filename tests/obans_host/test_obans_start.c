// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* obans_start against the real mediator: the info page checks, the admin bring-up (nothing reaches the hardware), the refusals. */
#include <stdio.h>
#include <string.h>
#include "obans_rig.h"

TEST(obans_start_bad_magic)
{
    rig_init(&R, 4096);
    R.m.info.magic = 0;
    CHECK_EQ(rig_start(&R), -1);
    CHECK_EQ(R.m.st.adm, 0); /* nothing was sent to the controller */
    CHECK_EQ(R.m.csts, 0);
    CHECK_EQ(R.m.cc, 0);
}

TEST(obans_start_rejects_v1)
{
    rig_init(&R, 4096);
    R.m.info.version = 1;
    CHECK_EQ(rig_start(&R), -1);
    CHECK_EQ(R.m.st.adm, 0);
}

TEST(obans_start_rejects_v2_without_the_orphan_mask)
{
    rig_init(&R, 4096);
    R.m.info.version = 2;
    CHECK_EQ(rig_start(&R), -1);
    CHECK_EQ(R.m.st.adm, 0);
}

TEST(obans_start_ok_against_mediator)
{
    char want[64];
    rig_init(&R, 4096);
    CHECK_EQ(rig_start(&R), 0);
    CHECK_EQ(R.a.tags, VANS_GUEST_TAGS); /* the depth comes from the info page */
    CHECK_EQ(R.m.st.adm, 3);             /* Identify NS, Create IO CQ, Create IO SQ */
    CHECK_EQ(R.f.n_submit, 0);           /* the guest admin commands never reach the hardware */
    CHECK(R.m.iocq_on && R.m.iosq_on);
    CHECK(R.m.iocq_ien);        /* the interrupt is asked for ... */
    CHECK(!R.m.intr_masked);    /* ... and unmasked once the queues exist */
    CHECK_EQ(R.m.csts & 1, 1);
    snprintf(want, sizeof want, "nvme-med: guest qcreate sq=1 cq=1 depth=%u", VANS_GUEST_TAGS);
    CHECK_STR(nvme_med_qcreate_line(&R.m), want);
    CHECK_EQ(R.m.st.bad_dma, 0);
}

TEST(obans_start_refuses_tags_outside_2_to_32)
{
    rig_init(&R, 4096);
    R.m.info.tags = 33;
    CHECK_EQ(rig_start(&R), -2);
    rig_init(&R, 4096);
    R.m.info.tags = 1;
    CHECK_EQ(rig_start(&R), -2);
    CHECK_EQ(R.m.st.adm, 0);
}

TEST(obans_start_refuses_lba_bytes)
{
    rig_init(&R, 4096);
    R.m.info.lba_bytes = 1024;
    CHECK_EQ(rig_start(&R), -3);
    CHECK_EQ(R.m.st.adm, 0);
}

TEST(obans_start_rdy_timeout)
{
    rig_init(&R, 4096);
    R.no_rdy = true;
    CHECK_EQ(rig_start(&R), -4);
    CHECK(R.stall_total >= 20u * 1000000u); /* CAP.TO = 0x28: 20 s */
    CHECK(R.stall_total < 21u * 1000000u);
    CHECK_EQ(R.m.st.adm, 0);
}

TEST(obans_start_identify_mismatch_is_an_error)
{
    rig_init(&R, 4096);
    R.m.info.nsze += 1; /* the info page and the Identify NS page disagree */
    CHECK_EQ(rig_start(&R), -5);
}

TEST(obans_start_refuses_a_missing_buffer)
{
    rig_init(&R, 4096);
    R.mem.iocq.va = NULL;
    CHECK_EQ(rig_start(&R), -6);
    rig_init(&R, 4096);
    R.mem.prp[VANS_GUEST_TAGS - 1].pa += 8; /* not page aligned */
    CHECK_EQ(rig_start(&R), -6);
    CHECK_EQ(R.m.st.adm, 0);
}
