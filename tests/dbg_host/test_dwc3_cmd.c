// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dbg_dwc3.c's command layer and core bring-up against the fake DWC3. */
#include <string.h>
#include "dbg_test.h"
#include "fake_dwc3.h"
#include "fake_mem.h"
#include "dbg/dbg_dwc3.h"
#include "dbg/dbg_region.h"

static struct dbg_dwc3 d;
static struct dbg_dwc3_cfg cfg;
static u8 dma[DBG_DMA_SIZE] __attribute__((aligned(0x4000)));

/* A power-on fake and the cfg for it; the driver is not initialised. */
static void fresh(void)
{
    cfg = (struct dbg_dwc3_cfg){
        .regs = FAKE_DWC3_BASE,
        .iova_base = DBG_IOVA_BASE_DEFAULT,
        .dma = dma,
        .dma_size = sizeof dma,
        .tun = &dbg_cfgpage_default.tun,
    };
    fake_dwc3_reset(dma, cfg.iova_base, cfg.dma_size);
}

/* An initialised driver with an empty command log. */
static void setup(void)
{
    fresh();
    CHECK_EQ(dwc3_init(&d, &cfg, 0), 0);
    fdw.ncmd = 0;
}

TEST(cmdact_guard_waits_then_issues) {      /* a missing guard writes at once: ncmd == 1 and t_depcmd_write == t0 */
    setup();
    fdw.stuck_ep = 2; fdw.cmdact_reads = 50; u64 t0 = fake_now;
    CHECK_EQ(dwc3_depcmd(&d, 2, DWC3_DEPCMD_SETSTALL, 0,0,0), 0); CHECK_EQ(fdw.ncmd, 1);
    CHECK_EQ(fdw.depcmd_while_cmdact, 0);
    CHECK(fdw.t_depcmd_write - t0 >= 50 * fdw.tick_per_read);   /* the write came after the 50 busy reads */
}

TEST(cmdact_guard_prewait_timeout_never_writes) {
    setup();
    fdw.stuck_ep = 2; fdw.cmdact_reads = -1; u64 t0 = fake_now;
    CHECK_EQ(dwc3_depcmd(&d, 2, DWC3_DEPCMD_STARTTRANSFER, 0,0,0), DWC3_ETIMEDOUT);
    u64 ms = (fake_now - t0) / 1000; CHECK(ms >= 500 && ms <= 510);
    CHECK_EQ(fdw.ncmd, 0); CHECK_EQ(fdw.depcmd_while_cmdact, 0);   /* never write DEPCMD while CMDACT is set */
    CHECK(!d.ep[2].started); CHECK(d.ep[2].cmd_flagged);
}

TEST(cmdact_postwait_timeout_500ms) {
    setup();
    fdw.post_cmdact_reads = -1;
    CHECK_EQ(dwc3_depcmd(&d, 2, DWC3_DEPCMD_STARTTRANSFER, 0,0,0), DWC3_ETIMEDOUT);
    CHECK_EQ(fdw.ncmd, 1); u64 ms = (fake_now - fdw.t_depcmd_write) / 1000; CHECK(ms >= 500 && ms <= 510);
    CHECK(!d.ep[2].started); CHECK(d.ep[2].cmd_flagged);
}

TEST(depcmd_status_error_returns_eio) {
    setup();
    fdw.startxfer_fail = true; CHECK_EQ(dwc3_depcmd(&d, 2, DWC3_DEPCMD_STARTTRANSFER, 0,0,0), DWC3_EIO); CHECK(!d.ep[2].started);
}

TEST(endxfer_uses_hipri_forcerm_and_rsc_idx) {   /* the fake returns resource index ep+1 */
    setup();
    CHECK_EQ(dwc3_depcmd(&d, 3, DWC3_DEPCMD_STARTTRANSFER, 0,0,0), 0); CHECK_EQ(d.ep[3].rsc_idx, 4);
    CHECK_EQ(dwc3_depcmd(&d, 3, DWC3_DEPCMD_ENDTRANSFER, 0,0,0), 0);
    u32 w = fdw.cmdlog[fdw.ncmd - 1][1];
    CHECK(w & 0x800); CHECK_EQ((w >> 16) & 0x7f, 4); CHECK_EQ(w & 0xf, DWC3_DEPCMD_ENDTRANSFER & 0xf);
}

TEST(init_sets_run_stop_once) {
    fresh();
    CHECK_EQ(dwc3_init(&d, &cfg, 0), 0); CHECK_EQ(fdw.run_stop_sets, 1);
    CHECK(fdw.regs[DWC3_DCTL / 4] & DWC3_DCTL_RUN_STOP);
}

TEST(init_bad_snpsid_fails) {
    fresh();
    fdw.regs[DWC3_GSNPSID/4] = 0; CHECK(dwc3_init(&d, &cfg, 0) < 0);
    CHECK_EQ(fdw.run_stop_sets, 0);
}

TEST(init_csftrst_stuck_bounded) {
    fresh();
    fdw.csftrst_stuck = true; u64 t0 = fake_now;
    CHECK_EQ(dwc3_init(&d, &cfg, 0), DWC3_ETIMEDOUT); CHECK((fake_now - t0) / 1000 <= 600);
    CHECK_EQ(fdw.run_stop_sets, 0);
}

TEST(init_programs_device_mode_and_ep0) {
    fresh();
    CHECK_EQ(dwc3_init(&d, &cfg, 0), 0);
    CHECK_EQ(DWC3_GCTL_PRTCAP(fdw.regs[DWC3_GCTL / 4]), DWC3_GCTL_PRTCAP_DEVICE);
    CHECK_EQ(fdw.regs[DWC3_DCFG / 4] & DWC3_DCFG_SPEED_MASK, DWC3_DCFG_HIGHSPEED);
    CHECK_EQ(fdw.regs[DWC3_DEVTEN / 4], DWC3_DEVTEN_DISCONNEVTEN | DWC3_DEVTEN_USBRSTEN | DWC3_DEVTEN_CONNECTDONEEN | DWC3_DEVTEN_ULSTCNGEN |
                                            DWC3_DEVTEN_ERRTICERREN);
    CHECK_EQ(fdw.regs[DWC3_DALEPENA / 4], 3);
    /* the event ring is inside the DMA window, whole bytes of it */
    u64 evt = fdw.regs[DWC3_GEVNTADRLO(0) / 4] | (u64)fdw.regs[DWC3_GEVNTADRHI(0) / 4] << 32;
    CHECK(evt >= cfg.iova_base && evt + DWC3_EVENT_BUFFERS_SIZE <= cfg.iova_base + cfg.dma_size);
    CHECK_EQ(fdw.regs[DWC3_GEVNTSIZ(0) / 4], DWC3_EVENT_BUFFERS_SIZE);
    /* DEPSTARTCFG, then SETEPCONFIG and SETTRANSFRESOURCE for EP0 OUT and IN, then SETUP started */
    CHECK_EQ(fdw.ncmd, 6);
    u32 ep[6] = {0, 0, 0, 1, 1, 0};
    u32 cmd[6] = {DWC3_DEPCMD_DEPSTARTCFG, DWC3_DEPCMD_SETEPCONFIG, DWC3_DEPCMD_SETTRANSFRESOURCE,
                  DWC3_DEPCMD_SETEPCONFIG, DWC3_DEPCMD_SETTRANSFRESOURCE, DWC3_DEPCMD_STARTTRANSFER};
    for (int i = 0; i < 6; i++) {
        CHECK_EQ(fdw.cmdlog[i][0], ep[i]);
        CHECK_EQ(fdw.cmdlog[i][1] & 0xf, cmd[i]);
    }
    CHECK_EQ(fdw.cmdlog[0][1] >> 16, 0); /* K9: StartNewConfig at init keeps parameter 0 */
    CHECK_EQ(d.ep[0].mps, 64); CHECK_EQ(d.ep[1].mps, 64);
}

TEST(poll_drains_event_ring) {
    setup();
    fake_dwc3_push_event(0x101); fake_dwc3_push_event(0x201);
    CHECK_EQ(fdw.regs[DWC3_GEVNTCOUNT(0) / 4], 8);
    fake_dwc3_drive(&d, 1);
    CHECK_EQ(d.stats.events, 2); CHECK_EQ(fdw.regs[DWC3_GEVNTCOUNT(0) / 4], 0);
}
