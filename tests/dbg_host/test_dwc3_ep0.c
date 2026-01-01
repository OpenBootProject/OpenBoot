// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dbg_dwc3.c's EP0 state machine and enumeration against the fake DWC3, which plays the host. */
#include <string.h>
#include "dbg_test.h"
#include "fake_dwc3.h"
#include "fake_mem.h"
#include "dbg/dbg_desc.h"
#include "dbg/dbg_dwc3.h"
#include "dbg/dbg_region.h"

#define EP0_IN_XFERCOMPLETE  (1 << 1 | DWC3_DEPEVT_XFERCOMPLETE << 6)
#define EP0_IN_STATUS_NOTRDY \
    (1 << 1 | DWC3_DEPEVT_XFERNOTREADY << 6 | DEPEVT_STATUS_CONTROL_STATUS << 12)

static struct dbg_dwc3 d;
static struct dbg_dwc3_cfg cfg;
static u8 dma[DBG_DMA_SIZE] __attribute__((aligned(0x4000)));
static u8 b[64];

/* An initialised driver with an empty command log, attached to the fake host. */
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
    fdw.ncmd = 0;
}

/* A control request from the host with the reply in b: its length, or -1 if the driver stalled. */
static int req(u8 type, u8 request, u16 value, u16 index, u16 length)
{
    u8 s[8] = {type, request, value, value >> 8, index, index >> 8, length, length >> 8};

    return fake_dwc3_setup(s, b, sizeof b);
}

/* EP0 is back at SETUP with the SETUP TRB armed. */
static void check_idle(void)
{
    CHECK_EQ(d.ep0_state, EP0_SETUP);
    CHECK_EQ(fake_dwc3_armed(0x00), 1);
}

static int count_cmd(u32 ep, u32 cmd)
{
    int n = 0;

    for (int i = 0; i < fdw.ncmd; i++)
        n += fdw.cmdlog[i][0] == ep && (fdw.cmdlog[i][1] & 0xf) == cmd;
    return n;
}

static int hook_calls;
static bool hook_configured;
static void *hook_ctx;

static void hook(void *ctx, bool configured)
{
    hook_calls++;
    hook_configured = configured;
    hook_ctx = ctx;
}



TEST(set_config_order) {
    int start = -1, cfg_out = -1, cfg_in = -1;

    setup();
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    for (int i = 0; i < fdw.ncmd; i++) {
        u32 ep = fdw.cmdlog[i][0], cmd = fdw.cmdlog[i][1] & 0xf;

        if (cmd == DWC3_DEPCMD_DEPSTARTCFG && start < 0)
            start = i;
        if (cmd == DWC3_DEPCMD_SETEPCONFIG && ep == 2)
            cfg_out = i;
        if (cmd == DWC3_DEPCMD_SETEPCONFIG && ep == 3)
            cfg_in = i;
    }
    CHECK(start >= 0);
    CHECK(start < cfg_out);
    CHECK(start < cfg_in);
    CHECK_EQ(fdw.regs[DWC3_DALEPENA / 4] & 0xc, 0xc);
}

/* Hardware (M1.1): parameter 0 here reassigned EP0's transfer resources, the observation says 2 (cmd 9, ep0). */
TEST(set_config_start_new_config_param_2) {
    int n = 0;

    setup();
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0); /* every SET_CONFIGURATION issues it */
    for (int i = 0; i < fdw.ncmd; i++) {
        if ((fdw.cmdlog[i][1] & 0xf) != DWC3_DEPCMD_DEPSTARTCFG)
            continue;
        CHECK_EQ(fdw.cmdlog[i][0], 0);
        CHECK_EQ(fdw.cmdlog[i][1] >> 16, 2);
        n++;
    }
    CHECK_EQ(n, 2);
}

TEST(set_config_arms_out_without_notready) {
    u32 events, unhandled;

    setup();
    CHECK_EQ(req(0x80, 6, 0x0100, 0, 18), 18); /* the bus reset's events are behind us */
    events = d.stats.events;
    unhandled = d.stats.unhandled;
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    CHECK(dwc3_configured(&d));
    CHECK_EQ(fake_dwc3_armed(0x01), cfg.tun->out_trbs);
    CHECK(fake_dwc3_armed(0x01) >= 2);
    CHECK_EQ(d.stats.events - events, 3); /* SETUP, status NotReady, status complete: no bulk event */
    CHECK_EQ(d.stats.unhandled, unhandled);
    CHECK_EQ(d.ep[2].ring[0].ctrl, 0xc19); /* guide 3.1's normal data word */
}

TEST(set_config_twice_restarts_the_out_ring) {
    setup();
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    CHECK_EQ(fake_dwc3_host_out(0x01, b, 64), 64);
    CHECK_EQ(count_cmd(2, DWC3_DEPCMD_ENDTRANSFER), 0);
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    CHECK(dwc3_configured(&d));
    CHECK_EQ(count_cmd(2, DWC3_DEPCMD_ENDTRANSFER), 1);
    CHECK_EQ(fake_dwc3_armed(0x01), cfg.tun->out_trbs);
}

/* Hardware gate M1.2a: the host also reads bulk IN 0x82 (physical 5), the KIS push endpoint. The
 * driver configures and enables it and starts no transfer on it. */

TEST(set_config_again_programs_the_push_endpoint_again) {
    setup();
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    CHECK(dwc3_configured(&d));
    CHECK_EQ(count_cmd(5, DWC3_DEPCMD_SETEPCONFIG), 2);
    CHECK_EQ(count_cmd(5, DWC3_DEPCMD_SETTRANSFRESOURCE), 2);
    CHECK_EQ(fdw.regs[DWC3_DALEPENA / 4], 0x2f);
    CHECK_EQ(fake_dwc3_armed(0x01), cfg.tun->out_trbs);
}

/* Stage B starts transfers on 0x82; a reconfigure and a bus reset must end one like the bulk pair's. */
TEST(push_endpoint_transfer_ends_on_reconfigure_and_bus_reset) {
    setup();
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    CHECK_EQ(dwc3_depcmd(&d, 5, DWC3_DEPCMD_STARTTRANSFER, 0, 0, 0), 0);
    CHECK(d.ep[5].started);
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    CHECK_EQ(count_cmd(5, DWC3_DEPCMD_ENDTRANSFER), 1);
    CHECK(!d.ep[5].started);
    CHECK_EQ(dwc3_depcmd(&d, 5, DWC3_DEPCMD_STARTTRANSFER, 0, 0, 0), 0);
    fake_dwc3_bus_reset();
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(count_cmd(5, DWC3_DEPCMD_ENDTRANSFER), 2);
    CHECK(!d.ep[5].started);
}

TEST(set_config_other_than_1_stalls) {
    setup();
    dwc3_set_config_hook(&d, hook, &d);
    hook_calls = 0;
    CHECK_EQ(req(0x00, 9, 2, 0, 0), -1);
    CHECK(!dwc3_configured(&d));
    CHECK_EQ(fake_dwc3_armed(0x01), 0);
    CHECK_EQ(hook_calls, 0);
}

TEST(set_config_calls_the_hook_with_true) {
    setup();
    dwc3_set_config_hook(&d, hook, &d);
    hook_calls = 0;
    CHECK_EQ(req(0x80, 6, 0x0100, 0, 18), 18);
    CHECK_EQ(hook_calls, 0);
    CHECK_EQ(req(0x00, 9, 1, 0, 0), 0);
    CHECK_EQ(hook_calls, 1);
    CHECK(hook_configured);
    CHECK(hook_ctx == &d);
}

TEST(connectdone_reads_speed_and_sets_ep0_mps) {
    setup();
    fdw.regs[DWC3_DSTS / 4] = DWC3_DSTS_FULLSPEED1;
    d.ep[0].mps = d.ep[1].mps = 8;
    fake_dwc3_bus_reset();
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(d.speed, DWC3_DSTS_FULLSPEED1);
    CHECK_EQ(d.ep[0].mps, 64);
    CHECK_EQ(d.ep[1].mps, 64);
}

TEST(ep0_stale_xfercomplete_in_status_ignored) {
    u8 set_address[8] = {0x00, 5, 5, 0, 0, 0, 0, 0};
    u32 unhandled, zlps;

    setup();
    CHECK_EQ(fake_dwc3_host_out(0x00, set_address, 8), 8); /* SETUP lands; no status TRB yet */
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(d.ep0_state, EP0_STATUS_IN);
    CHECK_EQ(fake_dwc3_armed(0x00), 0);

    unhandled = d.stats.unhandled;
    fake_dwc3_push_event(EP0_IN_XFERCOMPLETE);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(d.ep0_state, EP0_STATUS_IN);
    CHECK_EQ(d.stats.unhandled, unhandled + 1);
    CHECK_EQ(fake_dwc3_armed(0x00), 0);

    fake_dwc3_push_event(EP0_IN_STATUS_NOTRDY);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(fake_dwc3_host_in(0x80, b, 0, &zlps), 0);
    CHECK_EQ(zlps, 1);
    fake_dwc3_drive(&d, 1);
    check_idle();
    CHECK_EQ(d.stats.unhandled, unhandled + 1);
}

TEST(ep0_status_always_completes) {
    setup();
    CHECK_EQ(req(0x00, 5, 5, 0, 0), 0); /* no data */
    check_idle();
    CHECK_EQ(req(0x80, 6, 0x0100, 0, 18), 18); /* IN data */
    check_idle();
    CHECK_EQ(req(0x80, 0x33, 0, 0, 4), -1); /* stalled */
    check_idle();
}

TEST(ep0_unknown_request_stalls_and_rearms) {
    setup();
    CHECK_EQ(req(0x80, 0x33, 0, 0, 4), -1);
    check_idle();
    CHECK_EQ(req(0x80, 6, 0x0100, 0, 64), 18);
}


TEST(get_status_variants) {
    setup();
    CHECK_EQ(req(0x80, 0, 0, 0, 2), 2);
    CHECK_EQ(b[0] | b[1] << 8, 0);
    CHECK_EQ(req(0x81, 0, 0, 0, 2), 2);
    CHECK_EQ(b[0] | b[1] << 8, 0);
    CHECK_EQ(req(0x82, 0, 0, 0x81, 2), 2);
    CHECK_EQ(b[0] | b[1] << 8, 0);
    d.ep[3].halted = true;
    CHECK_EQ(req(0x82, 0, 0, 0x81, 2), 2);
    CHECK_EQ(b[0] | b[1] << 8, 1);
    CHECK_EQ(req(0x82, 0, 0, 0x01, 2), 2); /* OUT is not the halted one */
    CHECK_EQ(b[0] | b[1] << 8, 0);
    d.ep[2].halted = true;
    CHECK_EQ(req(0x82, 0, 0, 0x01, 2), 2);
    CHECK_EQ(b[0] | b[1] << 8, 1);
}

TEST(get_set_interface_0_0) {
    setup();
    CHECK_EQ(req(0x01, 11, 0, 0, 0), 0);
    CHECK_EQ(req(0x81, 10, 0, 0, 1), 1);
    CHECK_EQ(b[0], 0);
    CHECK_EQ(req(0x01, 11, 1, 0, 0), -1);
}

TEST(other_speed_config_stalls) {
    setup();
    CHECK_EQ(req(0x80, 6, 0x0700, 0, 9), -1);
}
