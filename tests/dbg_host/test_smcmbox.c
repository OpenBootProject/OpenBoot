// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* smc_xport_mbox.c: the raw SMC mailbox transport over an injected register table, against fake_mbox.c. */
#include "dbg_test.h"
#include "fake_mbox.h"
#include "smc_engine.h"
#include "smc_proto.h"
#include "smc_xport_mbox.h"

#define MTPL_READ4 0x6d54504c00040010ULL /* READ_KEY mTPL size 4, no ID (smc_enc_read_key) */

static void setup(struct fake_mbox *f, struct smc_mbox_xport *t)
{
    fake_mbox_init(f, 1);
    CHECK(smc_mbox_xport_init(t, fake_mbox_io(f)) != NULL);
}

TEST(mbox_constants)
{
    CHECK_EQ(SMC_MBOX_PA_T6050, 0x28c608000ULL);
    CHECK_EQ(SMC_MBOX_A2I_CTRL, 0x110);
    CHECK_EQ(SMC_MBOX_I2A_CTRL, 0x114);
    CHECK_EQ(SMC_MBOX_A2I_SEND0, 0x800);
    CHECK_EQ(SMC_MBOX_A2I_SEND1, 0x808);
    CHECK_EQ(SMC_MBOX_I2A_RECV0, 0x830);
    CHECK_EQ(SMC_MBOX_I2A_RECV1, 0x838);
    CHECK_EQ(SMC_MBOX_CTRL_FULL, 1u << 16);
    CHECK_EQ(SMC_MBOX_CTRL_EMPTY, 1u << 17);
    CHECK_EQ(SMC_MBOX_EP_MGMT, 0);
    CHECK_EQ(SMC_MBOX_EP_SMC, 0x20);
    CHECK_EQ(SMC_MBOX_SKIP_MAX, 8);
}

TEST(mbox_init_rejects_null)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    fake_mbox_init(&f, 1);
    const struct smc_mbox_io *good = fake_mbox_io(&f);
    CHECK(smc_mbox_xport_init(NULL, good) == NULL);
    CHECK(smc_mbox_xport_init(&t, NULL) == NULL);
    struct smc_mbox_io io = *good;
    io.rd32 = NULL;
    CHECK(smc_mbox_xport_init(&t, &io) == NULL);
    io = *good; io.rd64 = NULL;
    CHECK(smc_mbox_xport_init(&t, &io) == NULL);
    io = *good; io.wr64 = NULL;
    CHECK(smc_mbox_xport_init(&t, &io) == NULL);
    io = *good; io.wmb = NULL;
    CHECK(smc_mbox_xport_init(&t, &io) == NULL);
    io = *good; io.rmb = NULL;
    CHECK(smc_mbox_xport_init(&t, &io) == NULL);
    io = *good; io.now_us = NULL;
    CHECK(smc_mbox_xport_init(&t, &io) == NULL);
    CHECK(smc_mbox_xport_init(&t, good) != NULL);
}

TEST(mbox_post_order)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    setup(&f, &t);
    CHECK(smc_mbox_post(&t, 0x20, 0x6d54504c00043010ULL));
    CHECK_EQ(f.ncalls, 4);
    CHECK_EQ(f.calls[0].kind, FM_RD32);
    CHECK_EQ(f.calls[0].off, 0x110);
    CHECK_EQ(f.calls[1].kind, FM_WMB);
    CHECK_EQ(f.calls[2].kind, FM_WR64);
    CHECK_EQ(f.calls[2].off, 0x800);
    CHECK_EQ(f.calls[3].kind, FM_WR64);
    CHECK_EQ(f.calls[3].off, 0x808);
    CHECK_EQ(f.nlog, 1);
    CHECK_EQ(f.log[0].ep, 0x20);
    CHECK_EQ(f.log[0].msg, 0x6d54504c00043010ULL);
    CHECK_EQ(f.proto_err, 0);
    CHECK_EQ(f.bad_off, 0);
    /* endpoint 0 is allowed too */
    CHECK(smc_mbox_post(&t, 0x00, 0x1234));
    CHECK_EQ(f.nlog, 2);
    CHECK_EQ(f.log[1].ep, 0);
    CHECK_EQ(f.log[1].msg, 0x1234);
}

TEST(mbox_post_full_nonblocking)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    setup(&f, &t);
    f.full = true;
    CHECK(!smc_mbox_post(&t, 0x20, MTPL_READ4));
    CHECK_EQ(t.full, 1);
    CHECK_EQ(f.n_rd32, 1);
    CHECK_EQ(f.n_wr64, 0);
    CHECK_EQ(f.n_wmb, 0);
    CHECK_EQ(f.nlog, 0);
    /* room again */
    f.full = false;
    CHECK(smc_mbox_post(&t, 0x20, MTPL_READ4));
    CHECK_EQ(f.nlog, 1);
    CHECK_EQ(t.full, 1);
}

TEST(mbox_post_refuses_other_ep)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    setup(&f, &t);
    CHECK(!smc_mbox_post(&t, 0x01, 1));
    CHECK(!smc_mbox_post(&t, 0x21, 1));
    CHECK_EQ(t.refused, 2);
    CHECK_EQ(f.ncalls, 0);
}

TEST(mbox_post_ep_sweep)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    setup(&f, &t);
    for (u32 ep = 0; ep < 256; ep++) {
        u32 calls = f.ncalls, nlog = f.nlog, refused = t.refused;
        bool ok = smc_mbox_post(&t, (u8)ep, 0x1111000000000000ULL | ep);
        if (ep == 0x00 || ep == 0x20) {
            CHECK(ok);
            CHECK_EQ(f.nlog, nlog + 1);
            CHECK_EQ(f.log[nlog].ep, ep);
            CHECK_EQ(t.refused, refused);
        } else {
            CHECK(!ok);
            CHECK_EQ(f.ncalls, calls); /* no register access at all */
            CHECK_EQ(f.nlog, nlog);
            CHECK_EQ(t.refused, refused + 1);
        }
    }
    CHECK_EQ(t.refused, 254);
    CHECK_EQ(f.nlog, 2);
    CHECK_EQ(f.proto_err, 0);
    CHECK_EQ(f.bad_off, 0);
}

TEST(mbox_pop_order_and_ep_mask)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    setup(&f, &t);
    const u64 m = 0x0123456789abcdefULL;
    fake_mbox_push(&f, 0x100000020ULL, m, 0);
    u8 ep = 0xff;
    u64 msg = 0;
    CHECK_EQ(smc_mbox_pop(&t, &ep, &msg), 1);
    CHECK_EQ(ep, 0x20);
    CHECK_EQ(msg, m);
    int c = fake_mbox_find(&f, FM_RD32, 0x114, 0);
    int r0 = fake_mbox_find(&f, FM_RD64, 0x830, 0);
    int r1 = fake_mbox_find(&f, FM_RD64, 0x838, 0);
    int mb = fake_mbox_find(&f, FM_RMB, 0, 0);
    CHECK(c == 0);
    CHECK(r0 > c);
    CHECK(r1 > r0);
    CHECK(mb > r1);
    CHECK_EQ(f.ncalls, 4);
    CHECK_EQ(f.bad_off, 0);
    CHECK_EQ(f.qhead, f.qtail);
}

TEST(mbox_pop_empty)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    setup(&f, &t);
    u8 ep = 0xee;
    u64 msg = 0x77;
    CHECK_EQ(smc_mbox_pop(&t, &ep, &msg), 0);
    CHECK_EQ(f.n_rd64, 0);
    CHECK_EQ(f.n_rmb, 0);
    CHECK_EQ(ep, 0xee);
    CHECK_EQ(msg, 0x77);
    CHECK_EQ(t.dead, 0);
}

TEST(mbox_pop_dead)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    setup(&f, &t);
    f.dead = true;
    u8 ep = 0;
    u64 msg = 0;
    CHECK_EQ(smc_mbox_pop(&t, &ep, &msg), -1);
    CHECK_EQ(t.dead, 1);
    CHECK_EQ(f.n_rd64, 0);
}

TEST(xport_skips_other_ep)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    setup(&f, &t);
    fake_mbox_push(&f, 0x00, 0xabcdef, 0);
    fake_mbox_push(&f, 0x20, 0x5555, 0);
    u64 m = 0x77;
    CHECK_EQ(t.x.try_recv(t.x.ctx, &m), 1);
    CHECK_EQ(m, 0x5555);
    CHECK_EQ(t.other_ep, 1);
    CHECK_EQ(t.x.try_recv(t.x.ctx, &m), 0);
    CHECK_EQ(t.other_ep, 1);
}

TEST(xport_skip_bound)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    setup(&f, &t);
    for (u32 i = 0; i < 9; i++)
        fake_mbox_push(&f, 0x00, 0x100 + i, 0);
    u64 m = 0x77;
    CHECK_EQ(t.x.try_recv(t.x.ctx, &m), 0);
    CHECK_EQ(t.other_ep, 8);
    CHECK_EQ(f.qtail - f.qhead, 1); /* the 9th is still queued */
    CHECK_EQ(m, 0x77);
    CHECK_EQ(t.x.try_recv(t.x.ctx, &m), 0); /* drops the 9th */
    CHECK_EQ(t.other_ep, 9);
    CHECK_EQ(f.qtail, f.qhead);
}

TEST(xport_recv_dead_is_negative)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    setup(&f, &t);
    f.dead = true;
    u64 m = 0;
    CHECK(t.x.try_recv(t.x.ctx, &m) < 0);
    CHECK_EQ(t.dead, 1);
}

TEST(xport_send_and_clock)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    setup(&f, &t);
    CHECK(t.x.try_send(t.x.ctx, 0x1234));
    CHECK_EQ(f.nlog, 1);
    CHECK_EQ(f.log[0].ep, 0x20);
    f.full = true;
    CHECK(!t.x.try_send(t.x.ctx, 0x1234));
    CHECK_EQ(f.nlog, 1);
    u64 a = t.x.now_us(t.x.ctx);
    u64 b = t.x.now_us(t.x.ctx);
    CHECK_EQ(b - a, 1);
    CHECK_EQ(f.n_now, 2);
}

TEST(xport_engine_end_to_end)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    setup(&f, &t);
    /* the SMC's reply: result 0, ID 3, size 4, value 0xcafef00d; due a little after the send */
    fake_mbox_push(&f, 0x20, 0 | (3u << 12) | (4ULL << 16) | (0xcafef00dULL << 32), 5);
    struct smc_engine e;
    smc_eng_init(&e, &t.x, 0, 3);
    u64 reply = 0;
    CHECK_EQ(smc_eng_run(&e, MTPL_READ4, &reply), 0);
    CHECK_EQ(f.nlog, 1);
    CHECK_EQ(f.log[0].ep, 0x20);
    CHECK_EQ(f.log[0].msg, 0x6d54504c00043010ULL); /* MTPL_READ4 | 3 << 12 */
    u64 enc = 0;
    CHECK_EQ(smc_enc_read_key(smc_fourcc("mTPL"), 4, &enc), 0);
    CHECK_EQ(enc, MTPL_READ4);
    CHECK_EQ((u32)(reply >> 32), 0xcafef00d);
    CHECK_EQ(e.state[3], SMC_REQ_FREE);
    CHECK_EQ(f.proto_err, 0);
    CHECK_EQ(f.bad_off, 0);
}

TEST(xport_engine_dead_mbox)
{
    struct fake_mbox f;
    struct smc_mbox_xport t;
    setup(&f, &t);
    struct smc_engine e;
    smc_eng_init(&e, &t.x, 0, 3);
    u8 id = 0;
    CHECK_EQ(smc_eng_submit(&e, MTPL_READ4, &id), 0);
    f.dead = true;
    smc_eng_pump(&e);
    CHECK(e.dead);
    CHECK_EQ(e.ctr.crashed, 1);
    CHECK_EQ(t.dead, 1);
}
