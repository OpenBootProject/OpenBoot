// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* the write build only (core and mediator both built with the gate marker): a WRITE inside the window reaches the hardware, outside it is refused
 * before a doorbell; SYNCHRONIZE CACHE becomes a FLUSH. The default build has none of this (obans_write_protected, check obans nowrite). */
#include <string.h>
#include "obans_rig.h"

static void up(void)
{
    rig_init(&R, 4096);
    nvme_med_set_window(&R.m, true, 1000, 2000); /* the window the boot check accepted */
    CHECK_EQ(rig_start(&R), 0);
    CHECK_EQ(R.m.info.flags, VANS_INFO_WRITE_ENABLED);
    CHECK_EQ(R.a.inf.win_last, 2000); /* the core read the window from the info page */
}

TEST(obans_write_in_window_reaches_the_hardware)
{
    u32 tag = 99;
    u64 done[OBANS_MASK_WORDS];
    u8 c[10], st = 0xFF, sense[18];
    u8 *buf = rig_va(DATA_BASE);
    struct obans_sg sg = {DATA_BASE, 4096};
    up();
    cdb_rw10(c, 0x2A, 1000, 1);
    CHECK_EQ(rig_scsi(&R, c, 10, &sg, 1, buf, 4096, false, &tag, &st, sense), OBANS_SUBMITTED);
    CHECK_EQ(R.f.n_submit, 1);
    CHECK_EQ(R.f.last_sqe.cdw0 & 0xFF, 0x01);
    CHECK(R.f.last_dev);
    CHECK_EQ(R.f.last_sqe.cdw10, 1000);
    CHECK_EQ(rig_poll(&R, done), 1);
    CHECK_EQ(obans_complete(&R.a, tag, &st, sense, 18), 0);
    CHECK_EQ(st, OBANS_SC_GOOD);
    CHECK_EQ(R.m.st.wr, 1);
}

TEST(obans_write_outside_window_is_refused_before_the_doorbell)
{
    u32 tag = 99;
    u8 c[10], st = 0xFF, sense[18];
    struct obans_sg sg = {DATA_BASE, 4096};
    up();
    cdb_rw10(c, 0x2A, 999, 1);
    CHECK_EQ(rig_scsi(&R, c, 10, &sg, 1, rig_va(DATA_BASE), 4096, false, &tag, &st, sense), OBANS_DONE);
    CHECK_EQ(st, OBANS_SC_CHECK);
    CHECK(sense[2] == 7 && sense[12] == 0x27 && sense[13] == 0);
    CHECK_EQ(R.a.n_oow, 1);
    CHECK_EQ(R.f.n_submit, 0);
    CHECK_EQ(R.a.used[0], 0);
}

TEST(obans_synchronize_cache_is_a_flush_when_writes_are_enabled)
{
    u32 tag = 99;
    u64 done[OBANS_MASK_WORDS];
    u8 c[10], st = 0xFF, sense[18];
    up();
    memset(c, 0, 10);
    c[0] = 0x35;
    CHECK_EQ(rig_scsi(&R, c, 10, NULL, 0, NULL, 0, false, &tag, &st, sense), OBANS_SUBMITTED);
    CHECK_EQ(R.f.last_sqe.cdw0 & 0xFF, 0x00);
    CHECK_EQ(rig_poll(&R, done), 1);
    CHECK_EQ(obans_complete(&R.a, tag, &st, sense, 18), 0);
    CHECK_EQ(st, OBANS_SC_GOOD);
}

static enum obans_rc write_at(u64 lba, u32 blocks, u8 *st, u8 sense[18])
{
    u32 tag;
    u8 c[16];
    struct obans_sg sg = {DATA_BASE, blocks * 4096};
    cdb_rw16(c, 0x8A, lba, blocks);
    return rig_scsi(&R, c, 16, &sg, 1, rig_va(DATA_BASE), blocks * 4096, false, &tag, st, sense);
}

TEST(obans_gpt_forward_only_with_flag)
{
    u8 st = 0xFF, sense[18];
    rig_init(&R, 4096);
    nvme_med_set_window(&R.m, true, 1000, 2000);
    R.m.info.gpt_bak_first = 5000, R.m.info.gpt_bak_last = 5004;
    CHECK_EQ(rig_start(&R), 0);
    CHECK_EQ(write_at(1, 1, &st, sense), OBANS_DONE); /* flag clear: refused before the doorbell */
    CHECK(st == OBANS_SC_CHECK && sense[2] == 7 && sense[12] == 0x27 && sense[13] == 0);
    CHECK_EQ(R.f.n_submit, 0);
    CHECK_EQ(R.a.used[0], 0);

    rig_init(&R, 4096);
    nvme_med_set_window(&R.m, true, 1000, 2000);
    R.m.info.flags |= VANS_INFO_GPT_FORWARD;
    R.m.info.gpt_bak_first = 5000, R.m.info.gpt_bak_last = 5004;
    CHECK_EQ(rig_start(&R), 0);
    CHECK_EQ(write_at(1, 1, &st, sense), OBANS_SUBMITTED);
    CHECK_EQ(write_at(5000, 4, &st, sense), OBANS_SUBMITTED);
    CHECK_EQ(write_at(6, 1, &st, sense), OBANS_DONE);   /* past the primary array */
    CHECK_EQ(write_at(5, 2, &st, sense), OBANS_DONE);   /* straddles the end of the primary array */
    CHECK_EQ(write_at(4999, 2, &st, sense), OBANS_DONE); /* straddles the start of the backup array */
    CHECK(st == OBANS_SC_CHECK && sense[2] == 7 && sense[12] == 0x27);
}

TEST(obans_write_refused_by_el2_is_data_protect)
{
    u32 tag = 99;
    u64 done[OBANS_MASK_WORDS];
    u8 c[10], st = 0xFF, sense[18];
    struct obans_sg sg = {DATA_BASE, 4096};
    up();
    R.hold = true;
    cdb_rw10(c, 0x2A, 1000, 1);
    CHECK_EQ(rig_scsi(&R, c, 10, &sg, 1, rig_va(DATA_BASE), 4096, false, &tag, &st, sense), OBANS_SUBMITTED);
    rig_complete(&R, R.f.last_tag, 0x80);
    CHECK_EQ(rig_poll(&R, done), 1);
    CHECK_EQ(obans_complete(&R.a, tag, &st, sense, 18), 18);
    CHECK(st == OBANS_SC_CHECK && sense[2] == 7 && sense[12] == 0x27 && sense[13] == 0);
    cdb_rw10(c, 0x28, 1000, 1);
    CHECK_EQ(rig_scsi(&R, c, 10, &sg, 1, rig_va(DATA_BASE), 4096, true, &tag, &st, sense), OBANS_SUBMITTED);
    rig_complete(&R, R.f.last_tag, 0x80);
    CHECK_EQ(rig_poll(&R, done), 1);
    CHECK_EQ(obans_complete(&R.a, tag, &st, sense, 18), 18);
    CHECK(sense[2] == 5 && sense[12] == 0x21 && sense[13] == 0); /* a READ keeps LBA out of range */
}

TEST(obans_mode_sense_wce_in_write_build)
{
    u8 c[10] = {0x5A, 0, 0x08, 0, 0, 0, 0, 0, 64, 0}, b[64], st, sense[18];
    u32 tag;
    up();
    CHECK_EQ(rig_scsi(&R, c, 10, NULL, 0, b, 64, true, &tag, &st, sense), OBANS_DONE);
    CHECK_EQ(st, OBANS_SC_GOOD);
    CHECK_EQ(b[3] & 0x80, 0);        /* WP clear */
    CHECK_EQ(b[8 + 2] & 0x04, 0x04); /* caching page byte 2: WCE */
}

TEST(obans_rehearsal_window_forwards_all)
{
    u8 st = 0xFF, sense[18];
    rig_init(&R, 4096);
    R.m.info.flags = VANS_INFO_WRITE_ENABLED | VANS_INFO_REHEARSAL;
    R.m.info.win_first = 0, R.m.info.win_last = R.nsze - 1;
    CHECK_EQ(rig_start(&R), 0);
    CHECK_EQ(write_at(0, 1, &st, sense), OBANS_SUBMITTED);
}

/* a write-capable driver on a hypervisor whose window check refused: the info page has no write flag, the disk is read-only to Windows (write protect in MODE SENSE,
 * DATA PROTECT from the driver before a doorbell, SYNCHRONIZE CACHE GOOD without a command), nothing is sent one write at a time */
TEST(obans_write_driver_on_a_writes_off_hypervisor_is_read_only)
{
    u32 tag = 99;
    u8 c[10], st = 0xFF, sense[18], b[32] = {0};
    struct obans_sg sg = {DATA_BASE, 4096};
    rig_init(&R, 4096);
    nvme_med_set_window(&R.m, true, 1000, 2000);
    nvme_med_set_window(&R.m, false, 0, 0);
    CHECK_EQ(rig_start(&R), 0);
    CHECK_EQ(R.m.info.flags, 0);
    cdb_rw10(c, 0x2A, 1500, 1);
    CHECK_EQ(rig_scsi(&R, c, 10, &sg, 1, rig_va(DATA_BASE), 4096, false, &tag, &st, sense), OBANS_DONE);
    CHECK_EQ(st, OBANS_SC_CHECK);
    CHECK(sense[2] == 7 && sense[12] == 0x27);
    memset(c, 0, sizeof(c));
    c[0] = 0x5A, c[2] = 0x3F, c[8] = 32; /* MODE SENSE(10), all pages */
    CHECK_EQ(rig_scsi(&R, c, 10, NULL, 0, b, 32, true, &tag, &st, sense), OBANS_DONE);
    CHECK(b[3] & 0x80); /* WP */
    memset(c, 0, sizeof(c));
    c[0] = 0x35; /* SYNCHRONIZE CACHE(10) */
    CHECK_EQ(rig_scsi(&R, c, 10, NULL, 0, NULL, 0, false, &tag, &st, sense), OBANS_DONE);
    CHECK_EQ(st, OBANS_SC_GOOD);
    CHECK_EQ(R.f.n_submit, 0);
}

/* the mediator's clock: 1 ms a read; the held command of hardware tag late_tag is answered at the first read after the reset orphaned it */
static u32 late_tag, late_reads, late_rdy;
static u64 late_clock(void *ctx)
{
    (void)ctx;
    if (late_tag && R.m.orphan) {
        late_rdy = R.m.csts & 1; /* RDY as the guest would read it at that moment */
        rig_complete(&R, late_tag, 0);
        late_tag = 0;
    }
    return 1000ull * ++late_reads;
}

/* a reset with a WRITE out: the mediator takes its real completion before RDY falls, the driver completes the request once as BUSY (retried), the tag is free again,
 * and the retry of the same write is accepted and succeeds */
TEST(obans_reset_with_a_write_out_waits_for_it_and_the_retry_succeeds)
{
    u32 tag, tag2;
    u64 done[OBANS_MASK_WORDS];
    u8 c[10], st = 0xFF, sense[18];
    u8 *buf = rig_va(DATA_BASE);
    struct obans_sg sg = {DATA_BASE, 4096};
    up();
    R.hold = true;
    cdb_rw10(c, 0x2A, 1000, 1);
    CHECK_EQ(rig_scsi(&R, c, 10, &sg, 1, buf, 4096, false, &tag, &st, sense), OBANS_SUBMITTED);
    late_tag = R.f.last_tag, late_reads = 0;
    R.m.g.now_us = late_clock; /* the hardware answers while the guest is resetting */
    CHECK_EQ(obans_reset(&R.a), 0);
    CHECK_EQ(late_rdy, 1); /* the completion was taken while the reset was still unacknowledged */
    CHECK_EQ(R.m.orphan, 0);
    CHECK_EQ(R.m.st.late, 1);
    CHECK_EQ(R.m.st.wr, 0);
    CHECK_EQ(rig_poll(&R, done), 1);
    CHECK_EQ(obans_complete(&R.a, tag, &st, sense, 18), 0);
    CHECK_EQ(st, OBANS_SC_BUSY);
    CHECK_EQ(obans_complete(&R.a, tag, &st, sense, 18), -1);
    CHECK_EQ(R.a.used[0], 0);
    R.hold = false;
    CHECK_EQ(rig_scsi(&R, c, 10, &sg, 1, buf, 4096, false, &tag2, &st, sense), OBANS_SUBMITTED);
    CHECK_EQ(R.f.last_sqe.cdw10, 1000);
    CHECK_EQ(rig_poll(&R, done), 1);
    CHECK_EQ(obans_complete(&R.a, tag2, &st, sense, 18), 0);
    CHECK_EQ(st, OBANS_SC_GOOD);
    CHECK_EQ(R.m.st.wr, 1);
}

/* the hardware never answers the orphaned WRITE: the disk is failed for the boot, the reset fails, the request is still completed once, and no further write is sent */
TEST(obans_reset_with_an_unanswered_write_fails_closed)
{
    u32 tag;
    u64 done[OBANS_MASK_WORDS];
    u8 c[10], st = 0xFF, sense[18];
    u8 *buf = rig_va(DATA_BASE);
    struct obans_sg sg = {DATA_BASE, 4096};
    up();
    R.hold = true;
    cdb_rw10(c, 0x2A, 1000, 1);
    CHECK_EQ(rig_scsi(&R, c, 10, &sg, 1, buf, 4096, false, &tag, &st, sense), OBANS_SUBMITTED);
    CHECK(obans_reset(&R.a) != 0);
    CHECK(nvme_med_is_dead(&R.m));
    CHECK_EQ(rig_poll(&R, done), 1);
    CHECK_EQ(obans_complete(&R.a, tag, &st, sense, 18), 0);
    CHECK_EQ(st, OBANS_SC_BUSY);
    CHECK_EQ(obans_complete(&R.a, tag, &st, sense, 18), -1);
    CHECK(rig_scsi(&R, c, 10, &sg, 1, buf, 4096, false, &tag, &st, sense) != OBANS_SUBMITTED);
    CHECK_EQ(R.f.n_submit, 1);
}
