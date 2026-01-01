// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dbg_dockch.c: the RSP monitor on the dockchannel FIFO, over a fake FIFO (free count, RX count), and two stubs sharing one monitor (dbg_rsp.c owner token). */
#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "fake_mem.h"
#include "dbg/dbg_dockch.h"
#include "dbg/dbg_mon.h"
#include "dbg/dbg_region.h"
#include "dbg/dbg_rsp.h"
#include "dbg/dbg_util.h"

#define RING_BASE 0x10023500000ULL

static lifeline_log_t ring;
static struct dbg_mbox mbox;
static struct dbg_cfg cfg;
static struct dbg_mon mon;
static struct dbg_stall stall;
static u8 rxa[0x10000], txa[0x20000], rxb[0x10000], txb[0x20000];
static struct dbg_rsp ra, rb; /* a: the gadget's stub, driven by hand; b: the FIFO's */

/* the fake FIFO: TX bytes land in tx[], the room is what the test hands out, RX is a queue */
static struct {
    u8 tx[0x20000], rx[0x4000];
    u32 txn, rxn, rxr, room;
    u32 tx_stores, rx_pops;
} fifo;

static u32 f_free(void *c) { return fifo.room; }
static void f_tx(void *c, u8 b)
{
    CHECK(fifo.room > 0); /* never a store without room */
    fifo.room--;
    fifo.tx[fifo.txn++] = b;
    fifo.tx_stores++;
}
static u32 f_rxcount(void *c) { return fifo.rxn - fifo.rxr; }
static u32 f_rx(void *c)
{
    fifo.rx_pops++;
    return (u32)fifo.rx[fifo.rxr++] << 8 | 0xa50000 | 0x5a; /* the byte is in bits 15:8, the rest is not it */
}
static const struct dockch_io io = {f_free, f_tx, f_rxcount, f_rx, NULL};

static volatile u32 lock;
static struct dockch d;
static struct dockch_shared shared;
static u64 fake_ticks;
static char aout[0x20000];
static u32 aoutn;
static u64 ticks(void) { return fake_ticks++; }

static void start(void)
{
    static bool mapped;

    if (!mapped) {
        fake_mem_map(RING_BASE, &ring, sizeof ring);
        mapped = true;
    }
    memset(&ring, 0, sizeof ring);
    ring.magic = LIFELINE_LOG_MAGIC;
    memset(&mbox, 0, sizeof mbox);
    memset(&cfg, 0, sizeof cfg);
    memset(&fifo, 0, sizeof fifo);
    lock = 0;
    fake_ticks = 0;
    aoutn = 0;
    aout[0] = 0;
    stall = (struct dbg_stall){.hb_changed_at = fake_now};
    mon_init(&mon, &(struct dbg_mon_env){.mbox = &mbox, .ring = &ring, .stall = &stall, .mbox_timeout_ms = 5000});
    struct dbg_rsp_env env = {.mbox = &mbox, .cfg = &cfg, .ring = &ring, .mon = &mon, .o_pkt_max = 0};
    rsp_init(&ra, rxa, sizeof rxa, txa, sizeof txa, &env);
    rsp_init(&rb, rxb, sizeof rxb, txb, sizeof txb, &env);
    memset(&shared, 0, sizeof shared);
    dockch_init(&d, &io, &lock, &shared);
}

static void rx_bytes(const char *s)
{
    for (; *s; s++)
        fifo.rx[fifo.rxn++] = (u8)*s;
}

static void rx_packet(const char *body)
{
    u8 sum = 0;
    char cs[4];

    rx_bytes("$");
    rx_bytes(body);
    for (const char *p = body; *p; p++)
        sum += (u8)*p;
    snprintf(cs, sizeof cs, "%02x", sum);
    rx_bytes("#");
    rx_bytes(cs);
}

static void rx_rcmd(const char *cmd)
{
    char body[128] = "qRcmd,";
    u32 n = strlen(body);

    for (; *cmd; cmd++)
        n += snprintf(body + n, sizeof body - n, "%02x", (u8)*cmd);
    rx_packet(body);
}

static const char *txs(void)
{
    fifo.tx[fifo.txn] = 0;
    return (const char *)fifo.tx;
}

static void pass(void)
{
    dockch_pass(&d, &rb, fake_now);
}

/* the gadget side, by hand: the same loop as dbg_core.c's rsp_pass over a byte buffer */
static void a_feed_packet(const char *body)
{
    u8 pkt[512];
    u8 sum = 0;
    u32 n = 0;

    pkt[n++] = '$';
    for (const char *p = body; *p; p++) {
        pkt[n++] = *p;
        sum += (u8)*p;
    }
    n += snprintf((char *)pkt + n, 8, "#%02x", sum);
    for (u32 off = 0; off < n;)
        off += rsp_feed(&ra, pkt + off, n - off, fake_now);
}
static void a_pump(void)
{
    u32 n;

    rsp_tick(&ra, fake_now);
    while ((n = rsp_drain(&ra, (u8 *)aout + aoutn, sizeof aout - 1 - aoutn)))
        aoutn += n;
    aout[aoutn] = 0;
}
static void a_rcmd(const char *cmd)
{
    char body[128] = "qRcmd,";
    u32 n = strlen(body);

    for (; *cmd; cmd++)
        n += snprintf(body + n, sizeof body - n, "%02x", (u8)*cmd);
    a_feed_packet(body);
}

TEST(dockch_request_in_reply_out_with_noise_before) {
    start();
    fifo.room = 4000;
    rx_bytes("[console] hello\r\n");
    rx_packet("qSupported");
    pass();
    CHECK(strstr(txs(), "+$PacketSize=10000;"));
    CHECK_EQ(lock, DOCKCH_LOCK_FREE); /* the reply has gone: the lock is back */
    CHECK_EQ(fifo.rxr, fifo.rxn);
    CHECK(dockch_idle(&d, &rb));
}

TEST(dockch_tx_never_stores_without_room_and_holds_the_lock_between_passes) {
    u32 total;

    start();
    fifo.room = 7;
    rx_packet("qSupported");
    pass();
    CHECK_EQ(fifo.txn, 7);
    CHECK_EQ(lock, DOCKCH_LOCK_DBG); /* the packet is part-written */
    CHECK(!dockch_idle(&d, &rb));
    pass(); /* no room: nothing happens, nothing waits */
    CHECK_EQ(fifo.txn, 7);
    fifo.room = 1;
    pass();
    CHECK_EQ(fifo.txn, 8);
    fifo.room = 4000;
    pass();
    total = fifo.txn;
    CHECK(total > 40);
    CHECK(strstr(txs(), "+$PacketSize=10000;QStartNoAckMode+;qXfer:features:read+#"));
    CHECK_EQ(lock, DOCKCH_LOCK_FREE);
    CHECK(dockch_idle(&d, &rb));
}

TEST(dockch_console_holding_the_lock_keeps_the_reply_back) {
    start();
    fifo.room = 4000;
    CHECK(dockch_con_enter(&lock, ticks, 100)); /* a console write call is under way */
    rx_packet("qSupported");
    pass();
    CHECK_EQ(fifo.txn, 0);
    CHECK(d.lock_busy > 0);
    dockch_con_leave(&lock);
    pass();
    CHECK(strstr(txs(), "+$PacketSize"));
    CHECK_EQ(lock, DOCKCH_LOCK_FREE);
}

TEST(dockch_console_waits_for_a_reply_in_flight_then_takes_it_after_the_wait) {
    start();
    fifo.room = 5;
    rx_packet("qSupported");
    pass();
    CHECK_EQ(lock, DOCKCH_LOCK_DBG);
    CHECK(!dockch_con_enter(&lock, ticks, 10)); /* waited, then took it: the console is never left hanging on the debug core */
    CHECK_EQ(lock, DOCKCH_LOCK_CON);
    fifo.room = 4000;
    pass(); /* the reply notices the loss and waits for the console */
    CHECK_EQ(d.lock_lost, 1);
    CHECK_EQ(fifo.txn, 5);
    dockch_con_leave(&lock);
    pass(); /* the rest of the reply goes out; the host's checksum fails and it asks again */
    CHECK(fifo.txn > 40);
    CHECK_EQ(lock, DOCKCH_LOCK_FREE);
}

TEST(dockch_console_enter_is_immediate_when_the_lock_is_free) {
    start();
    CHECK(dockch_con_enter(&lock, ticks, 0));
    CHECK_EQ(lock, DOCKCH_LOCK_CON);
    dockch_con_leave(&lock);
    CHECK_EQ(lock, DOCKCH_LOCK_FREE);
    /* leave does not free a lock somebody else owns */
    lock = DOCKCH_LOCK_DBG;
    dockch_con_leave(&lock);
    CHECK_EQ(lock, DOCKCH_LOCK_DBG);
}

TEST(dockch_init_frees_a_lock_a_dead_run_left) {
    start();
    lock = DOCKCH_LOCK_DBG;
    dockch_init(&d, &io, &lock, NULL);
    CHECK_EQ(lock, DOCKCH_LOCK_FREE);
    lock = DOCKCH_LOCK_CON; /* the console's is not ours to free */
    dockch_init(&d, &io, &lock, NULL);
    CHECK_EQ(lock, DOCKCH_LOCK_CON);
}

TEST(dockch_release_gives_the_lock_back) {
    start();
    fifo.room = 5;
    rx_packet("qSupported");
    pass();
    CHECK_EQ(lock, DOCKCH_LOCK_DBG);
    dockch_release(&d);
    CHECK_EQ(lock, DOCKCH_LOCK_FREE);
    CHECK(!d.holding);
}

TEST(dockch_rx_is_bounded_per_pass) {
    start();
    fifo.room = 4000;
    for (u32 i = 0; i < 3 * DOCKCH_RX_BUDGET; i++)
        fifo.rx[fifo.rxn++] = 'x';
    pass();
    CHECK_EQ(fifo.rx_pops, DOCKCH_RX_BUDGET);
}

TEST(dockch_monitor_command_replies_in_small_o_packets_on_the_fifo) {
    struct dbg_rsp_env env = {.mbox = &mbox, .cfg = &cfg, .ring = &ring, .mon = &mon, .o_pkt_max = DOCKCH_O_PKT};

    start();
    rsp_init(&rb, rxb, sizeof rxb, txb, sizeof txb, &env);
    rx_rcmd("help");
    for (u32 i = 0; i < 100 && !strstr(txs(), "$OK#"); i++) {
        fifo.room = 4000; /* the host reads the FIFO empty */
        pass();
    }
    CHECK(strstr(txs(), "$O"));
    CHECK(strstr(txs(), "$OK#"));
    CHECK_EQ(lock, DOCKCH_LOCK_FREE);
    /* no O packet is longer than 'O' + 2 * DOCKCH_O_PKT + '$' '#' cs */
    {
        const char *p = txs();
        while ((p = strchr(p, '$'))) {
            const char *e = strchr(p, '#');
            CHECK(e && (u32)(e - p) <= 1 + 1 + 2 * DOCKCH_O_PKT);
            if (!e)
                break;
            p = e;
        }
    }
}

/* the two stubs of one monitor */
TEST(two_stubs_second_gets_busy_while_the_first_has_a_command_out) {
    start();
    fifo.room = 4000;
    mbox.main_stage = DBG_STAGE_MAINLOOP;
    a_rcmd("uefi prepare"); /* the gadget's command goes to the main core and stays pending */
    a_pump();
    CHECK_EQ(mon.owner, &ra);
    rx_rcmd("help");
    pass();
    CHECK(strstr(txs(), "$E10#")); /* the FIFO's command is refused, one monitor command at a time */
    /* a fresh client on the FIFO does not cancel the gadget's request */
    rx_packet("qSupported");
    pass();
    CHECK_EQ(mon.owner, &ra);
    CHECK(mbox.req_seq != 0 && mbox.req_cmd == DBG_CMD_UEFI_PREPARE);
    /* the main core answers: the reply goes to the stub that asked, not to the other one */
    dbg_mbox_answer(&mbox, mbox.req_seq, 0, 0, 0, "prepared");
    pass();
    for (u32 i = 0; i < 10 && !strstr(aout, "$OK#"); i++)
        a_pump();
    CHECK(strstr(aout, "$OK#"));
    CHECK(!strstr(txs(), "prepared"));
    CHECK_EQ(mon.owner, NULL);
    /* and the FIFO's stub works again */
    fifo.txn = 0;
    rx_rcmd("help");
    for (u32 i = 0; i < 100 && !strstr(txs(), "$OK#"); i++) {
        fifo.room = 4000;
        pass();
    }
    CHECK(strstr(txs(), "$OK#"));
}

TEST(two_stubs_reply_goes_back_to_the_transport_the_command_came_from) {
    start();
    fifo.room = 4000;
    mbox.main_stage = DBG_STAGE_MAINLOOP;
    rx_rcmd("uefi prepare");
    pass();
    CHECK_EQ(mon.owner, &rb);
    a_rcmd("help");
    a_pump();
    CHECK(strstr(aout, "$E10#")); /* the gadget's command is refused meanwhile */
    dbg_mbox_answer(&mbox, mbox.req_seq, 0, 0, 0, "prepared-on-fifo");
    for (u32 i = 0; i < 40 && !strstr(txs(), "$OK#"); i++)
        pass();
    CHECK(strstr(txs(), "$OK#"));
    CHECK(strstr(txs(), "$O")); /* the text is hex in O packets */
    CHECK(!strstr(aout, "$OK#"));
    CHECK_EQ(mon.owner, NULL);
}


TEST(dockch_trace_keeps_the_raw_word_and_the_count_read_before_each_pop) {
    start();
    fifo.room = 4000;
    rx_bytes("ab");
    pass();
    CHECK_EQ(shared.trace_n, 2);
    CHECK_EQ(shared.trace_raw[0], 'a' << 8 | 0xa5005a);
    CHECK_EQ(shared.trace_raw[1], 'b' << 8 | 0xa5005a);
    CHECK_EQ(shared.trace_cnt[0], 2); /* the count when 'a' was popped */
    CHECK_EQ(shared.trace_cnt[1], 1);
}

TEST(dockch_trace_is_a_ring_of_256) {
    start();
    fifo.room = 4000;
    for (int i = 0; i < 300; i++)
        fifo.rx[fifo.rxn++] = 'x';
    pass();
    CHECK_EQ(shared.trace_n, 300);
    CHECK_EQ(shared.trace_raw[299 % DOCKCH_TRACE] >> 8 & 0xff, 'x');
}

TEST(dockch_publishes_each_packet_the_stub_finished_with_its_length_checksum_verdict_and_start) {
    start();
    fifo.room = 4000;
    rx_rcmd("help");
    pass();
    CHECK_EQ(shared.pkt_seq, 1);
    CHECK_EQ(shared.pkt_ok, 1);
    CHECK_EQ(shared.pkt_len, 6 + 8);
    CHECK_STR((const char *)shared.pkt_cmd, "qRcmd,68656c70");
    /* a packet whose checksum does not hold, and one cut before its checksum (the digits of the next packet are not digits) */
    rx_bytes("$qRcmd,68656c70#00");
    pass();
    CHECK_EQ(shared.pkt_seq, 2);
    CHECK_EQ(shared.pkt_ok, 0);
    CHECK_STR((const char *)shared.pkt_cmd, "qRcmd,68656c70");
}

/* ---- the lifeline ring on the FIFO (no gadget: nk-b2/nk-b3 had no guest console on native ch-0) */
static struct dockch_con con;

static void ring_put(const char *s)
{
    for (; *s; s++)
        ring.data[ring.write_off++ % LIFELINE_LOG_DATA] = *s;
}

static void con_start(void)
{
    start();
    dockch_con_init(&con, &ring);
}

TEST(dockch_con_relays_what_the_guest_wrote_after_the_follow_point_and_nothing_before) {
    con_start();
    ring_put("[uptime 1] el2 line, already on the FIFO\n");
    dockch_con_follow(&con); /* the main core is still in EL2: the cursor rides the head */
    ring_put("[1970-01-01 00:01:37] OpenBoot UEFI\n");
    fifo.room = 4000;
    dockch_con_pass(&con, &d);
    fifo.tx[fifo.txn] = 0;
    CHECK_STR((const char *)fifo.tx, "[1970-01-01 00:01:37] OpenBoot UEFI\n");
    CHECK_EQ(lock, DOCKCH_LOCK_FREE); /* the lock is given back after the burst */
    dockch_con_pass(&con, &d);
    CHECK_EQ(fifo.txn, 36);        /* nothing new: nothing sent */
}

TEST(dockch_con_takes_a_bounded_run_a_pass_and_never_more_than_the_room) {
    con_start();
    for (int i = 0; i < 40; i++)
        ring_put("0123456789abcdef0123456789abcdef\n");
    fifo.room = 10;
    dockch_con_pass(&con, &d);
    CHECK_EQ(fifo.txn, 10);
    fifo.room = 4000;
    dockch_con_pass(&con, &d);
    CHECK_EQ(fifo.txn, 10 + DOCKCH_CON_RUN);
    for (int i = 0; i < 100; i++)
        dockch_con_pass(&con, &d);
    CHECK_EQ(fifo.txn, 40 * 33);
    CHECK_MEM(fifo.tx + 33, "0123456789abcdef0123456789abcdef\n", 33);
}

TEST(dockch_con_waits_while_the_console_or_a_reply_holds_the_lock) {
    con_start();
    ring_put("edk2 line\n");
    fifo.room = 4000;
    lock = DOCKCH_LOCK_CON; /* the main core's printf is writing */
    dockch_con_pass(&con, &d);
    CHECK_EQ(fifo.txn, 0);
    CHECK_EQ(lock, DOCKCH_LOCK_CON); /* not touched */
    lock = DOCKCH_LOCK_FREE;
    dockch_con_pass(&con, &d);
    CHECK_EQ(fifo.txn, 10);
    CHECK_EQ(lock, DOCKCH_LOCK_FREE);
}

TEST(dockch_con_says_when_the_writer_lapped_it_and_when_the_ring_was_reset) {
    con_start();
    ring_put("old\n");
    dockch_con_follow(&con);
    for (u32 i = 0; i < LIFELINE_LOG_DATA / 8; i++)
        ring_put("lap line abcde\n");
    fifo.room = 4000;
    dockch_con_pass(&con, &d);
    fifo.tx[fifo.txn] = 0;
    CHECK(strstr((const char *)fifo.tx, "[dbg] lost ") != NULL);
    CHECK_EQ(con.marks, 1);
    u32 n = fifo.txn;
    ring.write_off = 3; /* a reset ring: the count went back */
    dockch_con_pass(&con, &d);
    fifo.tx[fifo.txn] = 0;
    CHECK(strstr((const char *)fifo.tx + n, "[dbg] log reset\n") != NULL);
    CHECK_EQ(con.marks, 2);
}

TEST(dockch_con_with_no_ring_does_nothing) {
    start();
    dockch_con_init(&con, NULL);
    fifo.room = 4000;
    dockch_con_follow(&con);
    dockch_con_pass(&con, &d);
    CHECK_EQ(fifo.txn, 0);
}
