// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* smc_engine.c: asynchronous read-only SMC request engine against the scripted fake SMC. */
#include "dbg_test.h"
#include "fake_smc.h"
#include "smc_engine.h"
#include "smc_proto.h"

#define STEP 10u /* fake microseconds per now_us() call */

static u64 rk(const char k[4])
{
    u64 c = 0;
    smc_enc_read_key(smc_fourcc(k), 4, &c);
    return c;
}

static void setup(struct fake_smc *f, struct smc_engine *e, u8 first_id)
{
    fake_smc_init(f, STEP);
    smc_eng_init(e, fake_smc_xport(f), SMC_REQ_TIMEOUT_US, first_id);
}

/* reply word as the SMC sends it: result [7:0], id [15:12], size [31:16], value [63:32] */
static u64 reply_word(u8 result, u8 id, u16 size, u32 value)
{
    return (u64)result | (u64)(id & 0xf) << 12 | (u64)size << 16 | (u64)value << 32;
}

TEST(eng_read_ok)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 0);
    u64 cmd = rk("mTPL");
    fake_smc_script(&f, cmd, 0, 0x11223344, 4, 100, -1);
    u8 id = 0xff;
    CHECK_EQ(smc_eng_submit(&e, cmd, &id), 0);
    CHECK_EQ(id, 0);
    CHECK_EQ(f.nlog, 1);
    CHECK_EQ(f.log[0], smc_with_id(cmd, 0));
    CHECK_EQ(e.state[0], SMC_REQ_SENT);
    u64 r = 0;
    CHECK_EQ(smc_eng_poll(&e, id, &r), 0);
    fake_smc_advance(&f, 100);
    smc_eng_pump(&e);
    CHECK_EQ(smc_eng_poll(&e, id, &r), 1);
    struct smc_reply d;
    smc_dec_reply(r, &d);
    CHECK_EQ(d.value, 0x11223344);
    CHECK_EQ(d.result, 0);
    CHECK_EQ(e.ctr.sent, 1);
    CHECK_EQ(e.ctr.done, 1);
    CHECK_EQ(e.ctr.err, 0);
    CHECK_EQ(e.state[0], SMC_REQ_FREE);
    /* a freed ID polls as EINVAL */
    CHECK_EQ(smc_eng_poll(&e, id, &r), SMC_ENG_EINVAL);
    CHECK_EQ(smc_eng_poll(&e, 16, &r), SMC_ENG_EINVAL);
    CHECK(!e.dead);
}

TEST(eng_stray_reply_dropped)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 0);
    u64 cmd = rk("mTPL");
    fake_smc_script(&f, cmd, 0, 0xaaaa5555, 4, 200, -1);
    u8 id = 0xff;
    CHECK_EQ(smc_eng_submit(&e, cmd, &id), 0);
    CHECK_EQ(id, 0);
    /* a reply with ID 7, never sent */
    fake_smc_inject(&f, f.now + 50, reply_word(0, 7, 4, 0xdeadbeef));
    fake_smc_advance(&f, 60);
    smc_eng_pump(&e);
    CHECK_EQ(e.ctr.stray, 1);
    CHECK_EQ(e.state[7], SMC_REQ_FREE);
    u64 r = 0;
    CHECK_EQ(smc_eng_poll(&e, id, &r), 0);
    fake_smc_advance(&f, 200);
    smc_eng_pump(&e);
    CHECK_EQ(smc_eng_poll(&e, id, &r), 1);
    CHECK_EQ((u32)(r >> 32), 0xaaaa5555);
    CHECK_EQ(e.ctr.done, 1);
}

TEST(eng_duplicate_reply_to_done_is_stray)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 0);
    u64 cmd = rk("mTPL");
    fake_smc_script(&f, cmd, 0, 0x1, 4, 10, -1);
    u8 id;
    CHECK_EQ(smc_eng_submit(&e, cmd, &id), 0);
    fake_smc_inject(&f, f.now + 40, reply_word(0, id, 4, 0x2));
    fake_smc_advance(&f, 50);
    smc_eng_pump(&e);
    CHECK_EQ(e.ctr.done, 1);
    CHECK_EQ(e.ctr.stray, 1);
    u64 r = 0;
    CHECK_EQ(smc_eng_poll(&e, id, &r), 1);
    CHECK_EQ((u32)(r >> 32), 0x1); /* the first reply, not the duplicate */
}

TEST(eng_notification_between)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 0);
    u64 cmd = rk("mTPL");
    fake_smc_script(&f, cmd, 0, 0x01020304, 4, 100, -1);
    u8 id;
    CHECK_EQ(smc_eng_submit(&e, cmd, &id), 0);
    /* notification carrying the same ID and another value arrives first */
    fake_smc_inject(&f, f.now + 10, reply_word(SMC_RESULT_NOTIFICATION, id, 0, 0x99999999));
    fake_smc_advance(&f, 200);
    smc_eng_pump(&e);
    CHECK_EQ(e.ctr.notif, 1);
    CHECK_EQ(e.ctr.stray, 0);
    u64 r = 0;
    CHECK_EQ(smc_eng_poll(&e, id, &r), 1);
    CHECK_EQ((u32)(r >> 32), 0x01020304);
}

TEST(eng_out_of_order)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 0);
    u64 a = rk("TAAA"), b = rk("TBBB");
    fake_smc_script(&f, a, 0, 0xaaaa, 4, 500, -1);
    fake_smc_script(&f, b, 0, 0xbbbb, 4, 50, -1);
    u8 ia, ib;
    CHECK_EQ(smc_eng_submit(&e, a, &ia), 0);
    CHECK_EQ(smc_eng_submit(&e, b, &ib), 0);
    CHECK(ia != ib);
    fake_smc_advance(&f, 100);
    u64 r = 0;
    CHECK_EQ(fake_smc_pending(&f), 2);
    smc_eng_pump(&e);
    CHECK_EQ(smc_eng_poll(&e, ia, &r), 0);
    CHECK_EQ(smc_eng_poll(&e, ib, &r), 1);
    CHECK_EQ((u32)(r >> 32), 0xbbbb);
    fake_smc_advance(&f, 500);
    smc_eng_pump(&e);
    CHECK_EQ(smc_eng_poll(&e, ia, &r), 1);
    CHECK_EQ((u32)(r >> 32), 0xaaaa);
    CHECK_EQ(e.ctr.done, 2);
    CHECK_EQ(e.ctr.stray, 0);
}

TEST(eng_out_of_order_one_pump)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 0);
    u64 a = rk("TAAA"), b = rk("TBBB");
    fake_smc_script(&f, a, 0, 0xaaaa, 4, 300, -1);
    fake_smc_script(&f, b, 0, 0xbbbb, 4, 100, -1);
    u8 ia, ib;
    CHECK_EQ(smc_eng_submit(&e, a, &ia), 0);
    CHECK_EQ(smc_eng_submit(&e, b, &ib), 0);
    fake_smc_advance(&f, 1000);
    smc_eng_pump(&e); /* both due: B's reply comes out first */
    CHECK_EQ(f.recv_log[0] >> 32, 0xbbbb);
    CHECK_EQ(f.recv_log[1] >> 32, 0xaaaa);
    u64 r = 0;
    CHECK_EQ(smc_eng_poll(&e, ia, &r), 1);
    CHECK_EQ((u32)(r >> 32), 0xaaaa);
    CHECK_EQ(smc_eng_poll(&e, ib, &r), 1);
    CHECK_EQ((u32)(r >> 32), 0xbbbb);
}

TEST(eng_timeout_then_lost)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 0);
    u64 cmd = rk("mTPL");
    u8 id;
    CHECK_EQ(smc_eng_submit(&e, cmd, &id), 0);
    u64 t0 = e.sent_us[id];
    u64 r = 0;
    fake_smc_set_time(&f, t0 + SMC_REQ_TIMEOUT_US - 2 * STEP);
    CHECK_EQ(smc_eng_poll(&e, id, &r), 0); /* poll reads now = t0 + 19980 */
    smc_eng_pump(&e);
    CHECK_EQ(e.state[id], SMC_REQ_SENT);
    CHECK_EQ(e.ctr.timeouts, 0);
    fake_smc_set_time(&f, t0 + SMC_REQ_TIMEOUT_US + 1);
    CHECK_EQ(smc_eng_poll(&e, id, &r), SMC_ENG_ETIMEDOUT);
    CHECK_EQ(e.state[id], SMC_REQ_LOST);
    CHECK_EQ(e.ctr.timeouts, 1);
    CHECK_EQ(e.consecutive_timeouts, 1);
    /* polling a LOST ID again still says timed out and counts nothing more */
    CHECK_EQ(smc_eng_poll(&e, id, &r), SMC_ENG_ETIMEDOUT);
    CHECK_EQ(e.ctr.timeouts, 1);
    CHECK(!e.dead);
}

TEST(eng_pump_times_out_sent)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 0);
    u8 id;
    CHECK_EQ(smc_eng_submit(&e, rk("mTPL"), &id), 0);
    fake_smc_advance(&f, SMC_REQ_TIMEOUT_US + 1);
    smc_eng_pump(&e);
    CHECK_EQ(e.state[id], SMC_REQ_LOST);
    CHECK_EQ(e.ctr.timeouts, 1);
    u64 r;
    CHECK_EQ(smc_eng_poll(&e, id, &r), SMC_ENG_ETIMEDOUT);
    CHECK_EQ(e.ctr.timeouts, 1);
}

TEST(eng_late_reply_frees_lost_id)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 5);
    u64 cmd = rk("mTPL");
    fake_smc_script(&f, cmd, 0, 0x77, 4, 30000, -1);
    u8 id;
    CHECK_EQ(smc_eng_submit(&e, cmd, &id), 0);
    CHECK_EQ(id, 5);
    fake_smc_advance(&f, SMC_REQ_TIMEOUT_US + 1);
    u64 r = 0;
    CHECK_EQ(smc_eng_poll(&e, id, &r), SMC_ENG_ETIMEDOUT);
    /* while LOST, ID 5 is never handed out again: 15 more submits take every other ID */
    u8 ids[16];
    for (u32 i = 0; i < 15; i++) {
        CHECK_EQ(smc_eng_submit(&e, rk("TXXX"), &ids[i]), 0);
        CHECK(ids[i] != 5);
    }
    u8 extra;
    CHECK_EQ(smc_eng_submit(&e, rk("TXXX"), &extra), SMC_ENG_EBUSY);
    fake_smc_advance(&f, 10000); /* the late reply is due now */
    smc_eng_pump(&e);
    CHECK_EQ(e.ctr.late, 1);
    CHECK_EQ(e.ctr.done, 0); /* the late reply completed nothing */
    CHECK_EQ(e.state[5], SMC_REQ_FREE);
    /* none of the 15 outstanding requests took the late value */
    for (u32 i = 0; i < 15; i++)
        CHECK_EQ(e.state[ids[i]], SMC_REQ_SENT);
    /* the freed ID is the only FREE one, so the next submit gets it */
    CHECK_EQ(smc_eng_submit(&e, rk("TXXX"), &extra), 0);
    CHECK_EQ(extra, 5);
    CHECK(!e.dead);
}

TEST(eng_late_reply_id_reused)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 0);
    u64 cmd = rk("mTPL");
    fake_smc_script(&f, cmd, 0, 0x77, 4, 30000, -1);
    u8 id;
    CHECK_EQ(smc_eng_submit(&e, cmd, &id), 0);
    fake_smc_advance(&f, SMC_REQ_TIMEOUT_US + 1);
    u64 r;
    CHECK_EQ(smc_eng_poll(&e, id, &r), SMC_ENG_ETIMEDOUT);
    fake_smc_advance(&f, 10000);
    smc_eng_pump(&e);
    CHECK_EQ(e.ctr.late, 1);
    /* walk the round robin back to the freed ID: each request answered at once */
    u64 c2 = rk("TNEW");
    for (u32 i = 0; i < 16; i++)
        fake_smc_script(&f, c2, 0, 0x100 + i, 4, 0, -1);
    bool reused = false;
    for (u32 i = 0; i < 16; i++) {
        u8 j;
        CHECK_EQ(smc_eng_submit(&e, c2, &j), 0);
        smc_eng_pump(&e);
        CHECK_EQ(smc_eng_poll(&e, j, &r), 1);
        CHECK_EQ((u32)(r >> 32), 0x100 + i);
        if (j == id)
            reused = true;
    }
    CHECK(reused);
    CHECK(!e.dead);
    CHECK_EQ(e.consecutive_timeouts, 0);
}

TEST(eng_three_timeouts_dead)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 0);
    u64 r;
    for (u32 i = 0; i < 3; i++) {
        u8 id;
        CHECK(!e.dead);
        CHECK_EQ(smc_eng_submit(&e, rk("mTPL"), &id), 0);
        fake_smc_advance(&f, SMC_REQ_TIMEOUT_US + 1);
        CHECK_EQ(smc_eng_poll(&e, id, &r), SMC_ENG_ETIMEDOUT);
        CHECK_EQ(e.consecutive_timeouts, i + 1);
    }
    CHECK(e.dead);
    u32 sent = f.nlog;
    u8 id;
    CHECK_EQ(smc_eng_submit(&e, rk("mTPL"), &id), SMC_ENG_EIO);
    CHECK_EQ(f.nlog, sent);
}

TEST(eng_two_timeouts_then_reply_not_dead)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 0);
    u64 r;
    u8 id;
    for (u32 i = 0; i < 2; i++) {
        CHECK_EQ(smc_eng_submit(&e, rk("mTPL"), &id), 0);
        fake_smc_advance(&f, SMC_REQ_TIMEOUT_US + 1);
        CHECK_EQ(smc_eng_poll(&e, id, &r), SMC_ENG_ETIMEDOUT);
    }
    u64 ok = rk("TOK_");
    fake_smc_script(&f, ok, 0, 0x5, 4, 0, -1);
    CHECK_EQ(smc_eng_submit(&e, ok, &id), 0);
    smc_eng_pump(&e);
    CHECK_EQ(smc_eng_poll(&e, id, &r), 1);
    CHECK_EQ(e.consecutive_timeouts, 0);
    CHECK_EQ(smc_eng_submit(&e, rk("mTPL"), &id), 0);
    fake_smc_advance(&f, SMC_REQ_TIMEOUT_US + 1);
    CHECK_EQ(smc_eng_poll(&e, id, &r), SMC_ENG_ETIMEDOUT);
    CHECK(!e.dead);
}

/* 16 LOST IDs make the engine dead even when no three timeouts are consecutive */
TEST(eng_all_ids_lost_dead)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 0);
    u64 ok = rk("TOK_"), lost = rk("TLST");
    for (u32 i = 0; i < 16; i++)
        fake_smc_script(&f, ok, 0, i, 4, 0, -1);
    u64 r;
    for (u32 i = 0; i < 16; i++) {
        u8 id;
        CHECK(!e.dead);
        CHECK_EQ(smc_eng_submit(&e, lost, &id), 0);
        fake_smc_advance(&f, SMC_REQ_TIMEOUT_US + 1);
        CHECK_EQ(smc_eng_poll(&e, id, &r), SMC_ENG_ETIMEDOUT);
        CHECK_EQ(e.consecutive_timeouts, 1);
        if (i == 15)
            break;
        CHECK_EQ(smc_eng_submit(&e, ok, &id), 0);
        smc_eng_pump(&e);
        CHECK_EQ(smc_eng_poll(&e, id, &r), 1);
        CHECK_EQ(e.consecutive_timeouts, 0);
    }
    for (u32 i = 0; i < 16; i++)
        CHECK_EQ(e.state[i], SMC_REQ_LOST);
    CHECK_EQ(e.ctr.timeouts, 16);
    CHECK(e.dead);
    u8 id;
    CHECK_EQ(smc_eng_submit(&e, ok, &id), SMC_ENG_EIO);
}

TEST(eng_crash_dead)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 0);
    u64 cmd = rk("mTPL");
    fake_smc_script(&f, cmd, 0, 0x1, 4, 0, -1);
    u8 id;
    CHECK_EQ(smc_eng_submit(&e, cmd, &id), 0);
    f.crash = true;
    smc_eng_pump(&e);
    CHECK_EQ(e.ctr.crashed, 1);
    CHECK(e.dead);
    smc_eng_pump(&e); /* a dead engine no longer reads the transport */
    CHECK_EQ(e.ctr.crashed, 1);
    u64 r;
    CHECK_EQ(smc_eng_poll(&e, id, &r), SMC_ENG_EIO);
    CHECK_EQ(e.state[id], SMC_REQ_LOST);
    CHECK_EQ(smc_eng_submit(&e, cmd, &id), SMC_ENG_EIO);
}

TEST(eng_full_is_ebusy_nonblocking)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 0);
    f.full = true;
    u64 t0 = f.now;
    u8 id = 0xee;
    CHECK_EQ(smc_eng_submit(&e, rk("mTPL"), &id), SMC_ENG_EBUSY);
    CHECK_EQ(f.nlog, 0);
    CHECK(f.now - t0 <= STEP);
    CHECK_EQ(e.ctr.full, 1);
    CHECK_EQ(e.ctr.sent, 0);
    for (u32 i = 0; i < 16; i++)
        CHECK_EQ(e.state[i], SMC_REQ_FREE);
    CHECK_EQ(e.next_id, 0);
    f.full = false;
    CHECK_EQ(smc_eng_submit(&e, rk("mTPL"), &id), 0);
    CHECK_EQ(id, 0);
}

TEST(eng_result_error_one_request)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 0);
    u64 a = rk("TBAD"), b = rk("TGOD");
    fake_smc_script(&f, a, 0x84, 0, 0, 0, -1);
    fake_smc_script(&f, b, 0, 0x42, 4, 0, -1);
    u8 ia, ib;
    CHECK_EQ(smc_eng_submit(&e, a, &ia), 0);
    smc_eng_pump(&e);
    u64 r = 0;
    CHECK_EQ(smc_eng_poll(&e, ia, &r), SMC_ENG_EIO);
    CHECK_EQ(r & 0xff, 0x84);
    CHECK_EQ(e.ctr.err, 1);
    CHECK_EQ(e.state[ia], SMC_REQ_FREE);
    CHECK_EQ(smc_eng_submit(&e, b, &ib), 0);
    smc_eng_pump(&e);
    CHECK_EQ(smc_eng_poll(&e, ib, &r), 1);
    CHECK_EQ((u32)(r >> 32), 0x42);
    CHECK_EQ(e.ctr.err, 1);
    CHECK_EQ(e.ctr.done, 2);
    CHECK(!e.dead);
}

TEST(eng_refuses_write_opcodes)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 0);
    static const u64 cmds[] = {
        0x6d54504c00040011ULL, /* WRITE_KEY */
        0x0000000000000017ULL, /* INITIALIZE */
        0x6d54504c00040020ULL, /* RW_KEY */
    };
    for (u32 i = 0; i < 3; i++) {
        u8 id = 0xee;
        CHECK_EQ(smc_eng_submit(&e, cmds[i], &id), SMC_ENG_EPERM);
        CHECK_EQ(id, 0xee);
    }
    CHECK_EQ(f.nlog, 0);
    CHECK_EQ(e.ctr.perm, 3);
    CHECK_EQ(e.ctr.sent, 0);
    for (u32 i = 0; i < 16; i++)
        CHECK_EQ(e.state[i], SMC_REQ_FREE);
    /* every opcode outside 0x10/0x12/0x13 is refused */
    for (u32 op = 0; op < 256; op++) {
        u8 id;
        int rc = smc_eng_submit(&e, op, &id);
        if (op == 0x10 || op == 0x12 || op == 0x13) {
            CHECK_EQ(rc, 0);
            smc_eng_pump(&e);
        } else {
            CHECK_EQ(rc, SMC_ENG_EPERM);
        }
    }
    CHECK_EQ(f.nlog, 3);
    CHECK_EQ(e.ctr.perm, 3 + 253);
    /* the run wrapper is no way around the allowlist */
    u64 r;
    CHECK_EQ(smc_eng_run(&e, cmds[0], &r), SMC_ENG_EPERM);
    CHECK_EQ(f.nlog, 3);
}

TEST(eng_id_bits_einval)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 0);
    u8 id = 0xee;
    CHECK_EQ(smc_eng_submit(&e, smc_with_id(rk("mTPL"), 3), &id), SMC_ENG_EINVAL);
    CHECK_EQ(f.nlog, 0);
    CHECK_EQ(id, 0xee);
}

TEST(eng_pump_bounded)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 0);
    for (u32 i = 0; i < 40; i++)
        fake_smc_inject(&f, 0, reply_word(SMC_RESULT_NOTIFICATION, 0, 0, i));
    smc_eng_pump(&e);
    CHECK_EQ(e.ctr.notif, SMC_ENG_PUMP_MAX);
    smc_eng_pump(&e);
    CHECK_EQ(e.ctr.notif, 40);
}

TEST(eng_first_id_and_round_robin)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 15);
    u8 id;
    CHECK_EQ(smc_eng_submit(&e, rk("mTPL"), &id), 0);
    CHECK_EQ(id, 15);
    CHECK_EQ(smc_eng_submit(&e, rk("mTPL"), &id), 0);
    CHECK_EQ(id, 0);
    CHECK_EQ(f.log[1], smc_with_id(rk("mTPL"), 0));
}

TEST(eng_run_sync)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 1);
    u64 cmd = rk("mTPL");
    fake_smc_script(&f, cmd, 0, 0xcafef00d, 4, 500, -1);
    u64 r = 0;
    CHECK_EQ(smc_eng_run(&e, cmd, &r), 0);
    CHECK_EQ((u32)(r >> 32), 0xcafef00d);
    CHECK_EQ(e.state[1], SMC_REQ_FREE);
    /* no reply: ETIMEDOUT, and the loop ends within the timeout plus a few clock steps */
    u64 t0 = f.now;
    CHECK_EQ(smc_eng_run(&e, rk("TNON"), &r), SMC_ENG_ETIMEDOUT);
    CHECK(f.now - t0 <= SMC_REQ_TIMEOUT_US + 8 * STEP);
    CHECK_EQ(e.ctr.timeouts, 1);
    /* error RESULT comes back as EIO */
    u64 bad = rk("TBAD");
    fake_smc_script(&f, bad, 0x84, 0, 0, 0, -1);
    CHECK_EQ(smc_eng_run(&e, bad, &r), SMC_ENG_EIO);
    /* mailbox full for good: run gives up within the timeout, nothing sent */
    f.full = true;
    u32 sent = f.nlog;
    t0 = f.now;
    CHECK_EQ(smc_eng_run(&e, cmd, &r), SMC_ENG_EBUSY);
    CHECK_EQ(f.nlog, sent);
    CHECK(f.now - t0 <= SMC_REQ_TIMEOUT_US + 8 * STEP);
    /* mailbox full for a while: run retries and then completes */
    fake_smc_script(&f, cmd, 0, 0x600d, 4, 0, -1);
    f.full_until_us = f.now + 1000;
    f.full = false;
    CHECK_EQ(smc_eng_run(&e, cmd, &r), 0);
    CHECK_EQ((u32)(r >> 32), 0x600d);
    /* a dead engine: EIO at once */
    f.crash = true;
    smc_eng_pump(&e);
    CHECK(e.dead);
    CHECK_EQ(smc_eng_run(&e, cmd, &r), SMC_ENG_EIO);
}

/* BU1-3: the timeout can change only while no request is in flight. */
TEST(eng_set_timeout_idle_only)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 0);
    CHECK_EQ(e.timeout_us, SMC_REQ_TIMEOUT_US);
    /* no request: accepted, the field changes; 0 selects the default again */
    CHECK(smc_eng_set_timeout(&e, 3000000u));
    CHECK_EQ(e.timeout_us, 3000000u);
    CHECK(smc_eng_set_timeout(&e, 0));
    CHECK_EQ(e.timeout_us, SMC_REQ_TIMEOUT_US);
    CHECK(smc_eng_set_timeout(&e, 3000000u));

    /* one SENT: refused, unchanged */
    u64 cmd = rk("mTPL");
    fake_smc_script(&f, cmd, 0, 1, 4, 100, -1);
    u8 id = 0xff;
    CHECK_EQ(smc_eng_submit(&e, cmd, &id), 0);
    CHECK(!smc_eng_set_timeout(&e, 0));
    CHECK_EQ(e.timeout_us, 3000000u);
    CHECK(!smc_eng_set_timeout(&e, 5000));
    CHECK_EQ(e.timeout_us, 3000000u);

    /* after the reply the ID is DONE (not SENT): accepted */
    fake_smc_advance(&f, 100);
    smc_eng_pump(&e);
    CHECK(smc_eng_set_timeout(&e, 0));
    CHECK_EQ(e.timeout_us, SMC_REQ_TIMEOUT_US);
    u64 r = 0;
    CHECK_EQ(smc_eng_poll(&e, id, &r), 1);
    CHECK(smc_eng_set_timeout(&e, 3000000u));
    CHECK_EQ(e.timeout_us, 3000000u);
}

/* A LOST ID keeps its state when the timeout changes (the late reply must still free it). */
TEST(eng_set_timeout_keeps_lost)
{
    struct fake_smc f;
    struct smc_engine e;
    setup(&f, &e, 0);
    u8 id = 0xff;
    u64 r = 0;
    CHECK_EQ(smc_eng_submit(&e, rk("TNON"), &id), 0);
    fake_smc_advance(&f, SMC_REQ_TIMEOUT_US + 1);
    CHECK_EQ(smc_eng_poll(&e, id, &r), SMC_ENG_ETIMEDOUT);
    CHECK_EQ(e.state[id], SMC_REQ_LOST);
    CHECK(smc_eng_set_timeout(&e, 3000000u));
    CHECK_EQ(e.state[id], SMC_REQ_LOST);
    CHECK(smc_eng_set_timeout(&e, 0));
    CHECK_EQ(e.state[id], SMC_REQ_LOST);
    CHECK_EQ(e.consecutive_timeouts, 1);
}

/* A reply 50 ms late: the 3 s probe timeout completes it, the default 20 ms timeout loses it. */
TEST(eng_probe_timeout_slow_reply_ok)
{
    struct fake_smc f;
    struct smc_engine e;
    u64 cmd = rk("mTPL"), r = 0;

    setup(&f, &e, 0);
    f.idle_recv_advance_us = 10000; /* the clock moves 10 ms on every poll of an empty mailbox */
    f.step = 0;
    CHECK(smc_eng_set_timeout(&e, 3000000u));
    fake_smc_script(&f, cmd, 0, 0xabcd, 4, 50000, -1);
    CHECK_EQ(smc_eng_run(&e, cmd, &r), 0);
    CHECK_EQ((u32)(r >> 32), 0xabcd);
    CHECK(!e.dead);
    CHECK_EQ(e.ctr.timeouts, 0);

    setup(&f, &e, 0); /* default timeout, same script */
    f.idle_recv_advance_us = 10000;
    f.step = 0;
    fake_smc_script(&f, cmd, 0, 0xabcd, 4, 50000, -1);
    CHECK_EQ(smc_eng_run(&e, cmd, &r), SMC_ENG_ETIMEDOUT);
    CHECK_EQ(e.ctr.timeouts, 1);
}
