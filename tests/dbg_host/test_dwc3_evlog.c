// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* What dbg_dwc3.c writes into the link's event log (dbg_usb_evlog.h) at each event the main core puts on the screen: disconnect, bus reset, link-state
 * change, connect, core restart and who asked for it, endpoint command failure, events lost, session open and close, init and halt. The fake DWC3 plays the host. */
#include <string.h>
#include "dbg_test.h"
#include "fake_dwc3.h"
#include "fake_mem.h"
#include "dbg/dbg_dwc3.h"
#include "dbg/dbg_region.h"
#include "dbg/dbg_usb_evlog.h"
#include "dbg/dbg_util.h"

#define MS 1000 /* fake_now ticks per millisecond */

static struct dbg_dwc3 d;
static struct dbg_dwc3_cfg cfg;
static struct dwc3_evlog log_;
static u32 tail;
static u8 dma[DBG_DMA_SIZE] __attribute__((aligned(0x4000)));
static u8 b[64];

static int req(u8 type, u8 request, u16 value, u16 index, u16 length)
{
    u8 s[8] = {type, request, value, value >> 8, index, index >> 8, length, length >> 8};

    return fake_dwc3_setup(s, b, sizeof b);
}

/* A driver with the log on; nothing enumerated yet. Reads from the start of the log. */
static void start_why(u32 why)
{
    memset(&log_, 0, sizeof log_);
    tail = 0;
    cfg = (struct dbg_dwc3_cfg){
        .regs = FAKE_DWC3_BASE,
        .iova_base = DBG_IOVA_BASE_DEFAULT,
        .dma = dma,
        .dma_size = sizeof dma,
        .tun = &dbg_cfgpage_default.tun,
        .evlog = &log_,
        .why = (u8)why,
    };
    fake_dwc3_reset(dma, cfg.iova_base, cfg.dma_size);
    fdw.run_stop_clear_allowed = true;
    CHECK_EQ(dwc3_init(&d, &cfg, fake_now), 0);
    fake_dwc3_attach(&d);
}

static void start(void)
{
    start_why(DWC3_TRIG_START);
}

/* The next record, or kind DWC3_EV_NONE when there is none. */
static struct dwc3_evrec next(void)
{
    struct dwc3_evrec r;
    u32 lost;

    memset(&r, 0, sizeof r);
    if (!dwc3_evlog_take(&log_, &tail, &r, &lost))
        r.kind = DWC3_EV_NONE;
    CHECK_EQ(lost, 0);
    return r;
}

/* The next record must be this kind. */
static struct dwc3_evrec expect(u32 kind)
{
    struct dwc3_evrec r = next();

    CHECK_EQ(r.kind, kind);
    return r;
}

static void host_configures(void)
{
    fake_dwc3_bus_reset();
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(req(0x00, 5, 5, 0, 0), 0);
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    CHECK(dwc3_configured(&d));
}

static void run_ms(u32 ms)
{
    u64 end = fake_now + (u64)ms * MS;

    while (fake_now < end) {
        fake_now += (u64)cfg.tun->wd_period_ms * MS;
        dwc3_poll(&d, fake_now);
        dwc3_watchdog(&d, fake_now);
    }
}

TEST(init_is_the_first_record_and_names_who_started_it) {
    struct dwc3_evrec r;

    start_why(DWC3_TRIG_HANDOVER_ABORT);
    r = expect(DWC3_EV_INIT);
    CHECK_EQ(r.a, DWC3_TRIG_HANDOVER_ABORT);
    CHECK_EQ(r.arg, 0);
    CHECK(r.at != 0 || fake_now == 0);
    CHECK_EQ(next().kind, DWC3_EV_NONE);
}

TEST(a_failed_init_is_a_record_with_the_error) {
    struct dwc3_evrec r;

    start();
    memset(&log_, 0, sizeof log_);
    tail = 0;
    fdw.csftrst_stuck = true;
    CHECK(dwc3_init(&d, &cfg, fake_now) != 0);
    r = expect(DWC3_EV_INIT);
    CHECK_EQ(r.a, DWC3_TRIG_START);
    CHECK_EQ((s32)r.arg, DWC3_ETIMEDOUT);
}

TEST(a_host_that_enumerates_gives_reset_connect_and_session_open_in_order) {
    struct dwc3_evrec r;

    start();
    expect(DWC3_EV_INIT);
    host_configures();
    r = expect(DWC3_EV_BUS_RESET);
    CHECK_EQ(r.n, 1);
    r = expect(DWC3_EV_CONNECT);
    CHECK_EQ(r.a, d.speed);
    r = expect(DWC3_EV_SESSION_OPEN);
    CHECK_EQ(r.n, 1);
    CHECK_EQ(next().kind, DWC3_EV_NONE);
    CHECK_EQ(d.stats.sessions, 1);
}

TEST(a_link_state_change_gives_a_record_with_both_states_and_an_unchanged_state_gives_none) {
    struct dwc3_evrec r;

    start();
    host_configures();
    while (next().kind != DWC3_EV_NONE)
        ;
    fake_dwc3_push_event(1 | DWC3_DEVT_ULSTCHNG << 8 | DWC3_LINK_STATE_U3 << 16);
    fake_dwc3_drive(&d, 1);
    r = expect(DWC3_EV_LINK);
    CHECK_EQ(r.a, 0); /* U0 */
    CHECK_EQ(r.b, DWC3_LINK_STATE_U3);
    CHECK_EQ(r.n, 1);
    fake_dwc3_push_event(1 | DWC3_DEVT_ULSTCHNG << 8 | DWC3_LINK_STATE_U3 << 16);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(next().kind, DWC3_EV_NONE);
    fake_dwc3_push_event(1 | DWC3_DEVT_ERRTICERR << 8);
    fake_dwc3_drive(&d, 1);
    r = expect(DWC3_EV_ERRATIC);
    CHECK_EQ(r.a, DWC3_LINK_STATE_U3);
    CHECK_EQ(r.n, 1);
}

TEST(a_disconnect_gives_the_record_then_the_session_close_then_the_recovery_restart) {
    struct dwc3_evrec r;

    start();
    host_configures();
    while (next().kind != DWC3_EV_NONE)
        ;
    fake_dwc3_disconnect();
    fake_dwc3_drive(&d, 1);
    r = expect(DWC3_EV_DISCONNECT);
    CHECK_EQ(r.b, 1); /* a session was up */
    CHECK_EQ(r.n, 1);
    r = expect(DWC3_EV_SESSION_CLOSE);
    CHECK_EQ(r.a, DWC3_END_DISCONNECT);
    CHECK_EQ(r.n, 1);
    run_ms(100);
    r = expect(DWC3_EV_RESTART);
    CHECK_EQ(r.a, DWC3_TRIG_RECOVER);
    CHECK_EQ(r.b, DWC3_RC_DISCONNECT);
    CHECK_EQ(r.n, 1);
}

TEST(a_bus_reset_of_a_live_session_closes_it_by_reset) {
    struct dwc3_evrec r;

    start();
    host_configures();
    while (next().kind != DWC3_EV_NONE)
        ;
    fake_dwc3_bus_reset();
    fake_dwc3_drive(&d, 1);
    r = expect(DWC3_EV_BUS_RESET);
    CHECK_EQ(r.n, 2);
    r = expect(DWC3_EV_SESSION_CLOSE);
    CHECK_EQ(r.a, DWC3_END_RESET);
    expect(DWC3_EV_CONNECT);
}

TEST(a_second_set_configuration_closes_the_first_session_as_a_new_configuration) {
    struct dwc3_evrec r;

    start();
    host_configures();
    while (next().kind != DWC3_EV_NONE)
        ;
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    r = expect(DWC3_EV_SESSION_CLOSE);
    CHECK_EQ(r.a, DWC3_END_RECONFIG);
    r = expect(DWC3_EV_SESSION_OPEN);
    CHECK_EQ(r.n, 2);
}

TEST(reenum_tick_restarts_the_core_and_the_record_names_it) {
    struct dwc3_evrec r;

    start();
    fake_dwc3_bus_reset();
    fake_dwc3_drive(&d, 1);
    while (next().kind != DWC3_EV_NONE)
        ;
    run_ms(2100); /* no SET_CONFIGURATION within 2 s of the connect */
    r = expect(DWC3_EV_RESTART);
    CHECK_EQ(r.a, DWC3_TRIG_REENUM);
    CHECK_EQ(r.n, 1);
    CHECK_EQ(d.reenum_tries, 1);
}

/* Drains the log: how many records of each kind there were. */
static void drain(u32 count[DWC3_EV_N])
{
    struct dwc3_evrec r;

    memset(count, 0, DWC3_EV_N * sizeof count[0]);
    while ((r = next()).kind != DWC3_EV_NONE)
        count[r.kind]++;
}

TEST(the_monitor_restart_is_named) {
    struct dwc3_evrec r;

    start();
    host_configures();
    while (next().kind != DWC3_EV_NONE)
        ;
    CHECK_EQ(dwc3_restart(&d, fake_now), 0);
    r = expect(DWC3_EV_RESTART);
    CHECK_EQ(r.a, DWC3_TRIG_MONITOR);
    CHECK_EQ(r.n, 1);
    r = expect(DWC3_EV_SESSION_CLOSE);
    CHECK_EQ(r.a, DWC3_END_RESTART);
    CHECK_EQ(next().kind, DWC3_EV_NONE);
}

static void set_link(u32 st)
{
    fdw.regs[DWC3_DSTS / 4] = (fdw.regs[DWC3_DSTS / 4] & ~DWC3_DSTS_USBLNKST_MASK) | (st << 18);
}

TEST(a_reconnect_on_a_suspended_session_restarts_the_core_clears_the_phy_suspend_and_says_so) {
    struct dwc3_evrec r;
    u32 resets;

    start();
    host_configures();
    while (next().kind != DWC3_EV_NONE)
        ;
    resets = d.stats.resets;
    set_link(DWC3_LINK_STATE_U3);
    fdw.regs[DWC3_GUSB2PHYCFG(0) / 4] |= DWC3_GUSB2PHYCFG_SUSPHY;
    CHECK_EQ(dwc3_reconnect(&d, fake_now, resets), DWC3_RECONN_DONE);
    r = expect(DWC3_EV_RESTART);
    CHECK_EQ(r.a, DWC3_TRIG_REATTACH);
    r = expect(DWC3_EV_SESSION_CLOSE);
    CHECK_EQ(r.a, DWC3_END_RESTART);
    r = expect(DWC3_EV_RECONNECT);
    CHECK_EQ(r.a, DWC3_RECONN_DONE);
    CHECK_EQ(r.b, 1); /* the PHY suspend bit was set */
    CHECK_EQ(r.n, 1);
    CHECK_EQ(next().kind, DWC3_EV_NONE);
    CHECK_EQ(fdw.regs[DWC3_GUSB2PHYCFG(0) / 4] & DWC3_GUSB2PHYCFG_SUSPHY, 0);
    CHECK(!d.clear_susp);
    CHECK(!dwc3_configured(&d));
    CHECK(fdw.run_stop_sets >= 2); /* RUN_STOP set again at the end */
}

TEST(a_reconnect_does_not_touch_a_clear_phy_suspend_and_reports_it_clear) {
    struct dwc3_evrec r;

    start();
    while (next().kind != DWC3_EV_NONE)
        ;
    set_link(DWC3_LINK_STATE_RX_DET);
    fdw.regs[DWC3_GUSB2PHYCFG(0) / 4] &= ~DWC3_GUSB2PHYCFG_SUSPHY;
    CHECK_EQ(dwc3_reconnect(&d, fake_now, d.stats.resets), DWC3_RECONN_DONE);
    expect(DWC3_EV_RESTART);
    r = expect(DWC3_EV_RECONNECT);
    CHECK_EQ(r.b, 0);
}

TEST(a_reconnect_is_declined_for_a_live_session_a_bus_reset_since_the_attach_a_pending_restart_and_a_dark_boot) {
    struct dwc3_evrec r;
    u32 restarts;

    start();
    host_configures();
    while (next().kind != DWC3_EV_NONE)
        ;
    restarts = d.stats.restarts;
    set_link(DWC3_LINK_STATE_U0);
    CHECK_EQ(dwc3_reconnect(&d, fake_now, d.stats.resets), DWC3_RECONN_LIVE);
    r = expect(DWC3_EV_RECONNECT);
    CHECK_EQ(r.a, DWC3_RECONN_LIVE);
    CHECK(dwc3_configured(&d));

    /* the debug-USB VDM path does not decline a live session, but still declines a bus reset that came since */
    CHECK_EQ(dwc3_reconnect_by(&d, fake_now, d.stats.resets - 1, true), DWC3_RECONN_RESET_SEEN);
    CHECK_EQ(expect(DWC3_EV_RECONNECT).a, DWC3_RECONN_RESET_SEEN);
    CHECK(dwc3_configured(&d));

    set_link(DWC3_LINK_STATE_U3);
    CHECK_EQ(dwc3_reconnect(&d, fake_now, d.stats.resets - 1), DWC3_RECONN_RESET_SEEN); /* the host reset the bus after the attach */
    CHECK_EQ(expect(DWC3_EV_RECONNECT).a, DWC3_RECONN_RESET_SEEN);

    d.restart_pending = true;
    CHECK_EQ(dwc3_reconnect(&d, fake_now, d.stats.resets), DWC3_RECONN_BUSY);
    CHECK_EQ(expect(DWC3_EV_RECONNECT).a, DWC3_RECONN_BUSY);
    d.restart_pending = false;

    d.dark = 1;
    CHECK_EQ(dwc3_reconnect(&d, fake_now, d.stats.resets), DWC3_RECONN_DARK);
    CHECK_EQ(expect(DWC3_EV_RECONNECT).a, DWC3_RECONN_DARK);
    d.dark = 0;

    CHECK_EQ(next().kind, DWC3_EV_NONE);
    CHECK_EQ(d.stats.restarts, restarts); /* none of the four restarted anything */
    CHECK_EQ(d.stats.reconnects, 0);
}

TEST(a_reconnect_whose_bring_up_fails_is_a_failed_record_and_the_watchdog_retries) {
    struct dwc3_evrec r;

    start();
    while (next().kind != DWC3_EV_NONE)
        ;
    set_link(DWC3_LINK_STATE_U3);
    fdw.csftrst_stuck = true;
    CHECK_EQ(dwc3_reconnect(&d, fake_now, d.stats.resets), DWC3_RECONN_FAILED);
    expect(DWC3_EV_RESTART);
    expect(DWC3_EV_RESTART_FAIL);
    r = expect(DWC3_EV_RECONNECT);
    CHECK_EQ(r.a, DWC3_RECONN_FAILED);
    CHECK_EQ((s32)r.arg, DWC3_ETIMEDOUT);
    CHECK(d.restart_pending);
    CHECK(!d.clear_susp);
}

TEST(a_failed_bring_up_is_reported_and_the_watchdog_retry_says_it_is_the_retry) {
    struct dwc3_evrec r;
    u32 n[DWC3_EV_N];

    start();
    while (next().kind != DWC3_EV_NONE)
        ;
    fdw.csftrst_stuck = true; /* the soft reset never completes: the bring-up fails */
    CHECK(dwc3_restart_by(&d, fake_now, DWC3_TRIG_REENUM) != 0);
    r = expect(DWC3_EV_RESTART);
    CHECK_EQ(r.a, DWC3_TRIG_REENUM);
    CHECK_EQ(r.n, 1);
    r = expect(DWC3_EV_RESTART_FAIL);
    CHECK_EQ(r.a, DWC3_TRIG_REENUM);
    CHECK_EQ((s32)r.arg, DWC3_ETIMEDOUT);
    CHECK_EQ(r.n, 1);

    run_ms(1100); /* the watchdog's retry fails too, and says who it is */
    while ((r = next()).kind != DWC3_EV_NONE) {
        CHECK(r.kind == DWC3_EV_RESTART || r.kind == DWC3_EV_RESTART_FAIL);
        CHECK_EQ(r.a, DWC3_TRIG_RETRY);
        CHECK(r.n >= 2);
    }
    CHECK(d.stats.restarts >= 2);
    fdw.csftrst_stuck = false;
    run_ms(2200);
    drain(n);
    CHECK_EQ(n[DWC3_EV_RESTART_FAIL], 0); /* it worked: no failure record */
    CHECK(n[DWC3_EV_RESTART] >= 1);
}

TEST(an_endpoint_command_that_times_out_or_fails_is_a_record_with_the_endpoint_and_the_command) {
    struct dwc3_evrec r;

    start();
    while (next().kind != DWC3_EV_NONE)
        ;
    fdw.post_cmdact_reads = -1;
    CHECK_EQ(dwc3_depcmd(&d, 2, DWC3_DEPCMD_STARTTRANSFER, 0, 0, 0), DWC3_ETIMEDOUT);
    r = expect(DWC3_EV_CMD_FAIL);
    CHECK_EQ(r.a, 2);
    CHECK_EQ(r.b, 1);
    CHECK_EQ(r.n, 1);
    CHECK_EQ(r.arg & 0xf, DWC3_DEPCMD_STARTTRANSFER);
    start(); /* a fresh core: the stuck command left CMDACT set */
    while (next().kind != DWC3_EV_NONE)
        ;
    fdw.startxfer_fail = true;
    CHECK_EQ(dwc3_depcmd(&d, 2, DWC3_DEPCMD_STARTTRANSFER, 0, 0, 0), DWC3_EIO);
    r = expect(DWC3_EV_CMD_FAIL);
    CHECK_EQ(r.a, 2);
    CHECK_EQ(r.b, 0);
    CHECK(r.c != 0);
    CHECK_EQ(r.n, 1);
}

TEST(an_event_ring_overflow_is_a_record_with_the_bytes_lost) {
    struct dwc3_evrec r;

    start();
    while (next().kind != DWC3_EV_NONE)
        ;
    fdw.regs[DWC3_GEVNTCOUNT(0) / 4] = 2 * DWC3_EVENT_BUFFERS_SIZE + 8;
    dwc3_watchdog(&d, fake_now);
    r = expect(DWC3_EV_LOST);
    CHECK_EQ(r.arg, 2 * DWC3_EVENT_BUFFERS_SIZE + 8);
    CHECK_EQ(r.n, 1);
}

TEST(the_handover_halt_is_a_record_and_closes_the_session_by_halt) {
    struct dwc3_evrec r;

    start();
    host_configures();
    while (next().kind != DWC3_EV_NONE)
        ;
    dwc3_halt(&d);
    expect(DWC3_EV_HALT);
    r = expect(DWC3_EV_SESSION_CLOSE);
    CHECK_EQ(r.a, DWC3_END_HALT);
}

TEST(no_log_means_no_records_and_the_driver_works_as_before) {
    start();
    CHECK_EQ(log_.head, 1); /* the init */
    cfg.evlog = NULL;
    fake_dwc3_reset(dma, cfg.iova_base, cfg.dma_size);
    CHECK_EQ(dwc3_init(&d, &cfg, fake_now), 0);
    fake_dwc3_attach(&d);
    host_configures();
    CHECK(d.evlog == NULL);
    CHECK_EQ(log_.head, 1);
}

TEST(a_debug_usb_vdm_reconnect_restarts_even_a_live_session_and_names_the_trigger) {
    struct dwc3_evrec r;

    start();
    host_configures();
    while (next().kind != DWC3_EV_NONE)
        ;
    set_link(DWC3_LINK_STATE_U0);
    CHECK_EQ(dwc3_reconnect_by(&d, fake_now, d.stats.resets, true), DWC3_RECONN_DONE);
    r = expect(DWC3_EV_RESTART);
    CHECK_EQ(r.a, DWC3_TRIG_VDM);
    CHECK_EQ(expect(DWC3_EV_SESSION_CLOSE).a, DWC3_END_RESTART);
    CHECK_EQ(expect(DWC3_EV_RECONNECT).a, DWC3_RECONN_DONE);
}
