// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* the SCSI surface of the core (design 6.2) against the real mediator: READ end to end, the VPD pages, capacity, write protection, refusals. */
#include <string.h>
#include "obans_rig.h"

/* a started rig with 4 KiB LBAs */
static void up(void)
{
    rig_init(&R, 4096);
    CHECK_EQ(rig_start(&R), 0);
}

/* one command the driver answers itself; returns the SCSI status and leaves the data in buf, the count in *n */
static u8 ask(const u8 *cdb, u32 len, u8 *buf, u32 *n, u8 sense[18])
{
    u8 st = 0xFF;
    u32 tag = 99;
    struct obans_req q;
    memset(&q, 0, sizeof(q));
    memset(sense, 0, 18);
    q.cdb = cdb, q.cdb_len = len, q.bytes = 512, q.data_in = true, q.sense = sense, q.sense_cap = 18, q.buf_va = buf;
    CHECK_EQ(obans_scsi(&R.a, &q, &tag, &st), OBANS_DONE);
    *n = q.bytes;
    return st;
}

static void inquiry_cdb(u8 *c, u8 evpd, u8 page)
{
    memset(c, 0, 6);
    c[0] = 0x12, c[1] = evpd, c[2] = page, c[4] = 255;
}

TEST(obans_read10_end_to_end)
{
    u32 tag = 99, bad = 0;
    u64 done[OBANS_MASK_WORDS];
    u8 c[10], st = 0xFF, sense[18];
    u8 *buf = rig_va(DATA_BASE);
    struct obans_sg sg = {DATA_BASE, 16384};
    up();
    cdb_rw10(c, 0x28, 7, 4); /* LBA 7, 4 blocks of 4 KiB = 16 KiB */
    CHECK_EQ(rig_scsi(&R, c, 10, &sg, 1, buf, 16384, true, &tag, &st, sense), OBANS_SUBMITTED);
    CHECK_EQ(tag, 0);
    CHECK_EQ(R.f.n_submit, 1);
    CHECK_EQ(R.f.last_sqe.cdw0 & 0xFF, 0x02);
    CHECK_EQ(R.f.last_sqe.cdw10, 7);
    CHECK_EQ(R.f.last_sqe.cdw12 & 0xFFFF, 3);
    CHECK_EQ(rig_poll(&R, done), 1);
    CHECK_EQ(done[0], 1);
    CHECK_EQ(obans_complete(&R.a, 0, &st, sense, 18), 0);
    CHECK_EQ(st, OBANS_SC_GOOD);
    rig_disk_check(buf, 7, 16384, &bad);
    CHECK_EQ(bad, 0);
    CHECK_EQ(R.m.st.rd, 1);
    CHECK_EQ(R.m.st.bytes, 16384);
    CHECK_EQ(R.a.used[0], 0);
}

TEST(obans_read16_512_byte_blocks)
{
    u32 tag = 99, bad = 0;
    u64 done[OBANS_MASK_WORDS];
    u8 c[16], st = 0xFF, sense[18];
    u8 *buf = rig_va(DATA_BASE);
    struct obans_sg sg = {DATA_BASE, 8192};
    rig_init(&R, 512);
    CHECK_EQ(rig_start(&R), 0);
    cdb_rw16(c, 0x88, 0x123456789ull % R.nsze, 16);
    CHECK_EQ(rig_scsi(&R, c, 16, &sg, 1, buf, 8192, true, &tag, &st, sense), OBANS_SUBMITTED);
    CHECK_EQ(rig_poll(&R, done), 1);
    CHECK_EQ(obans_complete(&R.a, tag, &st, sense, 18), 0);
    rig_disk_check(buf, 0x123456789ull % R.nsze, 8192, &bad);
    CHECK_EQ(bad, 0);
    CHECK_EQ(st, OBANS_SC_GOOD);
}

TEST(obans_read_past_the_end_is_refused)
{
    u32 tag = 99;
    u8 c[10], st = 0xFF, sense[18];
    struct obans_sg sg = {DATA_BASE, 8192};
    up();
    cdb_rw10(c, 0x28, 0xFFFFFFFFu, 2); /* nsze is 0x1000000 */
    CHECK_EQ(rig_scsi(&R, c, 10, &sg, 1, rig_va(DATA_BASE), 8192, true, &tag, &st, sense), OBANS_DONE);
    CHECK_EQ(st, OBANS_SC_CHECK);
    CHECK(sense[2] == 5 && sense[12] == 0x21 && sense[13] == 0); /* ILLEGAL REQUEST, LBA out of range */
    CHECK_EQ(R.f.n_submit, 0);
}

TEST(obans_hardware_error_maps_to_check_condition)
{
    u32 tag = 99;
    u64 done[OBANS_MASK_WORDS];
    u8 c[10], st = 0xFF, sense[18];
    struct obans_sg sg = {DATA_BASE, 4096};
    up();
    R.hold = true;
    cdb_rw10(c, 0x28, 1, 1);
    CHECK_EQ(rig_scsi(&R, c, 10, &sg, 1, rig_va(DATA_BASE), 4096, true, &tag, &st, sense), OBANS_SUBMITTED);
    rig_complete(&R, R.f.last_tag, 0x281); /* SCT 2, SC 0x81: unrecovered read error */
    CHECK_EQ(rig_poll(&R, done), 1);
    CHECK_EQ(obans_complete(&R.a, tag, &st, sense, 18), 18);
    CHECK_EQ(st, OBANS_SC_CHECK);
    CHECK(sense[0] == 0x70 && sense[2] == 3 && sense[7] == 10 && sense[12] == 0x11 && sense[13] == 0); /* MEDIUM ERROR, unrecovered read error */
    CHECK_EQ(obans_complete(&R.a, tag, &st, sense, 18), -1); /* the tag is free: not completable twice */
}

TEST(obans_write_protected)
{
    u32 tag = 99;
    u8 c[16], st = 0xFF, sense[18], b[32];
    u32 n;
    struct obans_sg sg = {DATA_BASE, 4096};
    up();
    CHECK_EQ(R.m.info.flags, 0);
    cdb_rw10(c, 0x2A, 1000, 1);
    CHECK_EQ(rig_scsi(&R, c, 10, &sg, 1, rig_va(DATA_BASE), 4096, false, &tag, &st, sense), OBANS_DONE);
    CHECK_EQ(st, OBANS_SC_CHECK);
    CHECK(sense[2] == 7 && sense[12] == 0x27 && sense[13] == 0); /* DATA PROTECT, write protected */
    cdb_rw16(c, 0x8A, 1000, 1);
    CHECK_EQ(rig_scsi(&R, c, 16, &sg, 1, rig_va(DATA_BASE), 4096, false, &tag, &st, sense), OBANS_DONE);
    CHECK(st == OBANS_SC_CHECK && sense[2] == 7 && sense[12] == 0x27);
    CHECK_EQ(R.f.n_submit, 0); /* no doorbell: the mediator saw nothing */
    CHECK_EQ(R.m.st.wr, 0);
    CHECK_EQ(R.a.used[0], 0);
    memset(c, 0, 16);
    c[0] = 0x1A, c[2] = 0x3F, c[4] = 255; /* MODE SENSE(6) */
    CHECK_EQ(ask(c, 6, b, &n, sense), OBANS_SC_GOOD);
    CHECK(n >= 4 && (b[2] & 0x80));
    memset(c, 0, 16);
    c[0] = 0x5A, c[2] = 0x3F, c[8] = 255; /* MODE SENSE(10) */
    CHECK_EQ(ask(c, 10, b, &n, sense), OBANS_SC_GOOD);
    CHECK(n >= 8 && (b[3] & 0x80));
}

TEST(obans_mode_sense_wce_clear_in_no_write_build)
{
    u8 c[10] = {0x5A, 0, 0x08, 0, 0, 0, 0, 0, 64, 0}, b[64], sense[18];
    u32 n;
    up();
    CHECK_EQ(ask(c, 10, b, &n, sense), OBANS_SC_GOOD);
    CHECK_EQ(b[3] & 0x80, 0x80);
    CHECK_EQ(b[8 + 2] & 0x04, 0); /* caching page byte 2: WCE */
}

/* disk.sys sets SRB_FLAGS_QUEUE_ACTION_ENABLE (tagged requests, many per LU) only when the INQUIRY says CmdQue: byte 7 bit 1 (the STORAGE_DEVICE_DESCRIPTOR
 * CommandQueueing Storport derives from it, and the adapter's TaggedQueuing). Without it every request is untagged: queue depth 1 whatever the miniport admits. */
TEST(obans_inquiry_declares_command_queuing)
{
    u8 c[6], b[256], sense[18];
    u32 n;
    up();
    inquiry_cdb(c, 0, 0);
    CHECK_EQ(ask(c, 6, b, &n, sense), OBANS_SC_GOOD);
    CHECK_EQ(n, 36);
    CHECK_EQ(b[7] & 0x02, 0x02); /* CmdQue */
    CHECK_EQ(b[0] & 0x1F, 0x00); /* direct access block device */
    CHECK_EQ(b[3] & 0x0F, 0x02); /* response data format 2 */
    CHECK(b[2] >= 0x05);         /* SPC-3 or later */
}

TEST(obans_inquiry_standard_vpd_00_80_83)
{
    u8 c[6], b[256], sense[18];
    u32 n;
    up();
    inquiry_cdb(c, 0, 0);
    CHECK_EQ(ask(c, 6, b, &n, sense), OBANS_SC_GOOD);
    CHECK_EQ(n, 36);
    CHECK(b[0] == 0x00 && b[4] == 31 && !memcmp(b + 8, "OpenBoot", 8));
    inquiry_cdb(c, 1, 0x00);
    CHECK_EQ(ask(c, 6, b, &n, sense), OBANS_SC_GOOD);
    CHECK(b[1] == 0x00 && b[3] == 5 && b[4] == 0x00 && b[5] == 0x80 && b[6] == 0x83 && b[7] == 0xB0 && b[8] == 0xB1);
    inquiry_cdb(c, 1, 0x80);
    CHECK_EQ(ask(c, 6, b, &n, sense), OBANS_SC_GOOD);
    CHECK(b[1] == 0x80 && b[3] == 32 && !memcmp(b + 4, "A0A1A2A3A4A5A6A7A8A9AAABACADAEAF", 32)); /* the NGUID as the serial */
    inquiry_cdb(c, 1, 0x83);
    CHECK_EQ(ask(c, 6, b, &n, sense), OBANS_SC_GOOD);
    CHECK(b[1] == 0x83 && b[4] == 0x02 && b[5] == 0x01);        /* T10 vendor id descriptor first */
    CHECK(!memcmp(b + 4 + 4 + 56 + 4, "\xA0\xA1\xA2\xA3", 4)); /* then the NGUID as an EUI-64 descriptor */
    CHECK_EQ(b[3], 60 + 20 + 12); /* T10 (4 + 56), NGUID (4 + 16), EUI-64 (4 + 8) */
    inquiry_cdb(c, 1, 0x84);
    CHECK_EQ(ask(c, 6, b, &n, sense), OBANS_SC_CHECK); /* a page the core does not have */
    CHECK(sense[2] == 5 && sense[12] == 0x24);
}

TEST(obans_inquiry_vpd_b0_b1)
{
    u8 c[6], b[256], sense[18];
    u32 n, blocks;
    up();
    inquiry_cdb(c, 1, 0xB0);
    CHECK_EQ(ask(c, 6, b, &n, sense), OBANS_SC_GOOD);
    CHECK(b[1] == 0xB0 && b[2] == 0 && b[3] == 0x3C);
    CHECK_EQ(n, 64);
    blocks = (u32)b[8] << 24 | (u32)b[9] << 16 | (u32)b[10] << 8 | b[11];
    CHECK_EQ(blocks, 1024 * 1024 / 4096); /* max transfer 1 MiB */
    for (int i = 20; i < 32; i++) /* max UNMAP LBA count, descriptor count, optimal UNMAP granularity: no UNMAP */
        CHECK_EQ(b[i], 0);
    inquiry_cdb(c, 1, 0xB1);
    CHECK_EQ(ask(c, 6, b, &n, sense), OBANS_SC_GOOD);
    CHECK(b[1] == 0xB1 && b[3] == 0x3C && b[4] == 0 && b[5] == 1); /* medium rotation rate 1: non-rotational */
}

TEST(obans_read_capacity16_4k)
{
    u8 c[16], b[64], sense[18];
    u32 n;
    u64 last = 0;
    up();
    memset(c, 0, 16);
    c[0] = 0x9E, c[1] = 0x10, c[13] = 32;
    CHECK_EQ(ask(c, 16, b, &n, sense), OBANS_SC_GOOD);
    CHECK_EQ(n, 32);
    for (int i = 0; i < 8; i++)
        last = last << 8 | b[i];
    CHECK_EQ(last, NSZE_4K - 1);
    CHECK_EQ((u32)b[8] << 24 | (u32)b[9] << 16 | (u32)b[10] << 8 | b[11], 4096);
    memset(c, 0, 16);
    c[0] = 0x25; /* READ CAPACITY(10) */
    CHECK_EQ(ask(c, 10, b, &n, sense), OBANS_SC_GOOD);
    CHECK_EQ(n, 8);
    CHECK_EQ((u32)b[0] << 24 | (u32)b[1] << 16 | (u32)b[2] << 8 | b[3], NSZE_4K - 1);
    CHECK_EQ((u32)b[6] << 8 | b[7], 4096);
    memset(c, 0, 16);
    c[0] = 0x9E, c[1] = 0x11; /* another service action */
    CHECK_EQ(ask(c, 16, b, &n, sense), OBANS_SC_CHECK);
}

TEST(obans_unmap_refused)
{
    static const u8 ops[] = {0x42 /* UNMAP */, 0x41 /* WRITE SAME(10) */, 0x93 /* WRITE SAME(16) */, 0xA1 /* ATA PASS-THROUGH(12) */, 0x85 /* ATA PASS-THROUGH(16) */};
    u8 c[16], b[16], sense[18];
    u32 n;
    up();
    for (u32 i = 0; i < sizeof(ops); i++) {
        memset(c, 0, 16);
        c[0] = ops[i];
        CHECK_EQ(ask(c, 16, b, &n, sense), OBANS_SC_CHECK);
        CHECK(sense[2] == 5 && sense[12] == 0x20 && sense[13] == 0); /* ILLEGAL REQUEST, invalid command operation code */
    }
    CHECK_EQ(R.f.n_submit, 0);
}

TEST(obans_driver_answered_commands_send_nothing)
{
    u8 c[16], b[64], sense[18];
    u32 n;
    up();
    memset(c, 0, 16);
    c[0] = 0x00; /* TEST UNIT READY */
    CHECK_EQ(ask(c, 6, b, &n, sense), OBANS_SC_GOOD);
    c[0] = 0x1B; /* START STOP UNIT */
    CHECK_EQ(ask(c, 6, b, &n, sense), OBANS_SC_GOOD);
    c[0] = 0x35; /* SYNCHRONIZE CACHE(10): write disabled, no command */
    CHECK_EQ(ask(c, 10, b, &n, sense), OBANS_SC_GOOD);
    c[0] = 0x91; /* SYNCHRONIZE CACHE(16) */
    CHECK_EQ(ask(c, 16, b, &n, sense), OBANS_SC_GOOD);
    memset(c, 0, 16);
    c[0] = 0xA0, c[9] = 64; /* REPORT LUNS */
    CHECK_EQ(ask(c, 12, b, &n, sense), OBANS_SC_GOOD);
    CHECK_EQ(n, 16);
    CHECK(b[3] == 8 && !memcmp(b + 8, "\0\0\0\0\0\0\0\0", 8)); /* one LUN, number 0 */
    CHECK_EQ(R.f.n_submit, 0);
    CHECK_EQ(R.a.used[0], 0);
}
