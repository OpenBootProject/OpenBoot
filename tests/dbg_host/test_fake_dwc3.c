// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The host side of the fake DWC3 (fake_dwc3.c): TRBs followed by IOVA, events, stalls, bus events and
 * the control transfer. The driver is a stand-in here, so the group links no dbg_dwc3.c. */
#include <string.h>
#include "dbg_test.h"
#include "fake_dwc3.h"
#include "fake_mem.h"
#include "dbg/dbg_dwc3.h"
#include "dbg/dbg_hw.h"

#define IOVA 0xbabe0000ULL
#define HWO  DWC3_TRB_CTRL_HWO
#define IOC  DWC3_TRB_CTRL_IOC
#define LST  DWC3_TRB_CTRL_LST
#define CHN  DWC3_TRB_CTRL_CHN

static u8 dma[0x10000] __attribute__((aligned(0x4000)));
static struct dbg_dwc3 d; /* only a handle for fake_dwc3_attach: the stand-in does not look at it */

/* The ring of physical endpoint ep, its data buffer, and where they are for the controller. */
static struct dwc3_trb *trb(int ep, int i) { return (struct dwc3_trb *)(dma + 0x1000 + ep * 0x400) + i; }
static u8 *buf(int ep) { return dma + 0x8000 + ep * 0x2000; }
static u64 iova_of(const void *p) { return IOVA + ((const u8 *)p - dma); }
static u32 ev(int i) { return ((u32 *)dma)[i]; }
static u32 evcount(void) { return fdw.regs[DWC3_GEVNTCOUNT(0) / 4] / DWC3_EVENT_SIZE; }

static void set_trb(struct dwc3_trb *t, u64 addr, u32 len, u32 ctrl)
{
    t->bpl = (u32)addr;
    t->bph = addr >> 32;
    t->size = len;
    t->ctrl = ctrl;
}

/* A command straight to the registers: this test does not wait for CMDACT. */
static void cmd(int ep, u32 c, u32 p0, u32 p1)
{
    dbg_wr32(FAKE_DWC3_BASE + DWC3_DEPCMDPAR0(ep), p0);
    dbg_wr32(FAKE_DWC3_BASE + DWC3_DEPCMDPAR1(ep), p1);
    dbg_wr32(FAKE_DWC3_BASE + DWC3_DEPCMD(ep), c | DWC3_DEPCMD_CMDACT);
}

static void start(int ep, int i)
{
    cmd(ep, DWC3_DEPCMD_STARTTRANSFER, iova_of(trb(ep, i)) >> 32, (u32)iova_of(trb(ep, i)));
}

/* A power-on fake with the event ring at dma[0] and the four endpoints configured; only the bulk OUT
 * endpoint (2) enables XferInProgress. */
static void init(void)
{
    memset(dma, 0, sizeof dma);
    fake_dwc3_reset(dma, IOVA, sizeof dma);
    fdw.post_cmdact_reads = 0;
    dbg_wr32(FAKE_DWC3_BASE + DWC3_GEVNTADRLO(0), (u32)IOVA);
    dbg_wr32(FAKE_DWC3_BASE + DWC3_GEVNTADRHI(0), IOVA >> 32);
    dbg_wr32(FAKE_DWC3_BASE + DWC3_GEVNTSIZ(0), DWC3_EVENT_BUFFERS_SIZE);
    dbg_wr32(FAKE_DWC3_BASE + DWC3_DEVTEN, DWC3_DEVTEN_DISCONNEVTEN | DWC3_DEVTEN_USBRSTEN | DWC3_DEVTEN_CONNECTDONEEN);
    for (int ep = 0; ep < 4; ep++)
        cmd(ep, DWC3_DEPCMD_SETEPCONFIG, 0,
            DWC3_DEPCFG_XFER_COMPLETE_EN | DWC3_DEPCFG_XFER_NOT_READY_EN | (ep == 2 ? DWC3_DEPCFG_XFER_IN_PROGRESS_EN : 0));
    fdw.ncmd = 0;
}

TEST(host_out_fills_armed_trbs_across_a_link) {
    init();
    u8 data[2500], more[5] = "abcd";
    for (u32 i = 0; i < sizeof data; i++) data[i] = i * 7;
    /* three 1000-byte TRBs with IOC and no LST, and a link back to the first */
    for (int i = 0; i < 3; i++) set_trb(trb(2, i), iova_of(buf(2)) + i * 1000, 1000, DWC3_TRBCTL_NORMAL | HWO | IOC);
    set_trb(trb(2, 3), iova_of(trb(2, 0)), 0, DWC3_TRBCTL_LINK_TRB | HWO);
    start(2, 0);
    CHECK_EQ(fake_dwc3_armed(0x01), 3);
    CHECK_EQ(fake_dwc3_host_out(0x01, data, sizeof data), sizeof data);
    CHECK_MEM(buf(2), data, sizeof data);
    CHECK_EQ(fake_dwc3_armed(0x01), 0);
    CHECK_EQ(fake_dwc3_host_out(0x01, data, 10), 0);              /* nothing armed: NAK */
    CHECK_EQ(trb(2, 1)->size, 0); CHECK_EQ(trb(2, 2)->size, 500);   /* residue; only the last TRB was short */
    CHECK(!(trb(2, 2)->ctrl & HWO));
    /* XferInProgress on ep 2 per TRB: IOC, and SHORT on the third */
    CHECK_EQ(evcount(), 3);
    CHECK_EQ(ev(0), 2 << 1 | DWC3_DEPEVT_XFERINPROGRESS << 6 | DEPEVT_STATUS_IOC << 12);
    CHECK_EQ(ev(2), 2 << 1 | DWC3_DEPEVT_XFERINPROGRESS << 6 | (DEPEVT_STATUS_IOC | DEPEVT_STATUS_SHORT) << 12);
    /* the driver hands the first TRB back: the core is at the link, and goes round it */
    trb(2, 0)->size = 1000; trb(2, 0)->ctrl |= HWO;
    CHECK_EQ(fake_dwc3_armed(0x01), 1);
    CHECK_EQ(fake_dwc3_host_out(0x01, more, 4), 4);
    CHECK_MEM(buf(2), more, 4);
}

TEST(host_out_returns_what_the_trbs_could_take) {
    init();
    u8 data[150] = {0};
    set_trb(trb(2, 0), iova_of(buf(2)), 100, DWC3_TRBCTL_NORMAL | HWO | LST | IOC);
    start(2, 0);
    CHECK_EQ(fake_dwc3_host_out(0x01, data, sizeof data), 100);
}

TEST(host_in_sends_a_chain_and_counts_the_zlp) {
    init();
    u8 in[1024]; u32 zlps = 9;
    memset(buf(3), 0xa5, 512);
    set_trb(trb(3, 0), iova_of(buf(3)), 512, DWC3_TRBCTL_NORMAL | HWO | CHN);
    set_trb(trb(3, 1), 0, 0, DWC3_TRBCTL_NORMAL | HWO | LST | IOC);
    set_trb(trb(3, 2), iova_of(buf(3)), 8, DWC3_TRBCTL_NORMAL | HWO | LST | IOC);   /* after the end of the transfer */
    start(3, 0);
    CHECK_EQ(fake_dwc3_host_in(0x81, in, 100, &zlps), 0);          /* 512 does not fit in 100 */
    CHECK_EQ(fake_dwc3_armed(0x81), 2);
    CHECK_EQ(fake_dwc3_host_in(0x81, in, sizeof in, &zlps), 512);
    CHECK_MEM(in, buf(3), 512); CHECK_EQ(zlps, 1);
    /* one XferComplete, for the LST TRB, which also ended the transfer */
    CHECK_EQ(evcount(), 1);
    CHECK_EQ(ev(0), 3 << 1 | DWC3_DEPEVT_XFERCOMPLETE << 6 | (DEPEVT_STATUS_IOC | DEPEVT_STATUS_LST) << 12);
    CHECK_EQ(fake_dwc3_armed(0x81), 0); CHECK_EQ(fake_dwc3_host_in(0x81, in, sizeof in, NULL), 0);
}

TEST(event_the_endpoint_did_not_enable_is_not_raised) {
    init();
    u8 in[4];
    set_trb(trb(3, 0), iova_of(buf(3)), 4, DWC3_TRBCTL_NORMAL | HWO | IOC);   /* IOC without LST: XferInProgress, off on ep 3 */
    start(3, 0);
    CHECK_EQ(fake_dwc3_host_in(0x81, in, sizeof in, NULL), 4);
    CHECK(!(trb(3, 0)->ctrl & HWO)); CHECK_EQ(evcount(), 0);
}

TEST(stalled_endpoint_moves_nothing_until_clearstall) {
    init();
    u8 in[4];
    set_trb(trb(3, 0), iova_of(buf(3)), 4, DWC3_TRBCTL_NORMAL | HWO | LST | IOC);
    set_trb(trb(2, 0), iova_of(buf(2)), 4, DWC3_TRBCTL_NORMAL | HWO | LST | IOC);
    start(3, 0); start(2, 0);
    cmd(3, DWC3_DEPCMD_SETSTALL, 0, 0); cmd(2, DWC3_DEPCMD_SETSTALL, 0, 0);
    CHECK_EQ(fake_dwc3_host_in(0x81, in, sizeof in, NULL), 0);
    CHECK_EQ(fake_dwc3_host_out(0x01, in, sizeof in), 0);
    CHECK_EQ(fake_dwc3_armed(0x81), 1); CHECK_EQ(fake_dwc3_armed(0x01), 1);
    cmd(3, DWC3_DEPCMD_CLEARSTALL, 0, 0); cmd(2, DWC3_DEPCMD_CLEARSTALL, 0, 0);
    CHECK_EQ(fake_dwc3_host_in(0x81, in, sizeof in, NULL), 4);
    CHECK_EQ(fake_dwc3_host_out(0x01, in, sizeof in), 4);
}

TEST(startxfer_on_a_trb_without_hwo_is_counted) {
    init();
    set_trb(trb(2, 0), iova_of(buf(2)), 4, DWC3_TRBCTL_NORMAL | LST | IOC);
    start(2, 0);
    CHECK_EQ(fdw.startxfer_unowned, 1);
    trb(2, 0)->ctrl |= HWO;
    start(2, 0);
    cmd(2, DWC3_DEPCMD_STARTTRANSFER, 0, 0);                     /* outside the window: not looked at */
    CHECK_EQ(fdw.startxfer_unowned, 1);
}

TEST(bus_reset_and_disconnect_raise_device_events) {
    init();
    u8 in[4];
    set_trb(trb(3, 0), iova_of(buf(3)), 4, DWC3_TRBCTL_NORMAL | HWO | LST | IOC);
    set_trb(trb(2, 0), iova_of(buf(2)), 4, DWC3_TRBCTL_NORMAL | HWO | LST | IOC);
    start(3, 0); start(2, 0);
    fake_dwc3_bus_reset();
    CHECK_EQ(evcount(), 2); CHECK_EQ(ev(0), 0x101); CHECK_EQ(ev(1), 0x201);   /* USBRST, CONNECTDONE */
    fake_dwc3_disconnect();
    CHECK_EQ(evcount(), 3); CHECK_EQ(ev(2), 0x001);                           /* DISCONN */
    CHECK_EQ(fake_dwc3_host_in(0x81, in, sizeof in, NULL), 0);                 /* nobody there */
    CHECK_EQ(fake_dwc3_host_out(0x01, in, sizeof in), 0);
    dbg_wr32(FAKE_DWC3_BASE + DWC3_DEVTEN, 0);                                /* events the driver did not enable */
    fake_dwc3_bus_reset();
    CHECK_EQ(evcount(), 3);
    CHECK_EQ(fake_dwc3_host_in(0x81, in, sizeof in, NULL), 4);
    CHECK_EQ(fake_dwc3_host_out(0x01, in, sizeof in), 4);
}

/* A stand-in for dwc3_poll so that fake_dwc3_setup has a driver: the EP0 of a device that answers
 * GET_DESCRIPTOR(device) and SET_ADDRESS and stalls the rest. early_data starts the data stage at
 * once; otherwise it waits for XferNotReady(data). */
static const u8 devdesc[18] = {18, 1, 0, 2, 0, 0, 0, 64, 0xac, 0x05, 0x81, 0x18, 0, 1, 1, 2, 3, 1};
#define SETUP_BUF (dma + 0x100)
#define CTRL_BUF  (dma + 0x200)
static enum { S_SETUP, S_DATA, S_STATUS } stage;
static u32 evt_pos;
static bool early_data;
static int data_notready;

static void arm_ep0(int ep, u32 type, u32 len, u64 addr)
{
    set_trb(trb(ep, 0), addr, len, type | HWO | LST | IOC);
    start(ep, 0);
}

static void arm_setup(void)
{
    arm_ep0(0, DWC3_TRBCTL_CONTROL_SETUP, 8, iova_of(SETUP_BUF));
    stage = S_SETUP;
}

static void arm_data(void)
{
    memcpy(CTRL_BUF, devdesc, sizeof devdesc);
    arm_ep0(1, DWC3_TRBCTL_CONTROL_DATA, sizeof devdesc, iova_of(CTRL_BUF));
    stage = S_DATA;
}

void dwc3_poll(struct dbg_dwc3 *dd, u64 now)
{
    u32 n = fdw.regs[DWC3_GEVNTCOUNT(0) / 4];

    for (u32 left = n; left; left -= DWC3_EVENT_SIZE) {
        u32 e = *(u32 *)(dma + evt_pos), status = e >> 12 & 0xf;
        int ep = e >> 1 & 0x1f;

        evt_pos = (evt_pos + DWC3_EVENT_SIZE) % DWC3_EVENT_BUFFERS_SIZE;
        if (e & 1) {                                           /* device event */
            continue;
        } else if ((e >> 6 & 0xf) == DWC3_DEPEVT_XFERNOTREADY) {
            if (status == DEPEVT_STATUS_CONTROL_DATA) {
                data_notready++;
                arm_data();
            } else {
                arm_ep0(ep, ep ? DWC3_TRBCTL_CONTROL_STATUS2 : DWC3_TRBCTL_CONTROL_STATUS3, 0, 0);
                stage = S_STATUS;
            }
        } else if (stage == S_STATUS) {
            arm_setup();
        } else if (stage == S_SETUP) {
            const u8 *s = SETUP_BUF;

            stage = S_DATA;                                    /* then the status stage is next */
            if (s[0] == 0x80 && s[1] == 6 && early_data)
                arm_data();
            else if (!(s[0] == 0x80 && s[1] == 6) && !(s[0] == 0 && s[1] == 5)) {
                cmd(0, DWC3_DEPCMD_SETSTALL, 0, 0);
                arm_setup();
            }
        }
    }
    dbg_wr32(FAKE_DWC3_BASE + DWC3_GEVNTCOUNT(0), n);
}

/* init() plus a driver whose SETUP is armed */
static void init_ep0(void)
{
    init();
    fake_dwc3_attach(&d);
    evt_pos = 0;
    data_notready = 0;
    arm_setup();
}

TEST(setup_in_data_stage_returns_the_bytes) {
    for (int i = 0; i < 2; i++) {
        early_data = i;
        init_ep0();
        u8 b[64];
        CHECK_EQ(fake_dwc3_setup((u8[]){0x80, 6, 0, 1, 0, 0, 64, 0}, b, sizeof b), sizeof devdesc);
        CHECK_MEM(b, devdesc, sizeof devdesc);
        CHECK_EQ(fake_dwc3_armed(0x00), 1);                    /* SETUP is armed again */
        CHECK_EQ(data_notready, early_data ? 0 : 1);
    }
}

TEST(setup_without_data_gets_an_in_status) {
    init_ep0();
    CHECK_EQ(fake_dwc3_setup((u8[]){0x00, 5, 5, 0, 0, 0, 0, 0}, NULL, 0), 0);
    CHECK_EQ(fake_dwc3_armed(0x00), 1);
    CHECK_EQ(ev(0), 0x101); CHECK_EQ(ev(1), 0x201);            /* the first request came after a bus reset */
}

TEST(setup_stall_returns_minus_one_and_the_next_setup_clears_it) {
    init_ep0();
    u8 b[64];
    CHECK_EQ(fake_dwc3_setup((u8[]){0x80, 0x33, 0, 0, 0, 0, 4, 0}, b, 4), -1);
    CHECK_EQ(fake_dwc3_armed(0x00), 1);
    early_data = true;
    CHECK_EQ(fake_dwc3_setup((u8[]){0x80, 6, 0, 1, 0, 0, 64, 0}, b, sizeof b), sizeof devdesc);
}
