// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* tags, the guest IO CQ and the vANS reset: lowest free tag first, BUSY when full, completions in any order, phase wrap, a reset with commands in flight. */
#include <string.h>
#include "obans_rig.h"

#define T VANS_GUEST_TAGS /* the depth the mediator shows; the core reads it from the info page */

static void up(void)
{
    rig_init(&R, 4096);
    CHECK_EQ(rig_start(&R), 0);
}

/* one 1-block READ of LBA lba into the page at DATA_BASE + 4096 * slot */
static enum obans_rc rd1(u32 lba, u32 slot, u32 *tag)
{
    u8 c[10], st = 0xFF, sense[18];
    struct obans_sg sg = {DATA_BASE + 4096ull * slot, 4096};
    cdb_rw10(c, 0x28, lba, 1);
    return rig_scsi(&R, c, 10, &sg, 1, rig_va(sg.pa), 4096, true, tag, &st, sense);
}

TEST(obans_tags_full_load)
{
    u32 tag, tags[40], got = 0, bad = 0, order[40];
    u64 done[OBANS_MASK_WORDS];
    u8 st, sense[18];
    up();
    R.hold = true;
    for (u32 i = 0; i < T; i++) {
        CHECK_EQ(rd1(100 + i, i, &tag), OBANS_SUBMITTED);
        CHECK_EQ(tag, i); /* lowest free first */
        tags[i] = tag;
        order[i] = R.f.last_tag; /* the hardware tag it got */
    }
    CHECK_EQ(rd1(500, T, &tag), OBANS_BUSY); /* tag T + 1: Storport requeues */
    CHECK_EQ(R.f.n_submit, T);
    for (u32 i = T; i-- > 0;) /* the hardware completes in reverse order */
        rig_complete(&R, order[i], 0);
    for (u32 round = 0; round < T && got < T; round++) { /* the guest CQ holds T - 1: the last completion is held until the head moves */
        u32 n = rig_poll(&R, done);
        for (u32 t = 0; t < T; t++) {
            if (OBANS_M_TEST(done, t)) {
                CHECK_EQ(obans_complete(&R.a, t, &st, sense, 18), 0);
                CHECK_EQ(st, OBANS_SC_GOOD);
                rig_disk_check(rig_va(DATA_BASE + 4096ull * t), 100 + t, 4096, &bad);
            }
        }
        got += n;
    }
    CHECK_EQ(got, T);
    CHECK_EQ(bad, 0);
    CHECK_EQ(R.a.used[0], 0);
    R.hold = false;
    CHECK_EQ(rd1(500, 0, &tag), OBANS_SUBMITTED); /* the busy request goes through now */
    CHECK_EQ(tag, 0);
}

TEST(obans_cq_phase_wrap)
{
    u32 tag, bad = 0, i;
    u64 done[OBANS_MASK_WORDS];
    u8 st, sense[18];
    up();
    for (i = 0; i < 100; i++) { /* 100 commands through a CQ of T entries */
        CHECK_EQ(rd1(2000 + i, 0, &tag), OBANS_SUBMITTED);
        CHECK_EQ(tag, 0);
        CHECK_EQ(rig_poll(&R, done), 1);
        CHECK_EQ(done[0], 1);
        CHECK_EQ(obans_complete(&R.a, 0, &st, sense, 18), 0);
        CHECK_EQ(st, OBANS_SC_GOOD);
        rig_disk_check(rig_va(DATA_BASE), 2000 + i, 4096, &bad);
    }
    CHECK_EQ(bad, 0);
    CHECK_EQ(R.a.iocq_head, 100 % T);
    CHECK_EQ(R.a.iocq_phase, ((100 / T) & 1) == 0); /* it starts at 1 and flips at each lap */
    CHECK_EQ(R.a.n_spurious, 0);
}

TEST(obans_reset_with_tags_in_flight)
{
    u32 tag, hw[5], i, bad = 0;
    u64 done[OBANS_MASK_WORDS];
    u8 st, sense[18];
    up();
    R.hold = true;
    for (i = 0; i < 5; i++) {
        CHECK_EQ(rd1(300 + i, i, &tag), OBANS_SUBMITTED);
        hw[i] = R.f.last_tag;
    }
    CHECK_EQ(obans_reset(&R.a), 0);
    CHECK_EQ(R.m.st.resets, 1);
    CHECK_EQ(rig_poll(&R, done), 5); /* every tag in flight is reported, once */
    CHECK_EQ(done[0], 0x1F);
    CHECK_EQ(rig_poll(&R, done), 0);
    for (i = 0; i < 5; i++) {
        CHECK_EQ(obans_complete(&R.a, i, &st, sense, 18), 0);
        CHECK_EQ(st, OBANS_SC_BUSY); /* retryable */
        CHECK_EQ(obans_complete(&R.a, i, &st, sense, 18), -1); /* none twice */
    }
    CHECK_EQ(R.a.used[0], 0);
    for (i = 0; i < 5; i++) /* the hardware finishes the old commands late: the mediator consumes them, nothing is shown */
        rig_complete(&R, hw[i], 0);
    CHECK_EQ(rig_poll(&R, done), 0);
    CHECK_EQ(R.a.n_spurious, 0);
    CHECK_EQ(R.m.st.late, 5);
    R.hold = false;
    CHECK_EQ(rd1(900, 0, &tag), OBANS_SUBMITTED); /* the controller works after the reset */
    CHECK_EQ(rig_poll(&R, done), 1);
    CHECK_EQ(obans_complete(&R.a, tag, &st, sense, 18), 0);
    CHECK_EQ(st, OBANS_SC_GOOD);
    rig_disk_check(rig_va(DATA_BASE), 900, 4096, &bad);
    CHECK_EQ(bad, 0);
}

TEST(obans_reset_keeps_a_completed_status)
{
    u32 tag;
    u64 done[OBANS_MASK_WORDS];
    u8 st, sense[18];
    up();
    CHECK_EQ(rd1(7, 0, &tag), OBANS_SUBMITTED);
    CHECK_EQ(rig_poll(&R, done), 1); /* done, not yet completed to Storport */
    CHECK_EQ(obans_reset(&R.a), 0);
    CHECK_EQ(rig_poll(&R, done), 0);  /* not reported again */
    CHECK_EQ(obans_complete(&R.a, tag, &st, sense, 18), 0);
    CHECK_EQ(st, OBANS_SC_GOOD);       /* it finished before the reset: its own status */
}

TEST(obans_isr_ignores_a_completion_nobody_owns)
{
    u64 done[OBANS_MASK_WORDS];
    up();
    R.a.t[3].state = OBANS_T_FREE;
    /* a CQE for tag 3 appears in the IO CQ although no command is in flight on it (a duplicate): consumed, counted, not reported */
    {
        u8 *cq = R.a.mem.iocq.va;
        memset(cq, 0, 16);
        cq[12] = 3;
        cq[14] = 1; /* phase 1, status 0 */
    }
    CHECK_EQ(obans_isr(&R.a, done), 0);
    CHECK_EQ(done[0], 0);
    CHECK_EQ(R.a.n_spurious, 1);
    CHECK_EQ(R.a.iocq_head, 1);
}

TEST(obans_reset_quarantines_the_bounce_buffer)
{
    u32 tag, tag2 = 99, bad = 0, hw;
    u64 done[OBANS_MASK_WORDS];
    u8 c[10], st, sense[18], host[0x2000];
    struct obans_sg sg[2] = {{DATA_BASE, 0x1800}, {DATA_BASE + 0x4000, 0x800}}; /* unaligned middle: bounces */
    up();
    R.hold = true;
    cdb_rw10(c, 0x28, 9, 2);
    CHECK_EQ(rig_scsi(&R, c, 10, sg, 2, host, 0x2000, true, &tag, &st, sense), OBANS_SUBMITTED);
    hw = R.f.last_tag;
    CHECK_EQ(obans_reset(&R.a), 0);
    CHECK_EQ(rig_poll(&R, done), 1);
    CHECK_EQ(obans_complete(&R.a, tag, &st, sense, 18), 0);
    CHECK_EQ(st, OBANS_SC_BUSY);
    /* the old READ may still be writing the bounce buffer: a second bounced READ must wait until the glue says the hardware is quiet */
    cdb_rw10(c, 0x28, 500, 2);
    CHECK_EQ(rig_scsi(&R, c, 10, sg, 2, host, 0x2000, true, &tag2, &st, sense), OBANS_BUSY);
    CHECK_EQ(R.f.n_submit, 1);
    CHECK(obans_bounce_quarantined(&R.a));
    rig_complete(&R, hw, 0); /* the late completion of the old command, consumed by the mediator */
    obans_bounce_release(&R.a);
    R.hold = false;
    CHECK_EQ(rig_scsi(&R, c, 10, sg, 2, host, 0x2000, true, &tag2, &st, sense), OBANS_SUBMITTED);
    CHECK_EQ(rig_poll(&R, done), 1);
    CHECK_EQ(obans_complete(&R.a, tag2, &st, sense, 18), 0);
    rig_disk_check(host, 500, 0x2000, &bad);
    CHECK_EQ(bad, 0);
}

TEST(obans_complete_with_no_sense_buffer_returns_zero)
{
    u32 tag;
    u64 done[OBANS_MASK_WORDS];
    u8 st;
    up();
    CHECK_EQ(rd1(7, 0, &tag), OBANS_SUBMITTED);
    CHECK_EQ(rig_poll(&R, done), 1);
    R.a.t[tag].sf = 0x0080; /* a failed status */
    CHECK_EQ(obans_complete(&R.a, tag, &st, NULL, 18), 0);
    CHECK_EQ(st, OBANS_SC_CHECK);
}
