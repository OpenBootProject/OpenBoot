// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dbg_dwc3.c's bulk endpoints, bus events and watchdog against the fake DWC3, which plays the host. */
#include <string.h>
#include "dbg_test.h"
#include "fake_dwc3.h"
#include "fake_mem.h"
#include "dbg/dbg_dwc3.h"
#include "dbg/dbg_region.h"

#define MS 1000 /* fake_now ticks per millisecond */
#define OUT_EP 0x01
#define IN_EP  0x81
#define PUSH_EP 0x82
#define IN_SLOTS (dbg_cfgpage_default.tun.in_queue)

static struct dbg_dwc3 d;
static struct dbg_dwc3_cfg cfg;
static u8 dma[DBG_DMA_SIZE] __attribute__((aligned(0x4000)));
static u8 b[64];
static u8 big[DWC3_IN_MAX_LEN];
static u8 sink[2 * DWC3_IN_MAX_LEN];
static int (*toggle)(struct dbg_dwc3 *, u32);

/* A control request from the host with the reply in b: its length, or -1 if the driver stalled. */
static int req(u8 type, u8 request, u16 value, u16 index, u16 length)
{
    u8 s[8] = {type, request, value, value >> 8, index, index >> 8, length, length >> 8};

    return fake_dwc3_setup(s, b, sizeof b);
}

static int hook_calls;
static bool hook_configured;

static void hook(void *ctx, bool configured)
{
    hook_calls++;
    hook_configured = configured;
}

static u32 rx_calls, rx_len;
static bool rx_short;

static void rx_last(void *ctx, const u8 *data, u32 len, bool short_pkt)
{
    rx_calls++;
    rx_len = len;
    rx_short = short_pkt;
}

/* A driver the host has enumerated, up to SET_CONFIGURATION(1) if configured; empty command log. */
static void start(bool configured)
{
    cfg = (struct dbg_dwc3_cfg){
        .regs = FAKE_DWC3_BASE,
        .iova_base = DBG_IOVA_BASE_DEFAULT,
        .dma = dma,
        .dma_size = sizeof dma,
        .tun = &dbg_cfgpage_default.tun,
        .toggle_reset = toggle,
    };
    fake_dwc3_reset(dma, cfg.iova_base, cfg.dma_size);
    CHECK_EQ(dwc3_init(&d, &cfg, 0), 0);
    fake_dwc3_attach(&d);
    rx_calls = rx_len = 0;
    if (configured) {
        CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
        CHECK(dwc3_configured(&d));
    }
    fdw.ncmd = 0;
}

static void setup(void)
{
    start(true);
}

/* EP0 is back at SETUP with the SETUP TRB armed. */
static void check_idle(void)
{
    CHECK_EQ(d.ep0_state, EP0_SETUP);
    CHECK_EQ(fake_dwc3_armed(0x00), 1);
}

static int count_cmd(int ep, u32 cmd)
{
    int n = 0;

    for (int i = 0; i < fdw.ncmd; i++)
        n += (ep < 0 || fdw.cmdlog[i][0] == (u32)ep) && (fdw.cmdlog[i][1] & 0xf) == cmd;
    return n;
}

/* The command words issued on ep since the log was cleared, without CMDACT. */
static u32 ep_cmds(u32 ep, u32 *out)
{
    u32 n = 0;

    for (int i = 0; i < fdw.ncmd; i++)
        if (fdw.cmdlog[i][0] == ep)
            out[n++] = fdw.cmdlog[i][1] & ~DWC3_DEPCMD_CMDACT;
    return n;
}

/* The host stopped reading: every IN slot is queued, with 0xaa. */
static void fill_in_queue(void)
{
    memset(big, 0xaa, 100);
    for (u32 i = 0; i < IN_SLOTS; i++)
        CHECK_EQ(dwc3_in_submit(&d, big, 100), 0);
    CHECK_EQ(dwc3_in_free(&d), 0);
}

/* In a new session the host gets what it sends and nothing from the one before, and the queue
 * empties. */
static void check_new_session_in(void)
{
    u8 want[100];
    u32 zlps;

    memset(want, 0x55, sizeof want);
    CHECK_EQ(dwc3_in_submit(&d, want, sizeof want), 0);
    CHECK_EQ(fake_dwc3_host_in(IN_EP, sink, sizeof sink, &zlps), sizeof want);
    CHECK_MEM(sink, want, sizeof want);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(dwc3_in_free(&d), IN_SLOTS);
}

static u64 wd_period(void)
{
    return (u64)cfg.tun->wd_period_ms * MS;
}

static u32 crc32_update(u32 crc, const u8 *p, u32 n)
{
    static u32 tab[256];

    if (!tab[255])
        for (u32 i = 0; i < 256; i++) {
            u32 c = i;

            for (int k = 0; k < 8; k++)
                c = c & 1 ? 0xedb88320 ^ c >> 1 : c >> 1;
            tab[i] = c;
        }
    while (n--)
        crc = tab[(crc ^ *p++) & 0xff] ^ crc >> 8;
    return crc;
}

static u64 rnd(u64 *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return *s;
}

struct crc_rx {
    u32 crc, bad_short;
    u64 bytes;
};

static void rx_crc(void *ctx, const u8 *data, u32 len, bool short_pkt)
{
    struct crc_rx *r = ctx;

    r->crc = crc32_update(r->crc, data, len);
    r->bytes += len;
    r->bad_short += short_pkt != (len < d.tun->out_trb_size);
}

TEST(out_ring_never_below_two_random_1e5) {
    static u8 pool[2 * DWC3_IN_MAX_LEN];
    struct crc_rx r = {~0u, 0, 0};
    u32 sent_crc = ~0u, host_short = 0, low_polls = 0;
    u64 rng = 1, sent_bytes = 0;

    setup();
    dwc3_set_rx(&d, rx_crc, &r);
    for (u32 i = 0; i < sizeof pool; i++)
        pool[i] = rnd(&rng) >> 24;
    for (u32 done = 0; done < 100000;) {
        u32 gap = 1 + rnd(&rng) % 6; /* transfers between two polls */

        for (u32 i = 0; i < gap && done < 100000; i++, done++) {
            u32 len = 1 + rnd(&rng) % 16384, off = rnd(&rng) % 16384;

            host_short += fake_dwc3_host_out(OUT_EP, pool + off, len) != len;
            sent_crc = crc32_update(sent_crc, pool + off, len);
            sent_bytes += len;
        }
        fake_dwc3_drive(&d, 1);
        low_polls += fake_dwc3_armed(OUT_EP) < 2;
    }
    CHECK_EQ(host_short, 0);
    CHECK_EQ(low_polls, 0);
    CHECK_EQ(r.bytes, sent_bytes);
    CHECK_EQ(r.crc, sent_crc);
    CHECK_EQ(r.bad_short, 0);
    CHECK_EQ(d.stats.unhandled, 0);
}

TEST(out_completion_rearms_same_poll) {
    setup();
    dwc3_set_rx(&d, rx_last, NULL);
    CHECK_EQ(fake_dwc3_host_out(OUT_EP, big, 100), 100);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(fake_dwc3_armed(OUT_EP), 8);
    CHECK_EQ(rx_calls, 1);
    CHECK_EQ(rx_len, 100);
    CHECK(rx_short);
}

TEST(zlp_exactly_on_mps_multiple) {
    u32 lens[] = {512, 1024, 16384}, nz[] = {1, 511, 513, 1000}, zlps;

    setup();
    for (u32 i = 0; i < 3; i++) {
        CHECK_EQ(dwc3_in_submit(&d, big, lens[i]), 0);
        CHECK_EQ(fake_dwc3_host_in(IN_EP, sink, sizeof sink, &zlps), lens[i]);
        CHECK_EQ(zlps, 1);
        fake_dwc3_drive(&d, 1);
    }
    for (u32 i = 0; i < 4; i++) {
        CHECK_EQ(dwc3_in_submit(&d, big, nz[i]), 0);
        CHECK_EQ(fake_dwc3_host_in(IN_EP, sink, sizeof sink, &zlps), nz[i]);
        CHECK_EQ(zlps, 0);
        fake_dwc3_drive(&d, 1);
    }
    CHECK_EQ(dwc3_in_free(&d), IN_SLOTS);
}

TEST(no_zlp_storm) {
    u32 zlps, total_zlps = 0, total = 0;

    setup();
    for (u32 i = 0; i < 100; i++) {
        CHECK_EQ(dwc3_in_submit(&d, big, 1000), 0);
        total += fake_dwc3_host_in(IN_EP, sink, sizeof sink, &zlps);
        total_zlps += zlps;
        fake_dwc3_drive(&d, 1);
    }
    CHECK_EQ(total_zlps, 0);
    CHECK_EQ(total, 100000);
}

TEST(stall_recovery_order) {
    u32 cmds[8], n, rsc;
    u32 zlps;

    setup();
    memset(big, 0x5a, 100);
    CHECK_EQ(dwc3_in_submit(&d, big, 100), 0);
    CHECK_EQ(dwc3_in_submit(&d, big, 100), 0);
    rsc = d.ep[3].rsc_idx;
    d.ep[3].ring[0].size = 7; /* the hardware left a TRB half used: the recovery writes it again */
    fdw.ncmd = 0;
    CHECK_EQ(req(0x02, 1, 0, 0x81, 0), 0); /* CLEAR_FEATURE(ENDPOINT_HALT) on 0x81 */
    n = ep_cmds(3, cmds);
    CHECK_EQ(n, 3);
    CHECK_EQ(cmds[0], DWC3_DEPCMD_ENDTRANSFER | DWC3_DEPCMD_HIPRI_FORCERM | DWC3_DEPCMD_PARAM(rsc));
    CHECK_EQ(cmds[1], DWC3_DEPCMD_CLEARSTALL);
    CHECK_EQ(cmds[2], DWC3_DEPCMD_STARTTRANSFER);
    CHECK_EQ(fdw.startxfer_unowned, 0);
    CHECK_EQ(d.ep[3].ring[0].size, 100);
    CHECK_EQ(d.ep[3].n_recover, 1);
    CHECK_EQ(fake_dwc3_host_in(IN_EP, sink, sizeof sink, &zlps), 200);
    CHECK_MEM(sink, big, 100);
}

TEST(startxfer_failure_not_stuck) {
    u32 zlps;

    setup();
    fdw.startxfer_fail = true;
    CHECK_EQ(dwc3_in_submit(&d, big, 64), 0);
    fake_dwc3_drive(&d, 1);
    CHECK(!d.ep[3].started);
    fdw.startxfer_fail = false;
    fake_now += wd_period();
    dwc3_watchdog(&d, fake_now);
    CHECK(d.ep[3].started);
    CHECK_EQ(fake_dwc3_host_in(IN_EP, sink, sizeof sink, &zlps), 64);
}

TEST(push_startxfer_failure_retried_by_watchdog) {
    u32 zlps;

    setup();
    fdw.startxfer_fail = true;
    CHECK_EQ(dwc3_push_submit(&d, big, 64), 0);
    CHECK(!d.ep[5].started);
    fdw.startxfer_fail = false;
    fake_now += wd_period();
    dwc3_watchdog(&d, fake_now);
    CHECK(d.ep[5].started);
    CHECK_EQ(fake_dwc3_host_in(PUSH_EP, sink, sizeof sink, &zlps), 64);
}

TEST(unhandled_event_counted_not_stalled) {
    setup();
    fake_dwc3_push_event(7 << 1 | DWC3_DEPEVT_XFERCOMPLETE << 6);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(d.stats.unhandled, 1);
    CHECK_EQ(count_cmd(-1, DWC3_DEPCMD_SETSTALL), 0);
}

TEST(bus_reset_mid_transfer_recovers) {
    u32 resets;

    setup();
    resets = d.stats.resets; /* enumeration was one reset already */
    CHECK_EQ(req(0x00, 5, 5, 0, 0), 0);
    CHECK_EQ((fdw.regs[DWC3_DCFG / 4] & DWC3_DCFG_DEVADDR_MASK) >> 3, 5);
    dwc3_set_config_hook(&d, hook, NULL);
    hook_calls = 0;
    fill_in_queue();
    CHECK_EQ(fake_dwc3_armed(IN_EP), IN_SLOTS);

    fake_dwc3_bus_reset();
    fake_dwc3_drive(&d, 1);
    CHECK(!dwc3_configured(&d));
    CHECK_EQ(fdw.regs[DWC3_DCFG / 4] & DWC3_DCFG_DEVADDR_MASK, 0);
    CHECK_EQ(hook_calls, 1);
    CHECK(!hook_configured);
    CHECK_EQ(d.stats.resets, resets + 1);
    CHECK_EQ(fake_dwc3_armed(IN_EP), 0);
    CHECK_EQ(fake_dwc3_armed(OUT_EP), 0);
    CHECK_EQ(dwc3_in_submit(&d, big, 4), DWC3_ENOTCONN);
    check_idle();

    CHECK_EQ(req(0x00, 5, 5, 0, 0), 0);
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    CHECK_EQ(fake_dwc3_armed(OUT_EP), 8);
    CHECK_EQ(dwc3_in_free(&d), IN_SLOTS);
    check_new_session_in();
}

TEST(disconnect_reconnect) {
    setup();
    CHECK_EQ(req(0x00, 5, 5, 0, 0), 0);
    dwc3_set_config_hook(&d, hook, NULL);
    hook_calls = 0;
    fill_in_queue();

    fake_dwc3_disconnect();
    fake_dwc3_drive(&d, 1);
    CHECK(!dwc3_configured(&d));
    CHECK_EQ(fdw.regs[DWC3_DCFG / 4] & DWC3_DCFG_DEVADDR_MASK, 0);
    CHECK_EQ(hook_calls, 1);
    CHECK(!hook_configured);
    CHECK_EQ(d.stats.disconnects, 1);
    CHECK_EQ(dwc3_in_submit(&d, big, 4), DWC3_ENOTCONN);
    check_idle();

    fake_dwc3_bus_reset(); /* the cable is back */
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(req(0x00, 5, 5, 0, 0), 0);
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    CHECK_EQ(fake_dwc3_armed(OUT_EP), 8);
    check_new_session_in();
}

TEST(set_configuration_again_drops_the_queued_in) {
    setup();
    fill_in_queue();
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    CHECK_EQ(fake_dwc3_armed(OUT_EP), 8);
    check_new_session_in();
}

TEST(in_queue_full_ebusy_never_blocks) {
    u64 t;

    setup();
    for (u32 i = 0; i < IN_SLOTS; i++)
        CHECK_EQ(dwc3_in_submit(&d, b, 64), 0);
    CHECK_EQ(dwc3_in_free(&d), 0);
    t = fake_now;
    CHECK_EQ(dwc3_in_submit(&d, b, 64), DWC3_EBUSY);
    CHECK_EQ(fake_now, t); /* no register was read, nothing waited */
    CHECK_EQ(d.stats.in_ebusy, 1);
}

TEST(in_pending_counts_unread_replies_and_reaps_without_an_event) {
    u32 zlips;
    u8 sink2[64];

    setup();
    CHECK_EQ(dwc3_in_pending(&d), 0);
    CHECK_EQ(dwc3_in_submit(&d, b, 64), 0);
    CHECK_EQ(dwc3_in_submit(&d, b, 64), 0);
    CHECK_EQ(dwc3_in_pending(&d), 2); /* sent, the host has read neither */
    CHECK_EQ(fake_dwc3_host_in(IN_EP, sink2, sizeof sink2, &zlips), 64);
    CHECK_EQ(dwc3_in_pending(&d), 1); /* the first one is read: no poll of the event ring needed to see it */
    CHECK_EQ(fake_dwc3_host_in(IN_EP, sink2, sizeof sink2, &zlips), 64);
    CHECK_EQ(dwc3_in_pending(&d), 0);
}

TEST(in_submit_over_16k_rejected) {
    setup();
    CHECK_EQ(dwc3_in_submit(&d, big, DWC3_IN_MAX_LEN + 1), DWC3_EIO);
    CHECK_EQ(dwc3_in_free(&d), IN_SLOTS);
}

TEST(not_configured_in_submit_enotconn) {
    start(false);
    CHECK_EQ(dwc3_in_submit(&d, b, 4), DWC3_ENOTCONN);
}

TEST(push_submit_reads_on_ep82) {
    u8 frame[28], got[64];
    u32 zlps;

    setup();
    for (u32 i = 0; i < sizeof frame; i++)
        frame[i] = i * 3 + 1;
    CHECK_EQ(dwc3_push_submit(&d, frame, sizeof frame), 0);
    CHECK_EQ(fake_dwc3_host_in(PUSH_EP, got, sizeof got, &zlps), sizeof frame);
    CHECK_MEM(got, frame, sizeof frame);
    CHECK_EQ(dwc3_in_free(&d), IN_SLOTS); /* the reply queue is untouched */
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(dwc3_push_free(&d), 1);
}


TEST(push_busy_does_not_wait_or_count_in_ebusy) {
    u64 t;

    setup();
    CHECK_EQ(dwc3_push_submit(&d, b, 64), 0);
    t = fake_now;
    CHECK_EQ(dwc3_push_submit(&d, b, 64), DWC3_EBUSY);
    CHECK_EQ(fake_now, t); /* no register was read, nothing waited */
    CHECK_EQ(d.stats.in_ebusy, 0); /* that counts dwc3_in_submit only */
    CHECK_EQ(dwc3_in_free(&d), IN_SLOTS);
}

TEST(push_submit_over_slot_rejected) {
    setup();
    CHECK_EQ(dwc3_push_submit(&d, big, DWC3_PUSH_MAX_LEN + 1), DWC3_EIO);
    CHECK_EQ(dwc3_push_free(&d), 1);
    CHECK_EQ(dwc3_push_submit(&d, big, DWC3_PUSH_MAX_LEN), 0);
}

TEST(set_configuration_again_drops_the_queued_push) {
    u8 frame[100];
    u32 zlps;

    setup();
    memset(frame, 0xaa, sizeof frame);
    CHECK_EQ(dwc3_push_submit(&d, frame, sizeof frame), 0);
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    CHECK_EQ(dwc3_push_free(&d), 1);
    memset(frame, 0x55, sizeof frame);
    CHECK_EQ(dwc3_push_submit(&d, frame, sizeof frame), 0);
    CHECK_EQ(fake_dwc3_host_in(PUSH_EP, sink, sizeof sink, &zlps), sizeof frame); /* nothing of the old session */
    CHECK_MEM(sink, frame, sizeof frame);
}

TEST(bus_reset_drops_the_queued_push) {
    u8 frame[100];
    u32 zlps;

    setup();
    memset(frame, 0xaa, sizeof frame);
    CHECK_EQ(dwc3_push_submit(&d, frame, sizeof frame), 0);
    fake_dwc3_bus_reset();
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(dwc3_push_free(&d), 1);
    CHECK_EQ(dwc3_push_submit(&d, frame, sizeof frame), DWC3_ENOTCONN);
    CHECK_EQ(req(0x00, 5, 5, 0, 0), 0);
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    memset(frame, 0x55, sizeof frame);
    CHECK_EQ(dwc3_push_submit(&d, frame, sizeof frame), 0);
    CHECK_EQ(fake_dwc3_host_in(PUSH_EP, sink, sizeof sink, &zlps), sizeof frame); /* nothing of the old session */
    CHECK_MEM(sink, frame, sizeof frame);
}

TEST(reply_and_push_queues_complete_independently) {
    u8 reply[100], push[100];
    u32 zlps;

    setup();
    memset(reply, 0x11, sizeof reply);
    memset(push, 0x22, sizeof push);
    for (u32 i = 0; i < 2; i++)
        CHECK_EQ(dwc3_in_submit(&d, reply, sizeof reply), 0);
    CHECK_EQ(dwc3_push_submit(&d, push, sizeof push), 0);
    CHECK_EQ(fake_dwc3_host_in(PUSH_EP, sink, sizeof sink, &zlps), sizeof push);
    CHECK_MEM(sink, push, sizeof push);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(dwc3_push_free(&d), 1); /* the reply slots are still in flight */
    CHECK_EQ(dwc3_in_free(&d), IN_SLOTS - 2);
    CHECK_EQ(fake_dwc3_host_in(IN_EP, sink, sizeof sink, &zlps), 2 * sizeof reply);
    CHECK_MEM(sink, reply, sizeof reply);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(dwc3_in_free(&d), IN_SLOTS);
}

TEST(host_not_reading_is_not_fault) {
    setup();
    for (u32 i = 0; i < IN_SLOTS; i++)
        CHECK_EQ(dwc3_in_submit(&d, big, 1000), 0);
    for (u32 i = 0; i < 1000; i++) { /* 10 s */
        fake_now += 10 * MS;
        dwc3_poll(&d, fake_now);
        dwc3_watchdog(&d, fake_now);
    }
    CHECK_EQ(d.ep[0].n_recover + d.ep[2].n_recover + d.ep[3].n_recover, 0);
    CHECK_EQ(d.stats.restarts, 0);
    CHECK_EQ(count_cmd(-1, DWC3_DEPCMD_ENDTRANSFER), 0);
    CHECK_EQ(fake_dwc3_armed(IN_EP), IN_SLOTS);
    CHECK_EQ(req(0x80, 0, 0, 0, 2), 2);
}

TEST(wd_gevntcount_overflow_resyncs) {
    u32 events;

    setup();
    fake_dwc3_push_event(5 << 1 | DWC3_DEPEVT_XFERCOMPLETE << 6); /* two events the overflow drops */
    fake_dwc3_push_event(5 << 1 | DWC3_DEPEVT_XFERCOMPLETE << 6);
    fdw.regs[DWC3_GEVNTCOUNT(0) / 4] = 2 * DWC3_EVENT_BUFFERS_SIZE + 8; /* the ring wrapped twice more */
    dwc3_watchdog(&d, fake_now);
    CHECK_EQ(d.stats.evt_overflow, 1);
    CHECK_EQ(fdw.regs[DWC3_GEVNTCOUNT(0) / 4], 0);
    CHECK_EQ(req(0x80, 6, 0x0100, 0, 18), 18); /* the next events are read from the right place */
    CHECK_EQ(d.stats.unhandled, 0);

    events = d.stats.events;
    fdw.regs[DWC3_GEVNTCOUNT(0) / 4] = 2 * DWC3_EVENT_BUFFERS_SIZE;
    fake_dwc3_drive(&d, 1); /* the poll does not read the ring over again either */
    CHECK_EQ(d.stats.evt_overflow, 2);
    CHECK_EQ(d.stats.events, events);
}

TEST(wd_ep0_stuck_1s) {
    u8 get_device[8] = {0x80, 6, 0, 1, 0, 0, 18, 0};

    setup();
    CHECK_EQ(fake_dwc3_host_out(0x00, get_device, 8), 8);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(d.ep0_state, EP0_DATA_IN); /* and the host never reads the data */
    dwc3_watchdog(&d, 0); /* a now read before the poll stamped the stage */
    CHECK_EQ(d.ep[0].n_recover, 0);
    fake_now += 900 * MS;
    dwc3_watchdog(&d, fake_now);
    CHECK_EQ(d.ep[0].n_recover, 0);

    fake_now += 101 * MS;
    fdw.ncmd = 0;
    dwc3_watchdog(&d, fake_now);
    CHECK_EQ(d.ep[0].n_recover, 1);
    CHECK_EQ(count_cmd(1, DWC3_DEPCMD_ENDTRANSFER), 1);
    CHECK_EQ(count_cmd(0, DWC3_DEPCMD_SETSTALL), 1);
    CHECK(!d.ep[1].started);
    check_idle();
    CHECK_EQ(req(0x80, 6, 0x0100, 0, 18), 18);
}

TEST(wd_cmd_flagged_recovers) {
    u32 zlps;

    setup();
    CHECK_EQ(dwc3_in_submit(&d, big, 100), 0);
    fdw.stuck_ep = 3;
    fdw.cmdact_reads = -1;
    CHECK_EQ(dwc3_depcmd(&d, 3, DWC3_DEPCMD_SETSTALL, 0, 0, 0), DWC3_ETIMEDOUT);
    CHECK(d.ep[3].cmd_flagged);
    fdw.stuck_ep = -1;
    fdw.cmdact_reads = 0;

    fake_now += wd_period();
    fdw.ncmd = 0;
    dwc3_watchdog(&d, fake_now);
    CHECK(!d.ep[3].cmd_flagged);
    CHECK(d.ep[3].started);
    CHECK_EQ(d.ep[3].n_recover, 1);
    CHECK_EQ(count_cmd(3, DWC3_DEPCMD_ENDTRANSFER), 1);
    CHECK_EQ(fake_dwc3_host_in(IN_EP, sink, sizeof sink, &zlps), 100);

    fdw.stuck_ep = 2; /* the same on the OUT ring */
    fdw.cmdact_reads = -1;
    CHECK_EQ(dwc3_depcmd(&d, 2, DWC3_DEPCMD_SETSTALL, 0, 0, 0), DWC3_ETIMEDOUT);
    fdw.stuck_ep = -1;
    fdw.cmdact_reads = 0;
    dwc3_watchdog(&d, fake_now);
    CHECK(!d.ep[2].cmd_flagged);
    CHECK(d.ep[2].started);
    CHECK_EQ(d.ep[2].n_recover, 1);
    CHECK_EQ(fake_dwc3_armed(OUT_EP), 8);
}

TEST(wd_out_ring_returned_when_events_are_lost) {
    setup();
    dwc3_set_rx(&d, rx_last, NULL);
    for (u32 i = 0; i < 7; i++)
        CHECK_EQ(fake_dwc3_host_out(OUT_EP, big, 100), 100); /* no poll in between */
    CHECK_EQ(fake_dwc3_armed(OUT_EP), 1);
    dwc3_watchdog(&d, fake_now);
    CHECK_EQ(fake_dwc3_armed(OUT_EP), 8);
    CHECK_EQ(rx_calls, 7);
    fake_dwc3_drive(&d, 1); /* the events arrive late: nothing is delivered twice */
    CHECK_EQ(rx_calls, 7);
}

TEST(wd_restarts_an_out_ring_that_is_not_running) {
    setup();
    d.ep[2].started = false;
    dwc3_watchdog(&d, fake_now);
    CHECK_EQ(count_cmd(2, DWC3_DEPCMD_STARTTRANSFER), 1);
    CHECK(d.ep[2].started);
    CHECK_EQ(fake_dwc3_armed(OUT_EP), 8);
}

TEST(out_notready_issues_updatexfer) {
    setup();
    fake_dwc3_push_event(2 << 1 | DWC3_DEPEVT_XFERNOTREADY << 6);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(count_cmd(2, DWC3_DEPCMD_UPDATETRANSFER), 1);
    CHECK_EQ(d.ep[2].n_notready, 1);
    CHECK_EQ(d.stats.unhandled, 0);
}

/* The fake hands out resource index ep + 1, so IN (ep 3) is 4 and OUT (ep 2) is 3; an UpdateXfer with
 * index 0 would target no transfer on hardware (observed behaviour of AppleUSBXDCI: UpdateXfer carries it
 * in bits 22:16, the index saved from the StartXfer readback). */
TEST(in_updatexfer_carries_the_saved_resource_index) {
    u32 cmds[8];

    setup();
    CHECK_EQ(dwc3_in_submit(&d, b, 64), 0); /* StartXfer */
    CHECK_EQ(d.ep[3].rsc_idx, 4);
    fdw.ncmd = 0;
    CHECK_EQ(dwc3_in_submit(&d, b, 64), 0); /* the transfer runs: UpdateXfer */
    CHECK_EQ(ep_cmds(3, cmds), 1);
    CHECK_EQ(cmds[0], DWC3_DEPCMD_UPDATETRANSFER | DWC3_DEPCMD_PARAM(4));
    fdw.ncmd = 0;
    fake_dwc3_push_event(3 << 1 | DWC3_DEPEVT_XFERNOTREADY << 6);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(ep_cmds(3, cmds), 1);
    CHECK_EQ(cmds[0], DWC3_DEPCMD_UPDATETRANSFER | DWC3_DEPCMD_PARAM(4));
}

TEST(push_updatexfer_carries_the_saved_resource_index) {
    u32 cmds[8];

    setup();
    CHECK_EQ(dwc3_push_submit(&d, b, 64), 0); /* StartXfer */
    CHECK_EQ(d.ep[5].rsc_idx, 6);
    fdw.ncmd = 0;
    fake_dwc3_push_event(5 << 1 | DWC3_DEPEVT_XFERNOTREADY << 6);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(ep_cmds(5, cmds), 1);
    CHECK_EQ(cmds[0], DWC3_DEPCMD_UPDATETRANSFER | DWC3_DEPCMD_PARAM(6));
    CHECK_EQ(d.ep[5].n_notready, 1);
    CHECK_EQ(d.stats.unhandled, 0);
}

TEST(set_feature_halt_stalls_the_endpoint_until_cleared) {
    u32 zlps;

    setup();
    CHECK_EQ(req(0x02, 3, 0, 0x81, 0), 0);
    CHECK_EQ(req(0x82, 0, 0, 0x81, 2), 2);
    CHECK_EQ(b[0], 1);
    CHECK_EQ(dwc3_in_submit(&d, big, 100), 0);
    CHECK_EQ(fake_dwc3_host_in(IN_EP, sink, sizeof sink, &zlps), 0);

    CHECK_EQ(req(0x02, 1, 0, 0x81, 0), 0);
    CHECK_EQ(req(0x82, 0, 0, 0x81, 2), 2);
    CHECK_EQ(b[0], 0);
    CHECK_EQ(fake_dwc3_host_in(IN_EP, sink, sizeof sink, &zlps), 100);

    CHECK_EQ(req(0x02, 3, 0, 0x82, 0), -1); /* not one of our endpoints */
    CHECK_EQ(req(0x02, 3, 1, 0x81, 0), -1); /* not ENDPOINT_HALT */
}

static int toggle_hook(struct dbg_dwc3 *dd, u32 phys_ep)
{
    return dwc3_depcmd(dd, phys_ep, DWC3_DEPCMD_GETSEQNUMBER, 0, 0, 0); /* any command marks the spot */
}

TEST(toggle_reset_step_runs_between_clearstall_and_startxfer) {
    u32 cmds[8], n;

    toggle = toggle_hook;
    setup();
    toggle = NULL;
    CHECK_EQ(dwc3_in_submit(&d, big, 100), 0);
    fdw.ncmd = 0;
    dwc3_ep_recover(&d, 3, fake_now);
    n = ep_cmds(3, cmds);
    CHECK_EQ(n, 4);
    CHECK_EQ(cmds[1] & 0xf, DWC3_DEPCMD_CLEARSTALL);
    CHECK_EQ(cmds[2] & 0xf, DWC3_DEPCMD_GETSEQNUMBER);
    CHECK_EQ(cmds[3] & 0xf, DWC3_DEPCMD_STARTTRANSFER);
}

TEST(run_stop_cleared_only_by_restart) {
    setup();
    dwc3_set_config_hook(&d, hook, NULL);
    hook_calls = 0;
    fill_in_queue();
    fdw.run_stop_clear_allowed = true;
    CHECK_EQ(dwc3_restart(&d, fake_now), 0);
    fdw.run_stop_clear_allowed = false;
    CHECK_EQ(fdw.run_stop_sets, 2);
    CHECK(fdw.regs[DWC3_DCTL / 4] & DWC3_DCTL_RUN_STOP);
    CHECK_EQ(d.stats.restarts, 1);
    CHECK(!dwc3_configured(&d));
    CHECK_EQ(hook_calls, 1);
    check_idle();

    fake_dwc3_bus_reset(); /* the host sees the device again */
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(req(0x80, 6, 0x0100, 0, 18), 18);
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    CHECK_EQ(fake_dwc3_armed(OUT_EP), 8);
    check_new_session_in();
}

#if DWC3_OUT_UPDXFER
TEST(out_rearm_is_followed_by_update_transfer) {
    setup();
    dwc3_set_rx(&d, rx_last, NULL);
    CHECK_EQ(fake_dwc3_host_out(OUT_EP, big, 100), 100);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(rx_calls, 1);
    CHECK_EQ(count_cmd(2, DWC3_DEPCMD_UPDATETRANSFER), 1);
    /* nothing completed: nothing is told to the controller */
    fdw.ncmd = 0;
    fake_dwc3_drive(&d, 3);
    CHECK_EQ(count_cmd(2, DWC3_DEPCMD_UPDATETRANSFER), 0);
    CHECK_EQ(fake_dwc3_armed(OUT_EP), 8);
}

TEST(quiet_started_out_endpoint_is_kicked_once_per_quiet_spell) {
    u64 t = 10 * 1000 * MS;

    setup();
    dwc3_set_rx(&d, rx_last, NULL);
    CHECK_EQ(fake_dwc3_host_out(OUT_EP, big, 100), 100);
    fake_dwc3_drive(&d, 1);
    dwc3_watchdog(&d, t); /* the quiet spell is measured from the first look */
    fdw.ncmd = 0;
    dwc3_watchdog(&d, t + 1000 * MS);
    CHECK_EQ(count_cmd(2, DWC3_DEPCMD_UPDATETRANSFER), 0);
    dwc3_watchdog(&d, t + 2100 * MS);
    CHECK_EQ(count_cmd(2, DWC3_DEPCMD_UPDATETRANSFER), 1);
    CHECK_EQ(d.out_kicks, 1);
    dwc3_watchdog(&d, t + 9000 * MS);
    CHECK_EQ(count_cmd(2, DWC3_DEPCMD_UPDATETRANSFER), 1); /* once */
    CHECK(d.ep[2].started);
    /* the host sends again: a new spell */
    CHECK_EQ(fake_dwc3_host_out(OUT_EP, big, 100), 100);
    fake_dwc3_drive(&d, 1);
    dwc3_watchdog(&d, t + 9100 * MS);
    fdw.ncmd = 0;
    dwc3_watchdog(&d, t + 11300 * MS);
    CHECK_EQ(count_cmd(2, DWC3_DEPCMD_UPDATETRANSFER), 1);
    CHECK_EQ(d.out_kicks, 2);
}

TEST(host_that_never_talked_is_not_kicked) {
    u64 t = 10 * 1000 * MS;

    setup();
    dwc3_watchdog(&d, t);
    fdw.ncmd = 0;
    dwc3_watchdog(&d, t + 5000 * MS);
    CHECK_EQ(count_cmd(2, DWC3_DEPCMD_UPDATETRANSFER), 0);
}
#endif

#if DWC3_IN_KICK
TEST(in_stage_decision_needs_everything) {
    CHECK_EQ(dwc3_in_stage_due(true, 1, true, DWC3_IN_KICK_MS, 0, false), 1);
    CHECK_EQ(dwc3_in_stage_due(false, 1, true, 60000, 0, true), 0);   /* not started: the start path, not the kick */
    CHECK_EQ(dwc3_in_stage_due(true, 0, true, 60000, 0, true), 0);    /* nothing queued */
    CHECK_EQ(dwc3_in_stage_due(true, 1, false, 60000, 0, true), 0);   /* the hardware owns nothing */
    CHECK_EQ(dwc3_in_stage_due(true, 1, true, DWC3_IN_KICK_MS - 1, 0, true), 0);
    CHECK_EQ(dwc3_in_stage_due(true, 1, true, 60000, 1, false), 0);   /* kicked once; the restart needs the host seen sending */
    CHECK_EQ(dwc3_in_stage_due(true, 1, true, 2 * DWC3_IN_KICK_MS - 1, 1, true), 0);
    CHECK_EQ(dwc3_in_stage_due(true, 1, true, 2 * DWC3_IN_KICK_MS, 1, true), 2);
    CHECK_EQ(dwc3_in_stage_due(true, 1, true, 60000, 2, true), 0);    /* once per quiet spell */
}

TEST(quiet_in_endpoint_with_data_is_kicked_once_per_quiet_spell) {
    u64 t = 10 * 1000 * MS;
    u32 zlps;

    setup();
    CHECK_EQ(dwc3_in_submit(&d, big, 64), 0); /* the host does not read */
    CHECK(d.ep[3].started);
    dwc3_watchdog(&d, t); /* the quiet spell is measured from the first look */
    fdw.ncmd = 0;
    dwc3_watchdog(&d, t + 1000 * MS);
    CHECK_EQ(count_cmd(3, DWC3_DEPCMD_UPDATETRANSFER), 0);
    dwc3_watchdog(&d, t + 2100 * MS);
    CHECK_EQ(count_cmd(3, DWC3_DEPCMD_UPDATETRANSFER), 1);
    CHECK_EQ(d.ep[3].n_kick, 1);
    dwc3_watchdog(&d, t + 2900 * MS);
    CHECK_EQ(count_cmd(3, DWC3_DEPCMD_UPDATETRANSFER), 1); /* once */
    CHECK_EQ(count_cmd(3, DWC3_DEPCMD_ENDTRANSFER), 0);    /* the host was not seen sending: no restart */
    CHECK_EQ(fake_dwc3_host_in(IN_EP, sink, sizeof sink, &zlps), 64);
}

TEST(idle_in_endpoint_is_not_kicked) {
    u64 t = 10 * 1000 * MS;

    setup();
    dwc3_watchdog(&d, t);
    fdw.ncmd = 0;
    dwc3_watchdog(&d, t + 5000 * MS);
    CHECK_EQ(count_cmd(3, DWC3_DEPCMD_UPDATETRANSFER), 0);
    CHECK_EQ(count_cmd(5, DWC3_DEPCMD_UPDATETRANSFER), 0);
}

TEST(a_start_that_keeps_failing_ends_the_transfer_and_starts_again) {
    u32 zlps;

    setup();
    fdw.startxfer_fail = true;
    CHECK_EQ(dwc3_in_submit(&d, big, 64), 0);
    CHECK(!d.ep[3].started);
    fdw.ncmd = 0;
    fake_now += wd_period();
    dwc3_watchdog(&d, fake_now);
    CHECK_EQ(d.ep[3].start_fail, 1);
    CHECK_EQ(count_cmd(3, DWC3_DEPCMD_ENDTRANSFER), 0); /* one failure is the old retry */
    fake_now += wd_period();
    dwc3_watchdog(&d, fake_now);
    CHECK_EQ(count_cmd(3, DWC3_DEPCMD_ENDTRANSFER), 1);
    CHECK_EQ(d.ep[3].n_restart, 1);
    fdw.startxfer_fail = false;
    fake_now += wd_period();
    dwc3_watchdog(&d, fake_now);
    CHECK(d.ep[3].started);
    CHECK_EQ(fake_dwc3_host_in(IN_EP, sink, sizeof sink, &zlps), 64);
}

TEST(diag_fill_shows_the_in_endpoints) {
    struct dwc3_diag g;

    setup();
    CHECK_EQ(dwc3_in_submit(&d, big, 64), 0);
    dwc3_diag_fill(&d, &g);
    CHECK_EQ(g.in[0].started, 1);
    CHECK_EQ(g.in[0].used, 1);
    CHECK_EQ(g.in[0].hwo, 1);
    CHECK_EQ(g.in[0].idle_ms, DWC3_DIAG_NEVER);
    CHECK_EQ(g.in[0].last_cmd, DWC3_DEPCMD_STARTTRANSFER);
    CHECK_EQ(g.in[1].used, 0);
    CHECK_EQ(g.configured, 1);
}
#endif
