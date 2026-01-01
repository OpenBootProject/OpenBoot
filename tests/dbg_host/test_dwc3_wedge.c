// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The endpoint-stall recovery as images build it (DBG_USB_AUTORECOVER=0, DWC3_WEDGE_RECOVER=1): an endpoint whose command register never clears is
 * soft reset by the watchdog even while the other endpoints' commands are answered, at most once per DWC3_WEDGE_HOLDOFF_MS (hw 2026-11-13 cpu-raise-3b:
 * `WARN endpoint 3 command 0x8 timed out` once a second for ever). */
#include <string.h>
#include "dbg_test.h"
#include "fake_dwc3.h"
#include "fake_mem.h"
#include "dbg/dbg_dwc3.h"
#include "dbg/dbg_region.h"
#include "dbg/dbg_util.h"

#if DBG_USB_AUTORECOVER || !DWC3_WEDGE_RECOVER
#error "this group is the image's build: DBG_USB_AUTORECOVER=0, DWC3_WEDGE_RECOVER=1"
#endif

#define MS     1000 /* fake_now ticks per millisecond */
#define OUT_EP 0x01
#define IN_EP  0x81

static struct dbg_dwc3 d;
static struct dbg_dwc3_cfg cfg;
static u8 dma[DBG_DMA_SIZE] __attribute__((aligned(0x4000)));
static u8 b[64];
static u8 big[256];

static int req(u8 type, u8 request, u16 value, u16 index, u16 length)
{
    u8 s[8] = {type, request, value, value >> 8, index, index >> 8, length, length >> 8};

    return fake_dwc3_setup(s, b, sizeof b);
}

static void rx_drop(void *ctx, const u8 *data, u32 len, bool short_pkt)
{
}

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
    dwc3_set_rx(&d, rx_drop, NULL);
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    CHECK(dwc3_configured(&d));
    fdw.run_stop_clear_allowed = true;
    fdw.ncmd = 0;
    memset(big, 0x5a, sizeof big);
}

static void host_configures(void)
{
    fake_dwc3_bus_reset();
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(req(0x00, 5, 5, 0, 0), 0);
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    CHECK(dwc3_configured(&d));
}

/* ms of a host that sends a request every 100 ms and never reads EP 0x81, with the debug loop's polls and watchdog passes in between; stops early at the first
 * recovery when stop_at_recovery. */
static void host_polls_ms(u32 ms, bool stop_at_recovery)
{
    u64 end = fake_now + (u64)ms * MS, next = fake_now;
    u32 rec = d.stats.recoveries;

    while (fake_now < end && !(stop_at_recovery && d.stats.recoveries != rec)) {
        if (fake_now >= next && dwc3_configured(&d)) {
            fake_dwc3_host_out(OUT_EP, big, 12);
            next = fake_now + 100 * MS;
        }
        fake_now += (u64)cfg.tun->wd_period_ms * MS;
        dwc3_poll(&d, fake_now);
        dwc3_watchdog(&d, fake_now);
    }
}

TEST(the_wedge_decision_counts_the_controller_or_one_endpoint_and_waits_out_the_holdoff) {
    CHECK(!dwc3_wedge_due(0, 0, 0xffffffffu));
    CHECK(!dwc3_wedge_due(DWC3_CMD_FAIL_MAX - 1, DWC3_CMD_FAIL_MAX - 1, 0xffffffffu));
    CHECK(dwc3_wedge_due(DWC3_CMD_FAIL_MAX, 0, 0xffffffffu));
    CHECK(dwc3_wedge_due(0, DWC3_CMD_FAIL_MAX, 0xffffffffu));
    CHECK(!dwc3_wedge_due(0, DWC3_CMD_FAIL_MAX, DWC3_WEDGE_HOLDOFF_MS - 1));
    CHECK(dwc3_wedge_due(0, DWC3_CMD_FAIL_MAX, DWC3_WEDGE_HOLDOFF_MS));
}

TEST(an_ep_0x81_whose_command_register_never_clears_is_soft_reset_although_the_other_endpoints_answer) {
    u8 reply[12] = {0};
    u32 cause, n, cmd_before;

    setup();
    fake_dwc3_host_out(OUT_EP, big, 12);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(dwc3_in_submit(&d, reply, sizeof reply), 0);
    /* EP 0x81 (physical 3) stops taking commands: the IN watchdog's UpdateTransfer, then its EndTransfer, then dwc3_ep_recover's, all time out */
    fdw.stuck_ep = 3;
    fdw.cmdact_reads = -1;
    cmd_before = d.stats.cmd_timeouts;
    host_polls_ms(20000, true);
    CHECK_EQ(d.stats.recoveries, 1);
    CHECK(d.stats.cmd_timeouts - cmd_before >= DWC3_CMD_FAIL_MAX);
    CHECK(dwc3_recovery_take(&d, &cause, &n));
    CHECK_EQ(cause, DWC3_RC_ENDPOINT);
    CHECK_EQ(d.wedge_n, 1);
    CHECK(!d.restart_pending);
    CHECK_EQ(d.ep[3].tmo_row, 0);
    /* the soft reset cleared it; the host enumerates again and the reply path works */
    fdw.stuck_ep = -1;
    fdw.cmdact_reads = 0;
    host_configures();
    fake_dwc3_host_out(OUT_EP, big, 12);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(dwc3_in_submit(&d, reply, sizeof reply), 0);
    {
        u8 got[64];
        u32 zlps;

        CHECK_EQ(fake_dwc3_host_in(IN_EP, got, sizeof got, &zlps), sizeof reply);
    }
}

TEST(a_wedge_the_soft_reset_does_not_cure_is_reset_again_only_after_the_holdoff) {
    u8 reply[12] = {0};

    setup();
    fake_dwc3_host_out(OUT_EP, big, 12);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(dwc3_in_submit(&d, reply, sizeof reply), 0);
    fdw.stuck_ep = 3;
    fdw.cmdact_reads = -1;
    host_polls_ms(20000, true);
    CHECK_EQ(d.wedge_n, 1);
    /* still wedged after the reset: the host's SET_CONFIGURATION fails on EP 0x81's commands, and they keep timing out */
    fake_dwc3_bus_reset();
    fake_dwc3_drive(&d, 1);
    req(0x00, 5, 5, 0, 0);
    req(0x00, 9, 1, 0, 0);
    for (u32 i = 0; i < DWC3_CMD_FAIL_MAX; i++)
        CHECK_EQ(dwc3_depcmd(&d, 3, DWC3_DEPCMD_UPDATETRANSFER, 0, 0, 0), DWC3_ETIMEDOUT);
    host_polls_ms(DWC3_WEDGE_HOLDOFF_MS - 2000 - (u32)((fake_now - d.wedge_at) / MS), false);
    CHECK_EQ(d.wedge_n, 1);
    CHECK(d.ep[3].tmo_row >= DWC3_CMD_FAIL_MAX);
    host_polls_ms(4000, true);
    CHECK_EQ(d.wedge_n, 2);
    fdw.stuck_ep = -1;
    fdw.cmdact_reads = 0;
}

TEST(a_controller_that_answers_no_command_is_soft_reset_without_being_asked_to_end_transfers) {
    setup();
    fdw.stuck_ep = -1;
    fdw.cmdact_reads = -1; /* every endpoint */
    for (u32 i = 0; i < DWC3_CMD_FAIL_MAX; i++)
        CHECK_EQ(dwc3_depcmd(&d, 2, DWC3_DEPCMD_UPDATETRANSFER, 0, 0, 0), DWC3_ETIMEDOUT);
    fdw.cmdact_reads = 0;
    fdw.ncmd = 0;
    fake_now += (u64)cfg.tun->wd_period_ms * MS;
    dwc3_watchdog(&d, fake_now);
    CHECK_EQ(d.stats.recoveries, 1);
    CHECK_EQ(d.wedge_n, 1);
    for (int i = 0; i < fdw.ncmd && i < 256; i++)
        CHECK((fdw.cmdlog[i][1] & 0xf) != DWC3_DEPCMD_ENDTRANSFER);
}
