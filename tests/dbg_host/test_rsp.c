// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dbg_rsp.c: framing, queries, target.xml and DRAM-only guarded memory (spec 5.8, DC-12, DC-13).
 * The stub is driven through its byte interface: rsp_feed, rsp_tick and rsp_drain. */
#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "fake_mem.h"
#include "dbg/dbg_mon.h"
#include "dbg/dbg_region.h"
#include "dbg/dbg_rsp.h"
#include "dbg/dbg_util.h"

#define RING_BASE 0x10023500000ULL
#define RING_SIZE 0x10000

static lifeline_log_t ring;
static struct dbg_mbox mbox;
static struct dbg_cfg cfg;
static u8 rxbuf[0x10000], txbuf[0x20000];
static struct dbg_rsp r;
static struct dbg_mon mon;
static struct dbg_stall stall;

static char out[0x40000], reply[0x40000], pay[0x40000];
static u32 outlen;
static u64 trace_start;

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
    cfg.dram[0] = (struct dbg_dram_range){RING_BASE, RING_SIZE};
    cfg.n_dram = 1;
    fake_mem_set_serror(false);
    fake_mem_civac_clear();
    fake_mem_cvac_clear();
    fake_mem_ivau_clear();
    outlen = 0;
    trace_start = dbg_trace_ring()->write_off;
    stall = (struct dbg_stall){.hb_changed_at = fake_now};
    mon_init(&mon, &(struct dbg_mon_env){.mbox = &mbox, .ring = &ring, .stall = &stall, .mbox_timeout_ms = 5000});
    rsp_init(&r, rxbuf, sizeof rxbuf, txbuf, sizeof txbuf,
             &(struct dbg_rsp_env){.mbox = &mbox, .cfg = &cfg, .ring = &ring, .mon = &mon});
}

/* One round of the transport's loop: run a waiting packet, take the output. */
static u32 pump(void)
{
    u32 n;

    rsp_tick(&r, fake_now);
    n = rsp_drain(&r, (u8 *)out + outlen, sizeof out - 1 - outlen);
    outlen += n;
    return n;
}

static void feedn(const u8 *p, u32 n)
{
    u32 off = 0;

    while (off < n) {
        off += rsp_feed(&r, p + off, n - off, fake_now);
        if (off < n)
            pump();
    }
}

static void feed(const char *s)
{
    feedn((const u8 *)s, strlen(s));
}

/* Everything the stub sent since the last drain(). */
static const char *drain(void)
{
    while (pump())
        ;
    out[outlen] = 0;
    memcpy(reply, out, outlen + 1);
    outlen = 0;
    return reply;
}

static u32 frame(const u8 *body, u32 n, u8 *pkt)
{
    u8 sum = 0;

    pkt[0] = '$';
    for (u32 i = 0; i < n; i++)
        sum += pkt[1 + i] = body[i];
    return 1 + n + sprintf((char *)pkt + 1 + n, "#%02x", sum);
}

static u8 pkt[0x20000];

static const char *reqn(const u8 *body, u32 n)
{
    feedn(pkt, frame(body, n, pkt));
    return drain();
}

static const char *req(const char *body)
{
    return reqn((const u8 *)body, strlen(body));
}

/* The payload of a reply, whose ack and checksum are checked and stripped. */
static const char *payload(const char *rep)
{
    const char *end;
    u8 sum = 0;
    unsigned cs;

    if (*rep == '+' || *rep == '-')
        rep++;
    if (*rep != '$')
        return rep;
    rep++;
    end = strrchr(rep, '#');
    for (const char *p = rep; p < end; p++)
        sum += *p;
    CHECK(sscanf(end + 1, "%2x", &cs) == 1 && cs == sum);
    memcpy(pay, rep, end - rep);
    pay[end - rep] = 0;
    return pay;
}

/* the trace lines written since start() */
static const char *trace(void)
{
    static char log[4096];
    u64 c = trace_start;

    memset(log, 0, sizeof log);
    dbg_ring_read(dbg_trace_ring(), &c, log, sizeof log - 1);
    return log;
}

TEST(rsp_ack_and_checksum) {
    start();
    feed("$qSupported#37");
    CHECK_STR(drain(), "+$PacketSize=10000;QStartNoAckMode+;qXfer:features:read+#12");
}

TEST(rsp_bad_checksum_nak) {
    start();
    feed("$g#00");
    CHECK_STR(drain(), "-");
}

TEST(rsp_minus_resends_max_3) {
    char first[64];
    int resent = 0;

    start();
    feed("$?#3f");
    strcpy(first, drain() + 1); /* without the ack */
    for (int i = 0; i < 4; i++) {
        feed("-");
        const char *d = drain();

        if (*d) {
            resent++;
            CHECK_STR(d, first);
        }
    }
    CHECK_EQ(resent, 3);
}

TEST(rsp_noack_mode) {
    start();
    feed("$QStartNoAckMode#b0");
    CHECK_STR(drain(), "+$OK#9a");
    feed("$?#3f");
    CHECK(drain()[0] == '$');
    feed("$g#00");
    CHECK_STR(drain(), "");
    feed("-");
    CHECK_STR(drain(), "");
}

TEST(rsp_dollar_restarts_a_packet) {
    start();
    feed("$m10$qC#b4");
    CHECK_STR(drain(), "+$QC1#c5");
}

TEST(rsp_reset_is_a_new_session) {
    start();
    feed("$QStartNoAckMode#b0");
    drain();
    feed("\x03$qC#b4"); /* an interrupt, and a reply nobody took */
    rsp_reset(&r);
    CHECK(!r.interrupt_pending);
    CHECK_STR(drain(), "");
    feed("$qC#b4");
    CHECK_STR(drain(), "+$QC1#c5");
}

TEST(rsp_ctrl_c_outside_packet_sets_interrupt) {
    start();
    feed("$?#3f"); /* the reply is not taken: the stub is busy */
    feed("\x03");
    CHECK(r.interrupt_pending);
}

TEST(rsp_target_xml_odd_chunks) {
    static char xml[0x4000];
    const char *p;
    u32 off = 0, regs = 0;
    char q[80];

    start();
    p = payload(req("qXfer:features:read:target.xml:7,13"));
    CHECK(p[0] == 'm');
    CHECK_EQ(strlen(p + 1), 0x13);
    do {
        snprintf(q, sizeof q, "qXfer:features:read:target.xml:%x,13", off);
        p = payload(req(q));
        CHECK(p[0] == 'm' || p[0] == 'l');
        strcpy(xml + off, p + 1);
        off += strlen(p + 1);
    } while (p[0] == 'm');
    CHECK(strstr(xml, "<architecture>aarch64</architecture>") != NULL);
    CHECK(strstr(xml, "name=\"org.gnu.gdb.aarch64.core\"") != NULL);
    CHECK(strstr(xml, "name=\"org.openboot.fault\"") != NULL);
    CHECK(strstr(xml, "name=\"cpsr\" bitsize=\"32\" regnum=\"33\"") != NULL);
    for (p = xml; (p = strstr(p, "regnum=\"")) != NULL; p++)
        regs++;
    CHECK_EQ(regs, 38);
    CHECK(strstr(xml, "regnum=\"37\"") != NULL);
    CHECK(strpbrk(xml, "#$}*") == NULL); /* sent unescaped */
    CHECK_STR(payload(req("qXfer:features:read:target.xml:ffff,13")), "l");
}

TEST(rsp_g_size_600_hex) {
    const char *p;

    start();
    mbox.main_ctx.pc = 0x1000; /* kind is still NONE */
    p = payload(req("g"));
    CHECK_EQ(strlen(p), 600);
    CHECK_EQ(strspn(p, "0"), 600);
}

TEST(rsp_g_register_order) {
    const char *p;

    start();
    mbox.main_ctx.kind = DBG_CTX_CHECKPOINT;
    mbox.main_ctx.x[0] = 0x0807060504030201ULL;
    mbox.main_ctx.x[30] = 0x1122334455667788ULL;
    mbox.main_ctx.sp = 0xa1;
    mbox.main_ctx.pc = 0xa2;
    mbox.main_ctx.cpsr = 0x12345678;
    mbox.main_ctx.esr = 0xb1;
    mbox.main_ctx.far = 0xb2;
    mbox.main_ctx.elr = 0xb3;
    mbox.main_ctx.spsr = 0xb4;
    p = payload(req("g"));
    CHECK_MEM(p, "0102030405060708", 16);
    CHECK_MEM(p + 30 * 16, "8877665544332211", 16);
    CHECK_MEM(p + 31 * 16, "a100000000000000", 16);
    CHECK_MEM(p + 32 * 16, "a200000000000000", 16);
    CHECK_MEM(p + 33 * 16, "78563412", 8); /* cpsr is 32 bit */
    CHECK_MEM(p + 33 * 16 + 8, "b100000000000000b200000000000000b300000000000000b400000000000000", 64);
    CHECK_STR(payload(req("p21")), "78563412");
    CHECK_STR(payload(req("p26")), "E01");
}

TEST(rsp_p_pc) {
    start();
    mbox.main_ctx.pc = 0x1000;
    mbox.main_ctx.kind = DBG_CTX_CHECKPOINT;
    CHECK_STR(payload(req("p20")), "0010000000000000");
}

TEST(rsp_G_P_E01) {
    start();
    CHECK_STR(payload(req("G00")), "E01");
    CHECK_STR(payload(req("P20=00")), "E01");
}

TEST(rsp_m_dram_read) {
    start();
    CHECK_STR(payload(req("m10023500000,8")), "475544314c4c424f");
    CHECK(fake_mem_civac_covers((void *)RING_BASE, 8));
}

TEST(rsp_m_fault_E14) {
    start();
    fake_mem_fault(RING_BASE + 0x8000, 8);
    CHECK_STR(payload(req("m10023508000,8")), "E14");
}

TEST(rsp_civac_inside_guard) {
    start();
    fake_mem_fault(RING_BASE + 0x8200, 8); /* the second 128-byte chunk of the read below faults */
    CHECK_STR(payload(req("m10023508180,100")), "E14");
    CHECK(fake_mem_civac_covers((void *)(RING_BASE + 0x8180), 128));
    CHECK(!fake_mem_civac_covers((void *)(RING_BASE + 0x8200), 1)); /* no cache op on the bad line */
}

TEST(rsp_read_dbg_region_is_fault) {
    static u8 below[0x100];
    u64 ok, after = DBG_REGION_BASE + DBG_REGION_SIZE;

    start();
    fake_mem_map(DBG_REGION_BASE - sizeof below, below, sizeof below);
    memset(below, 0xab, sizeof below);
    dbg_dram_set(&cfg, DBG_REGION_BASE - 0x100000, after + 0x100000); /* DRAM with our carveout inside */
    CHECK_STR(payload(req("m10023000000,8")), "E01");
    CHECK_STR(payload(req("m1002303fff8,8")), "E01");
    CHECK_STR(payload(req("m10022fffffc,8")), "abababab"); /* cut where the carveout starts */
    CHECK(dbg_dram_clamp(&cfg, after, 8, &ok) && ok == 8);
}

TEST(rsp_read_fbshot_window_only_in_dbg_region) {
    static u8 win[0x100];
    const u64 at = DBG_REGION_BASE + DBG_FBSHOT_OFF;
    char q[32];
    u64 ok;

    start();
    fake_mem_map(at, win, sizeof win);
    memcpy(win, "\x12\x34\x56\x78", 4);
    dbg_dram_set(&cfg, DBG_REGION_BASE - 0x100000, DBG_REGION_BASE + DBG_REGION_SIZE + 0x100000);
    snprintf(q, sizeof q, "m%llx,4", (unsigned long long)at);
    CHECK_STR(payload(req(q)), "12345678");
    CHECK_STR(payload(req("m1002303fff8,8")), "E01");
    CHECK(!dbg_dram_clamp(&cfg, at, 4, &ok)); /* only reads see the window */
}

TEST(rsp_m_outside_dram_E01) {
    start();
    CHECK_STR(payload(req("m8,8")), "E01");
}

TEST(rsp_read_clamped_at_range_end) {
    start();
    CHECK_EQ(strlen(payload(req("m1002350fffc,10"))), 8);
}

TEST(rsp_read_capped_at_packet_size) {
    start();
    CHECK_EQ(strlen(payload(req("m10023500000,ffffffffffffffff"))), 0x10000);
}

TEST(rsp_x_binary_escapes) {
    start();
    memcpy(ring.data, "\x23\x24\x7d\x2a", 4);
    CHECK_STR(payload(req("x10023500040,4")), "}\x03}\x04}]}\x0a");
}

TEST(rsp_X_write_cleans_cache) {
    static const u8 data[] = {0xde, 0xad, 0x23, 0x7d};
    u8 body[64];
    u32 n = sprintf((char *)body, "X10023501000,4:");

    start();
    memcpy(body + n, "\xde\xad\x7d\x03\x7d\x5d", 6);
    CHECK_STR(payload(reqn(body, n + 6)), "OK");
    CHECK_MEM((u8 *)&ring + 0x1000, data, 4);
    CHECK(fake_mem_cvac_covers((void *)(RING_BASE + 0x1000), 4));
    CHECK(fake_mem_ivau_covers((void *)(RING_BASE + 0x1000), 4));
}

TEST(rsp_X_payload_with_0x03_is_data) {
    static const u8 data[] = {0x03, 0x23, 0x24, 0x2a, 0x7d};
    u8 body[64];
    u32 n = sprintf((char *)body, "X10023501100,5:");

    start();
    memcpy(body + n, "\x03\x7d\x03\x7d\x04\x7d\x0a\x7d\x5d", 9);
    CHECK_STR(payload(reqn(body, n + 9)), "OK");
    CHECK_MEM((u8 *)&ring + 0x1100, data, 5);
    CHECK(!r.interrupt_pending);
}

TEST(rsp_M_hex_write) {
    start();
    CHECK_STR(payload(req("M10023501200,2:beef")), "OK");
    CHECK_MEM((u8 *)&ring + 0x1200, "\xbe\xef", 2);
    CHECK(fake_mem_cvac_covers((void *)(RING_BASE + 0x1200), 2));
    CHECK(fake_mem_ivau_covers((void *)(RING_BASE + 0x1200), 2));
}

TEST(rsp_write_outside_or_malformed_E01) {
    start();
    CHECK_STR(payload(req("X8,1:a")), "E01");
    CHECK_STR(payload(req("M1002350fffe,4:00000000")), "E01"); /* runs past the range end */
    CHECK_STR(payload(req("M10023501300,2:be")), "E01");
    CHECK_STR(payload(req("X10023501300,2:a")), "E01");
    CHECK_STR(payload(req("M10023501300,1:zz")), "E01");
    CHECK_EQ(*((u8 *)&ring + 0xfffe), 0);
    CHECK_EQ(*((u8 *)&ring + 0x1300), 0);
    CHECK(!fake_mem_cvac_covers((void *)(RING_BASE + 0x1300), 1));
}

TEST(rsp_write_that_straddles_the_exec_pool_is_E01) {
    start();
    mbox.exec_pool = RING_BASE + 0x2000;
    mbox.exec_pool_size = 0x100;
    CHECK_STR(payload(req("M100235020fe,4:deadbeef")), "E01"); /* runs past the pool's end */
    CHECK_STR(payload(req("M10023501ffe,4:deadbeef")), "E01"); /* starts below it and runs in */
    CHECK_EQ(*((u8 *)&ring + 0x20fe), 0);
    CHECK_EQ(*((u8 *)&ring + 0x1ffe), 0);
    CHECK_STR(payload(req("M100235020fc,4:deadbeef")), "OK"); /* the last word of the pool */
    CHECK_STR(payload(req("M10023501ffc,4:deadbeef")), "OK"); /* the word below it */
    CHECK_STR(payload(req("M10023502100,4:deadbeef")), "OK"); /* the word above it */
    mbox.exec_pool = 0;
    mbox.exec_pool_size = 0;
}

TEST(rsp_write_fault_E14) {
    start();
    fake_mem_fault(RING_BASE + 0x8100, 8);
    CHECK_STR(payload(req("M10023508100,2:beef")), "E14");
    CHECK(!fake_mem_cvac_covers((void *)(RING_BASE + 0x8100), 2));
}

TEST(rsp_split_at_every_byte_boundary) {
    static u8 stream[128];
    static char want[256];
    u32 n = frame((const u8 *)"m10023500000,8", 14, stream);

    n += frame((const u8 *)"qC", 2, stream + n);
    start();
    feedn(stream, n);
    strcpy(want, drain());
    CHECK(strstr(want, "+$475544314c4c424f#") != NULL);
    CHECK(strstr(want, "+$QC1#c5") != NULL);
    for (u32 k = 0; k <= n; k++) {
        start();
        feedn(stream, k);
        feedn(stream + k, n - k);
        CHECK_STR(drain(), want);
    }
}

TEST(rsp_feed_stops_after_a_waiting_packet) {
    static const u8 three[] = "$qC#b4$qC#b4$qC#b4";
    u32 n;

    start();
    n = rsp_feed(&r, three, sizeof three - 1, fake_now);
    CHECK_EQ(n, 12); /* the second packet waits for the first reply to drain */
    feedn(three + n, sizeof three - 1 - n);
    CHECK_STR(drain(), "+$QC1#c5+$QC1#c5+$QC1#c5");
}

TEST(rsp_probes_ok) {
    start();
    CHECK_STR(payload(req("x0,0")), "OK");
    CHECK_STR(payload(req("X0,0:")), "OK");
}

TEST(rsp_queries) {
    start();
    CHECK_STR(payload(req("qfThreadInfo")), "m1");
    CHECK_STR(payload(req("qsThreadInfo")), "l");
    CHECK_STR(payload(req("qC")), "QC1");
    CHECK_STR(payload(req("Hg0")), "OK");
    CHECK_STR(payload(req("Hc-1")), "OK");
    CHECK_STR(payload(req("qAttached")), "1");
    CHECK_STR(payload(req("vCont?")), "");
    CHECK_STR(payload(req("s")), "E01");
    CHECK_STR(payload(req("Z0,1000,4")), "");
    CHECK_STR(payload(req("nonsense")), "");
}

TEST(rsp_qhostinfo_triple) {
    start();
    CHECK(strstr(payload(req("qHostInfo")), "triple:616172636836342d756e6b6e6f776e2d6e6f6e65;ptrsize:8;endian:little;") != NULL);
    CHECK(strncmp(payload(req("qProcessInfo")), "pid:1;triple:6161726368", 23) == 0);
}

TEST(rsp_qoffsets_slide) {
    start();
    cfg.image_base = 0x10000100000ULL;
    CHECK_STR(payload(req("qOffsets")), "Text=10000100000;Data=10000100000;Bss=10000100000");
}

TEST(rsp_question_T05_T0b) {
    start();
    CHECK_STR(payload(req("?")), "T05thread:1;");
    mbox.main_ctx.kind = DBG_CTX_FAULT;
    CHECK_STR(payload(req("?")), "T0bthread:1;");
}

TEST(rsp_oversize_packet_E01) {
    static u8 big[0x10000];

    start();
    memset(big, 'A', sizeof big);
    CHECK_STR(payload(reqn(big, sizeof big - 1)), ""); /* the longest that fits, with its NUL */
    CHECK_STR(payload(reqn(big, sizeof big)), "E01");
    CHECK_STR(payload(req("qC")), "QC1");
}

TEST(rsp_serror_traced_once) {
    static const char line[] = "SError pending, machine state uncertain";
    const char *t;

    start();
    req("m10023500000,8");
    CHECK(strstr(trace(), line) == NULL);
    fake_mem_set_serror(true);
    req("m10023500000,8");
    req("m10023500000,8");
    t = strstr(trace(), line);
    CHECK(t != NULL);
    CHECK(strstr(t + 1, line) == NULL);
}

/* qRcmd of a monitor command that goes to the main core: acknowledged, then pending until the main core answers */
static const char *rcmd(const char *cmd)
{
    char body[128] = "qRcmd,";
    u32 n = strlen(body);

    for (; *cmd; cmd++)
        n += snprintf(body + n, sizeof body - n, "%02x", (u8)*cmd);
    return req(body);
}

TEST(rsp_packet_while_a_command_is_pending_gets_busy_E10) {
    start();
    mbox.main_stage = DBG_STAGE_MAINLOOP;
    CHECK_STR(rcmd("uefi prepare"), "+");
    CHECK(strstr(req("?"), "$E10#"));
    CHECK(strstr(req("qRcmd,68656c70"), "$E10#")); /* `help`, a local command, is not served either */
    /* the main core answers: the pending command's reply still comes */
    dbg_mbox_answer(&mbox, mbox.req_seq, 0, 0, 0, "prepared");
    pump();
    CHECK(strstr(drain(), "$OK#"));
    CHECK(strstr(req("?"), "$T05")); /* idle again */
}

TEST(rsp_qsupported_leaves_no_ack_mode) {
    start();
    CHECK(strstr(req("QStartNoAckMode"), "$OK#"));
    CHECK(req("?")[0] == '$'); /* no ack in this mode */
    CHECK(req("qSupported:multiprocess+")[0] == '+'); /* a fresh client's handshake is acknowledged again */
    CHECK(req("?")[0] == '+');
}

TEST(rsp_qsupported_ends_a_pending_command_and_withdraws_it) {
    struct dbg_mbox_req rq;
    u32 served = 0;

    start();
    mbox.main_stage = DBG_STAGE_MAINLOOP;
    CHECK_STR(rcmd("uefi launch"), "+");
    CHECK(strstr(req("qSupported"), "PacketSize"));
    CHECK(strstr(req("?"), "$T05")); /* not busy any more */
    CHECK(dbg_mbox_take(&mbox, &served, &rq)); /* the abandoned request is still in the mailbox, as a no-op */
    CHECK_EQ(rq.cmd, DBG_CMD_NONE);
}
