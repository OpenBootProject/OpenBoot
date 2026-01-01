// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The link recovery of dbg_dwc3.c (dwc3_recover and the watchdog's link supervision) against the fake DWC3, which plays the host: what starts a recovery,
 * what must not, that the core and every layer above come back clean, and that every recovery is counted and reported once. */
#include <string.h>
#include "dbg_test.h"
#include "fake_dwc3.h"
#include "fake_mem.h"
#include "dbg/dbg_dwc3.h"
#include "dbg/dbg_region.h"
#include "dbg/dbg_util.h"

#define MS 1000 /* fake_now ticks per millisecond */
#define OUT_EP  0x01
#define IN_EP   0x81
#define PUSH_EP 0x82

static struct dbg_dwc3 d;
static struct dbg_dwc3_cfg cfg;
static u8 dma[DBG_DMA_SIZE] __attribute__((aligned(0x4000)));
static u8 b[64];
static u8 big[256];
static u8 sink[2 * DWC3_IN_MAX_LEN];

static int req(u8 type, u8 request, u16 value, u16 index, u16 length)
{
    u8 s[8] = {type, request, value, value >> 8, index, index >> 8, length, length >> 8};

    return fake_dwc3_setup(s, b, sizeof b);
}

static int hook_calls, hook_true, hook_false;

static void hook(void *ctx, bool configured)
{
    hook_calls++;
    configured ? hook_true++ : hook_false++;
}

static u32 rx_calls;

static void rx_count(void *ctx, const u8 *data, u32 len, bool short_pkt)
{
    rx_calls++;
}

/* A driver the host has enumerated and configured, with the hook and the rx function set; the core may be restarted. */
static void setup(void)
{
    cfg = (struct dbg_dwc3_cfg){
        .regs = FAKE_DWC3_BASE,
        .iova_base = DBG_IOVA_BASE_DEFAULT,
        .dma = dma,
        .dma_size = sizeof dma,
        .tun = &dbg_cfgpage_default.tun,
    };
    fake_dwc3_reset(dma, cfg.iova_base, cfg.dma_size);
    CHECK_EQ(dwc3_init(&d, &cfg, 0), 0);
    fake_dwc3_attach(&d);
    dwc3_set_config_hook(&d, hook, NULL);
    dwc3_set_rx(&d, rx_count, NULL);
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    CHECK(dwc3_configured(&d));
    hook_calls = hook_true = hook_false = 0;
    rx_calls = 0;
    fdw.run_stop_clear_allowed = true;
    fdw.ncmd = 0;
    memset(big, 0x5a, sizeof big);
}

static int count_cmd(int ep, u32 cmd)
{
    int n = 0;

    for (int i = 0; i < fdw.ncmd; i++)
        n += (ep < 0 || fdw.cmdlog[i][0] == (u32)ep) && (fdw.cmdlog[i][1] & 0xf) == cmd;
    return n;
}

static bool traced(u64 cur, const char *text)
{
    static char buf[4096];
    u32 n = dbg_ring_read(dbg_trace_ring(), &cur, buf, sizeof buf - 1);

    buf[n] = 0;
    return strstr(buf, text) != NULL;
}

static u64 wd(void)
{
    return (u64)cfg.tun->wd_period_ms * MS;
}

/* Polls and watchdog passes for ms; no host. */
static void run_ms(u32 ms)
{
    u64 end = fake_now + (u64)ms * MS;

    while (fake_now < end) {
        fake_now += wd();
        dwc3_poll(&d, fake_now);
        dwc3_watchdog(&d, fake_now);
    }
}

/* The host comes back (or comes up again) and enumerates: bus reset, address, configuration. */
static void host_configures(void)
{
    fake_dwc3_bus_reset();
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(req(0x00, 5, 5, 0, 0), 0);
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    CHECK(dwc3_configured(&d));
}

/* The host sends one request. */
static void host_sends(void)
{
    CHECK_EQ(fake_dwc3_host_out(OUT_EP, big, 12), 12);
    fake_dwc3_drive(&d, 1);
}

static void disconnect_and_watch(void)
{
    fake_dwc3_disconnect();
    fake_dwc3_drive(&d, 1);
    fake_now += wd();
    dwc3_watchdog(&d, fake_now);
}

TEST(a_disconnect_that_ends_a_configuration_reinitialises_the_core_and_the_host_gets_a_working_link) {
    u64 cur = dbg_trace_ring()->write_off;
    u32 cause, n, zlps, sets;
    u8 reply[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12}, push[40] = {9};

    setup();
    cur = dbg_trace_ring()->write_off;
    sets = fdw.run_stop_sets;
    CHECK_EQ(dwc3_in_submit(&d, reply, sizeof reply), 0); /* a reply and a push frame in flight when the link went */
    CHECK_EQ(dwc3_push_submit(&d, push, sizeof push), 0);

    fake_dwc3_disconnect();
    fake_dwc3_drive(&d, 1);
    CHECK(!dwc3_configured(&d));
    CHECK_EQ(d.pend_cause, DWC3_RC_DISCONNECT); /* due, and the watchdog does it */
    CHECK_EQ(d.stats.recoveries, 0);
    fake_now += wd();
    dwc3_watchdog(&d, fake_now);
    CHECK_EQ(d.stats.recoveries, 1);
    CHECK_EQ(d.stats.restarts, 1);
    CHECK_EQ(fdw.run_stop_sets, sets + 1); /* the core was reset and started again */
    CHECK_EQ(d.pend_cause, 0);
    CHECK(!d.restart_pending);
    CHECK(traced(cur, "dwc3: recovering from disconnect (#1)"));
    CHECK_EQ(hook_false, 1); /* the layers above started over once: at the disconnect, not again by the restart */
    CHECK_EQ(hook_true, 0);

    CHECK(dwc3_recovery_take(&d, &cause, &n)); /* reported once */
    CHECK_EQ(cause, DWC3_RC_DISCONNECT);
    CHECK_EQ(n, 1);
    CHECK_STR(dwc3_cause_name(cause), "disconnect");
    CHECK(!dwc3_recovery_take(&d, &cause, &n));

    host_configures(); /* the host is back and every path works, with nothing left from the old link */
    CHECK_EQ(hook_true, 1);
    CHECK_EQ(dwc3_in_free(&d), dbg_cfgpage_default.tun.in_queue);
    CHECK_EQ(dwc3_push_free(&d), 1);
    CHECK_EQ(fake_dwc3_host_out(OUT_EP, big, 100), 100);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(rx_calls, 1);
    CHECK_EQ(dwc3_in_submit(&d, reply, sizeof reply), 0);
    CHECK_EQ(fake_dwc3_host_in(IN_EP, sink, sizeof sink, &zlps), sizeof reply);
    CHECK_MEM(sink, reply, sizeof reply);
    CHECK_EQ(dwc3_push_submit(&d, push, sizeof push), 0);
    CHECK_EQ(fake_dwc3_host_in(PUSH_EP, sink, sizeof sink, &zlps), sizeof push);
    CHECK_MEM(sink, push, sizeof push);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(dwc3_push_free(&d), 1);
    run_ms(5000); /* and it stays: no second recovery for the same loss */
    CHECK_EQ(d.stats.recoveries, 1);
}

TEST(a_disconnect_before_the_host_configured_and_a_bus_reset_start_nothing) {
    u32 sets;

    setup();
    fake_dwc3_bus_reset(); /* the host resets the bus: it does that in every enumeration, and again when it re-opens the device */
    fake_dwc3_drive(&d, 1);
    CHECK(!dwc3_configured(&d));
    CHECK_EQ(d.pend_cause, 0);
    sets = fdw.run_stop_sets;
    run_ms(10000);
    CHECK_EQ(d.stats.recoveries, 0);
    CHECK_EQ(d.stats.restarts, 0);
    CHECK_EQ(fdw.run_stop_sets, sets);

    fake_dwc3_disconnect(); /* a cable pulled with no configuration live */
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(d.pend_cause, 0);
    run_ms(10000);
    CHECK_EQ(d.stats.recoveries, 0);
    CHECK_EQ(fdw.run_stop_sets, sets);
    host_configures(); /* and the link works */
    CHECK(dwc3_configured(&d));
}

TEST(recoveries_are_held_off_and_a_flapping_link_is_not_a_loop) {
    u64 t1;

    setup();
    disconnect_and_watch();
    CHECK_EQ(d.stats.recoveries, 1);
    t1 = d.recover_at;
    fake_now += 100 * MS;
    host_configures();
    fake_dwc3_disconnect(); /* gone again, 100 ms after the last recovery */
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(d.pend_cause, DWC3_RC_DISCONNECT);
    fake_now += wd();
    dwc3_watchdog(&d, fake_now);
    CHECK_EQ(d.stats.recoveries, 1); /* it waits for the hold-off */
    fake_now = t1 + 990 * MS;
    dwc3_watchdog(&d, fake_now);
    CHECK_EQ(d.stats.recoveries, 1);
    fake_now = t1 + 1010 * MS;
    dwc3_watchdog(&d, fake_now);
    CHECK_EQ(d.stats.recoveries, 2);
    CHECK_EQ(d.pend_cause, 0);
    run_ms(10000); /* nothing of its own: a recovery needs a configuration to end */
    CHECK_EQ(d.stats.recoveries, 2);
}

TEST(endpoint_commands_that_time_out_in_a_row_reinitialise_the_core_without_asking_it_to_end_transfers) {
    u32 cause, n;

    setup();
    fdw.stuck_ep = -1; /* every endpoint's command register is busy for ever */
    fdw.cmdact_reads = -1;
    for (u32 i = 0; i < DWC3_CMD_FAIL_MAX; i++) {
        CHECK_EQ(d.stats.recoveries, 0);
        CHECK_EQ(dwc3_depcmd(&d, 3, DWC3_DEPCMD_SETSTALL, 0, 0, 0), DWC3_ETIMEDOUT);
    }
    CHECK_EQ(d.cmd_fail, DWC3_CMD_FAIL_MAX);
    fdw.cmdact_reads = 0; /* the soft reset cures it */
    fdw.ncmd = 0;
    fake_now += wd();
    dwc3_watchdog(&d, fake_now);
    CHECK_EQ(d.stats.recoveries, 1);
    CHECK(dwc3_recovery_take(&d, &cause, &n));
    CHECK_EQ(cause, DWC3_RC_ENDPOINT);
    CHECK_STR(dwc3_cause_name(cause), "endpoint stall");
    CHECK_EQ(count_cmd(-1, DWC3_DEPCMD_ENDTRANSFER), 0); /* not one command to a controller that answers none */
    CHECK_EQ(d.cmd_fail, 0);
    CHECK(!d.restart_pending);
    host_configures();

    /* an answered command, even with a status, ends the count: two timeouts and an answer are not three in a row */
    fdw.stuck_ep = 3;
    fdw.cmdact_reads = -1;
    CHECK_EQ(dwc3_depcmd(&d, 3, DWC3_DEPCMD_SETSTALL, 0, 0, 0), DWC3_ETIMEDOUT);
    CHECK_EQ(dwc3_depcmd(&d, 3, DWC3_DEPCMD_SETSTALL, 0, 0, 0), DWC3_ETIMEDOUT);
    fdw.stuck_ep = -1;
    fdw.cmdact_reads = 0;
    CHECK_EQ(dwc3_depcmd(&d, 2, DWC3_DEPCMD_UPDATETRANSFER, 0, 0, 0), 0);
    CHECK_EQ(d.cmd_fail, 0);
    run_ms(500);
    CHECK_EQ(d.stats.recoveries, 1);
}

TEST(a_recovery_whose_bring_up_fails_is_retried_by_the_watchdog_and_counted_once) {
    u32 cause, n;

    setup();
    fdw.csftrst_stuck = true;
    CHECK_EQ(dwc3_recover(&d, fake_now, DWC3_RC_PUSH_STALL), DWC3_ETIMEDOUT);
    CHECK(d.restart_pending);
    CHECK_EQ(d.stats.recoveries, 1);
    CHECK_EQ(dwc3_recover(&d, fake_now, DWC3_RC_PUSH_STALL), 0); /* the core is down already: the retry is the recovery */
    CHECK_EQ(d.stats.recoveries, 1);
    run_ms(3000);
    CHECK(d.restart_pending); /* it keeps trying, bounded at every step, while the core is stuck */
    CHECK(d.stats.restarts >= 3);
    fdw.csftrst_stuck = false;
    run_ms(2000);
    CHECK(!d.restart_pending);
    CHECK_EQ(d.stats.recoveries, 1);
    CHECK(dwc3_recovery_take(&d, &cause, &n));
    CHECK_EQ(cause, DWC3_RC_PUSH_STALL);
    CHECK(!dwc3_recovery_take(&d, &cause, &n));
    host_configures();
}

TEST(a_reply_the_host_never_reads_while_it_keeps_sending_requests_reinitialises_after_3_s) {
    u32 cause, n;
    u8 reply[12] = {0};

    setup();
    host_sends();
    CHECK_EQ(dwc3_in_submit(&d, reply, sizeof reply), 0);
    for (u32 i = 0; i < 29; i++) { /* 2.9 s: a request every 100 ms, the reply never read */
        fake_now += 100 * MS;
        host_sends();
        dwc3_watchdog(&d, fake_now);
    }
    CHECK_EQ(d.stats.recoveries, 0);
    CHECK(dwc3_in_wait_ms(&d, fake_now) >= 2800);
    for (u32 i = 0; i < 4 && !d.stats.recoveries; i++) {
        fake_now += 100 * MS;
        host_sends();
        dwc3_watchdog(&d, fake_now);
    }
    CHECK_EQ(d.stats.recoveries, 1);
    CHECK(dwc3_recovery_take(&d, &cause, &n));
    CHECK_EQ(cause, DWC3_RC_IN_STALL);
    CHECK_STR(dwc3_cause_name(cause), "bulk stall");
    CHECK_EQ(dwc3_in_wait_ms(&d, fake_now), 0);
}

TEST(a_host_that_reads_or_that_sends_nothing_or_that_is_suspended_is_not_a_fault) {
    u8 reply[12] = {0};
    u32 zlps;

    setup();
    host_sends(); /* it sent a request, we answered, and then it said nothing and read nothing for 2.5 s: idle, not faulty (from DWC3_FROZEN_MS on, the OUT side silent
                   * and the reply unread is the frozen-both-ways rule's, which does not ask for host activity: its own tests below) */
    CHECK_EQ(dwc3_in_submit(&d, reply, sizeof reply), 0);
    run_ms(2500);
    CHECK_EQ(d.stats.recoveries, 0);
    CHECK_EQ(fake_dwc3_host_in(IN_EP, sink, sizeof sink, &zlps), sizeof reply); /* it reads at last */
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(dwc3_in_wait_ms(&d, fake_now), 0);

    /* a host that keeps sending and reads every reply within a second */
    for (u32 i = 0; i < 100; i++) {
        host_sends();
        CHECK_EQ(dwc3_in_submit(&d, reply, sizeof reply), 0);
        fake_now += 500 * MS;
        dwc3_watchdog(&d, fake_now);
        CHECK_EQ(fake_dwc3_host_in(IN_EP, sink, sizeof sink, &zlps), sizeof reply);
        fake_dwc3_drive(&d, 1);
    }
    CHECK_EQ(d.stats.recoveries, 0);

    /* a suspended link: the host keeps the bus still, the unread reply and the silence are its business */
    host_sends();
    CHECK_EQ(dwc3_in_submit(&d, reply, sizeof reply), 0);
    fdw.regs[DWC3_DSTS / 4] |= DWC3_LINK_STATE_U3 << 18;
    for (u32 i = 0; i < 100; i++) {
        fake_now += 100 * MS;
        host_sends();
        dwc3_watchdog(&d, fake_now);
    }
    CHECK_EQ(d.stats.recoveries, 0);
    CHECK(dwc3_link_quiet(&d));
    fdw.regs[DWC3_DSTS / 4] &= ~DWC3_DSTS_USBLNKST_MASK;
    dwc3_watchdog(&d, fake_now);
    CHECK(!dwc3_link_quiet(&d));
}

TEST(a_host_that_talked_and_is_silent_after_its_next_configuration_is_left_alone) {
    u32 cause, n;

    setup();
    run_ms(20000); /* the first configuration of a host that never sent a byte: nothing, however long */
    CHECK_EQ(d.stats.recoveries, 0);
    host_sends(); /* now it has talked */
    disconnect_and_watch();
    CHECK_EQ(d.stats.recoveries, 1); /* the disconnect */
    host_configures();
    run_ms(4800);
    CHECK_EQ(d.stats.recoveries, 1);
    run_ms(400); /* 5 s with no request after the configuration: an idle host, not a fault (DWC3_NO_DATA_TRIES is 0) */
    CHECK_EQ(d.stats.recoveries, 1);
    host_configures();
    run_ms(60000);
    CHECK_EQ(d.stats.recoveries, 1);
    CHECK(dwc3_recovery_take(&d, &cause, &n));
    CHECK_EQ(n, 1);
    CHECK_EQ(cause, DWC3_RC_DISCONNECT);
    CHECK_STR(dwc3_cause_name(DWC3_RC_NO_DATA), "no host data");

    host_sends(); /* a request ends the count and a quiet host is idle again */
    CHECK_EQ(d.futile, 0);
    run_ms(30000);
    CHECK_EQ(d.stats.recoveries, 1);
    fake_dwc3_disconnect(); /* but a drop is a drop */
    fake_dwc3_drive(&d, 1);
    fake_now += 2000 * MS;
    dwc3_watchdog(&d, fake_now);
    CHECK_EQ(d.stats.recoveries, 2);
    host_configures();
    fdw.regs[DWC3_DSTS / 4] |= DWC3_LINK_STATE_U3 << 18; /* a host that suspends the link right after configuring does not run the clock */
    run_ms(60000);
    CHECK_EQ(d.stats.recoveries, 2);
}

TEST(link_state_and_erratic_events_are_counted_and_make_no_recovery) {
    u64 cur = dbg_trace_ring()->write_off;

    setup();
    cur = dbg_trace_ring()->write_off;
    fake_dwc3_push_event(1 | DWC3_DEVT_ULSTCHNG << 8 | DWC3_LINK_STATE_U3 << 16);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(d.stats.ulst, 1);
    CHECK_EQ(d.link_state, DWC3_LINK_STATE_U3);
    fake_dwc3_push_event(1 | DWC3_DEVT_ULSTCHNG << 8 | DWC3_LINK_STATE_U0 << 16);
    fake_dwc3_push_event(1 | DWC3_DEVT_ERRTICERR << 8);
    fake_dwc3_push_event(1 | DWC3_DEVT_ERRTICERR << 8);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(d.stats.ulst, 2);
    CHECK_EQ(d.stats.erratic, 2);
    CHECK_EQ(d.stats.unhandled, 0);
    CHECK(traced(cur, "erratic error event"));
    run_ms(5000);
    CHECK_EQ(d.stats.recoveries, 0);
    CHECK(dwc3_configured(&d)); /* the session is untouched */
    CHECK_EQ(hook_false, 0);
}

TEST(a_recovery_from_the_debug_loop_starts_the_layers_above_over_and_is_reported_in_order) {
    u32 cause, n;
    const u32 causes[] = {DWC3_RC_PUSH_STALL, DWC3_RC_ENDPOINT, DWC3_RC_IN_STALL};

    setup();
    CHECK_EQ(dwc3_recover(&d, fake_now, DWC3_RC_PUSH_STALL), 0);
    CHECK(!dwc3_configured(&d));
    CHECK_EQ(hook_false, 1); /* a live configuration ended by it: the hook starts KIS, the console and the stub over */
    CHECK_EQ(dwc3_recover(&d, fake_now, DWC3_RC_NONE), 0); /* no cause, no recovery */
    CHECK_EQ(dwc3_recover(&d, fake_now, DWC3_RC_N), 0);
    CHECK_EQ(d.stats.recoveries, 1);
    CHECK_STR(dwc3_cause_name(DWC3_RC_N), "?");
    CHECK_STR(dwc3_cause_name(DWC3_RC_NONE), "?");
    CHECK_STR(dwc3_cause_name(DWC3_RC_PUSH_STALL), "push stall");

    /* eleven recoveries and nobody reading: the last DWC3_REC_LOG are kept, in order */
    for (u32 i = 1; i < 11; i++)
        CHECK_EQ(dwc3_recover(&d, fake_now, causes[i % 3]), 0);
    CHECK_EQ(d.stats.recoveries, 11);
    for (u32 want = 11 - DWC3_REC_LOG + 1; want <= 11; want++) {
        CHECK(dwc3_recovery_take(&d, &cause, &n));
        CHECK_EQ(n, want);
        CHECK_EQ(cause, want == 1 ? DWC3_RC_PUSH_STALL : causes[(want - 1) % 3]);
    }
    CHECK(!dwc3_recovery_take(&d, &cause, &n));
    CHECK_EQ(dwc3_recover(&d, fake_now, DWC3_RC_ENDPOINT), 0);
    CHECK(dwc3_recovery_take(&d, &cause, &n));
    CHECK_EQ(n, 12);
}

TEST(the_oldest_reply_waits_from_when_it_was_queued_and_from_the_last_read) {
    u8 reply[12] = {0};
    u32 zlps, ms;

    setup();
    CHECK_EQ(dwc3_in_wait_ms(&d, fake_now), 0); /* nothing queued */
    CHECK_EQ(dwc3_in_submit(&d, reply, sizeof reply), 0);
    fake_now += 2500 * MS;
    ms = dwc3_in_wait_ms(&d, fake_now);
    CHECK(ms >= 2490 && ms <= 2510);
    CHECK_EQ(dwc3_in_submit(&d, reply, sizeof reply), 0); /* a second one does not restart the wait of the first */
    ms = dwc3_in_wait_ms(&d, fake_now);
    CHECK(ms >= 2490 && ms <= 2510);
    CHECK_EQ(fake_dwc3_host_in(IN_EP, sink, sizeof sink, &zlps), 2 * sizeof reply);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(dwc3_in_wait_ms(&d, fake_now), 0);
}

/* ---- both directions frozen (dwc3_frozen_due, link_fault's DWC3_RC_FROZEN) ---- */

static struct dwc3_evlog evlog;
static u32 dart_regs[0x1200 / 4];

static void setup_frozen(void)
{
    memset(&evlog, 0, sizeof evlog);
    memset(dart_regs, 0, sizeof dart_regs);
    for (u32 i = 0; i < 8; i++) {
        dart_regs[0x40 / 4 + i] = 0xe0000000u + i;
        dart_regs[0x1100 / 4 + i] = 0xd0000000u + i;
    }
    fake_mem_map(0x7a0000000ULL, dart_regs, sizeof dart_regs);
    cfg = (struct dbg_dwc3_cfg){
        .regs = FAKE_DWC3_BASE,
        .iova_base = DBG_IOVA_BASE_DEFAULT,
        .dma = dma,
        .dma_size = sizeof dma,
        .tun = &dbg_cfgpage_default.tun,
        .evlog = &evlog,
        .dart_base = 0x7a0000000ULL,
    };
    fake_dwc3_reset(dma, cfg.iova_base, cfg.dma_size);
    CHECK_EQ(dwc3_init(&d, &cfg, 0), 0);
    fake_dwc3_attach(&d);
    dwc3_set_config_hook(&d, hook, NULL);
    dwc3_set_rx(&d, rx_count, NULL);
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    CHECK(dwc3_configured(&d));
    hook_calls = hook_true = hook_false = 0;
    fdw.run_stop_clear_allowed = true;
    fdw.ncmd = 0;
    memset(big, 0x5a, sizeof big);
}

static struct dwc3_frozen_in frz_ok(void)
{
    return (struct dwc3_frozen_in){.configured = true, .u0 = true, .out_seen = true, .out_hwo = 0xf, .out_quiet_ms = 3000, .push_wedged = true,
                                   .since_last_ms = 0xffffffffu};
}

TEST(the_frozen_decision_needs_every_condition_and_names_what_held) {
    struct dwc3_frozen_in s = frz_ok();

    CHECK_EQ(dwc3_frozen_due(&s), DWC3_FRZ_PUSH_WEDGED);
    s.push_wedged = false;
    CHECK_EQ(dwc3_frozen_due(&s), 0); /* OUT silent alone is an idle host */
    s.in_used[0] = 1;
    s.in_quiet_ms[0] = 2999;
    CHECK_EQ(dwc3_frozen_due(&s), 0);
    s.in_quiet_ms[0] = 3000;
    CHECK_EQ(dwc3_frozen_due(&s), DWC3_FRZ_IN_QUEUE);
    s.in_used[0] = 0;
    s.in_used[1] = 2;
    s.in_quiet_ms[1] = 9000;
    CHECK_EQ(dwc3_frozen_due(&s), DWC3_FRZ_IN_QUEUE); /* 0x82 counts too */
    s.push_wedged = true;
    CHECK_EQ(dwc3_frozen_due(&s), DWC3_FRZ_PUSH_WEDGED | DWC3_FRZ_IN_QUEUE);

    s = frz_ok();
    s.out_quiet_ms = 2999;
    CHECK_EQ(dwc3_frozen_due(&s), 0);
    s = frz_ok();
    s.out_hwo = 0;
    CHECK_EQ(dwc3_frozen_due(&s), 0); /* the ring is not the hardware's: not a controller that stopped DMA */
    s = frz_ok();
    s.u0 = false;
    CHECK_EQ(dwc3_frozen_due(&s), 0);
    s = frz_ok();
    s.configured = false;
    CHECK_EQ(dwc3_frozen_due(&s), 0);
    s = frz_ok();
    s.out_seen = false;
    CHECK_EQ(dwc3_frozen_due(&s), 0);
    s = frz_ok();
    s.since_last_ms = 29999;
    CHECK_EQ(dwc3_frozen_due(&s), 0); /* at most once per 30 s */
    s.since_last_ms = 30000;
    CHECK_EQ(dwc3_frozen_due(&s), DWC3_FRZ_PUSH_WEDGED);
}

TEST(a_stalled_push_with_the_host_silent_is_saved_then_recovered_without_host_activity_and_at_most_once_in_30_s) {
    struct dwc3_frozen f;
    struct dwc3_evrec r;
    u32 tail = 0, lost, cause, n, kinds_frozen = 0;
    u8 reply[12] = {0};

    setup_frozen();
    host_sends(); /* one chunk completed: the host has sent in this configuration */
    CHECK_EQ(dwc3_in_submit(&d, reply, sizeof reply), 0); /* the echo, never read */
    d.push_wedged = true;
    run_ms(2500);
    CHECK_EQ(d.stats.recoveries, 0);
    run_ms(1000);
    CHECK_EQ(d.stats.recoveries, 1); /* no request since the reply was queued: IN_STALL could not have fired */
    CHECK(dwc3_recovery_take(&d, &cause, &n));
    CHECK_EQ(cause, DWC3_RC_FROZEN);
    CHECK_STR(dwc3_cause_name(cause), "both directions frozen");
    CHECK_EQ(hook_false, 1);
    CHECK(dwc3_frozen_read(&evlog, &f));
    CHECK_EQ(f.n, 1);
    CHECK_EQ(f.why & DWC3_FRZ_PUSH_WEDGED, DWC3_FRZ_PUSH_WEDGED);
    CHECK_EQ(f.why & DWC3_FRZ_IN_QUEUE, DWC3_FRZ_IN_QUEUE);
    CHECK(f.hwo[0] != 0);
    CHECK_EQ(f.used[0], 1);
    CHECK_EQ(f.dart_ok, 1);
    CHECK_EQ(f.dart_err[0], 0xe0000000u);
    CHECK_EQ(f.dart_err[7], 0xe0000007u);
    CHECK_EQ(f.dart_win[3], 0xd0000003u);
    CHECK(f.idle_ms[0] >= 3000);
    while (dwc3_evlog_take(&evlog, &tail, &r, &lost))
        kinds_frozen += r.kind == DWC3_EV_FROZEN && r.n == 1 && (r.a & DWC3_FRZ_PUSH_WEDGED);
    CHECK_EQ(kinds_frozen, 1);

    /* the host enumerates again, the same thing happens within 30 s: no second recovery until the 30 s are over */
    host_configures();
    host_sends();
    CHECK_EQ(dwc3_in_submit(&d, reply, sizeof reply), 0);
    d.push_wedged = true;
    run_ms(20000);
    CHECK_EQ(d.stats.recoveries, 1);
    run_ms(14000);
    CHECK_EQ(d.stats.recoveries, 2);
    CHECK(dwc3_frozen_read(&evlog, &f));
    CHECK_EQ(f.n, 2);
}

TEST(an_unreadable_dart_is_recorded_as_not_read_and_the_recovery_still_runs) {
    struct dwc3_frozen f;
    u8 reply[12] = {0};

    setup_frozen();
    fake_mem_fault(0x7a0000000ULL + 0x1100, 0x40);
    host_sends();
    CHECK_EQ(dwc3_in_submit(&d, reply, sizeof reply), 0);
    run_ms(3600);
    CHECK_EQ(d.stats.recoveries, 1);
    CHECK(dwc3_frozen_read(&evlog, &f));
    CHECK_EQ(f.dart_ok, 0);
}

TEST(a_host_that_never_sent_or_a_push_that_is_fine_with_nothing_queued_is_not_frozen) {
    setup_frozen();
    d.push_wedged = true;
    run_ms(20000); /* the host never sent a byte: nothing completed because nothing was asked */
    CHECK_EQ(d.stats.recoveries, 0);
    host_sends();
    d.push_wedged = false;
    run_ms(20000); /* idle host, nothing queued either way */
    CHECK_EQ(d.stats.recoveries, 0);
    CHECK(!dwc3_frozen_read(&evlog, &(struct dwc3_frozen){0}));
}
