// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The bounded re-enumeration of dbg_dwc3.c against the fake DWC3: no SET_CONFIGURATION within 2 s of a
 * connect pulses RUN_STOP, at most 5 times, and never once the host has configured the device. */
#include <string.h>
#include "dbg_test.h"
#include "fake_dwc3.h"
#include "fake_mem.h"
#include "dbg/dbg_dwc3.h"
#include "dbg/dbg_region.h"
#include "dbg/dbg_util.h"

#define MS 1000 /* fake_now ticks per millisecond */

static struct dbg_dwc3 d;
static struct dbg_dwc3_cfg cfg;
static u8 dma[DBG_DMA_SIZE] __attribute__((aligned(0x4000)));
static u8 b[64];

/* A driver the host has just connected to, with a trace cursor at the start. */
static u64 start(void)
{
    cfg = (struct dbg_dwc3_cfg){
        .regs = FAKE_DWC3_BASE,
        .iova_base = DBG_IOVA_BASE_DEFAULT,
        .dma = dma,
        .dma_size = sizeof dma,
        .tun = &dbg_cfgpage_default.tun,
    };
    fake_dwc3_reset(dma, cfg.iova_base, cfg.dma_size);
    fdw.run_stop_clear_allowed = true;
    CHECK_EQ(dwc3_init(&d, &cfg, fake_now), 0);
    fake_dwc3_attach(&d);
    fake_dwc3_bus_reset();
    fake_dwc3_drive(&d, 1);
    return dbg_trace_ring()->write_off;
}

/* Polls and watchdog ticks for ms; the host connects again whenever the pull-up came back. */
static void run_ms(u32 ms)
{
    u64 end = fake_now + (u64)ms * MS;
    int sets = fdw.run_stop_sets;

    while (fake_now < end) {
        fake_now += (u64)cfg.tun->wd_period_ms * MS;
        dwc3_poll(&d, fake_now);
        dwc3_watchdog(&d, fake_now);
        if (fdw.run_stop_sets != sets) {
            sets = fdw.run_stop_sets;
            fake_dwc3_bus_reset();
            fake_dwc3_drive(&d, 1);
        }
    }
}

static bool traced(u64 cur, const char *text)
{
    static char buf[1024];
    u32 n = dbg_ring_read(dbg_trace_ring(), &cur, buf, sizeof buf - 1);

    buf[n] = 0;
    return strstr(buf, text) != NULL;
}

static void set_configuration(void)
{
    u8 s[8] = {0x00, 9, 1};

    CHECK_EQ(fake_dwc3_setup(s, b, sizeof b), 0);
    CHECK(dwc3_configured(&d));
}

TEST(reenum_pulses_when_unconfigured) {
    u64 cur = start();
    int sets = fdw.run_stop_sets;

    run_ms(1990);
    CHECK_EQ(fdw.run_stop_sets, sets); /* not yet */
    run_ms(20);
    CHECK_EQ(fdw.run_stop_sets, sets + 1);
    CHECK_EQ(d.reenum_tries, 1);
    CHECK(traced(cur, "re-enumerate 1/5"));
}

TEST(reenum_stops_after_configure) {
    int sets;

    start();
    run_ms(1000);
    set_configuration();
    sets = fdw.run_stop_sets;
    run_ms(10000);
    CHECK_EQ(fdw.run_stop_sets, sets);
    CHECK_EQ(d.reenum_tries, 0);

    fake_dwc3_bus_reset(); /* the host enumerates again and does not configure */
    fake_dwc3_drive(&d, 1);
    CHECK(!dwc3_configured(&d));
    run_ms(10000);
    CHECK_EQ(fdw.run_stop_sets, sets);
    CHECK_EQ(d.reenum_tries, 0);
}

TEST(reenum_capped_at_five) {
    u64 cur = start();
    int sets = fdw.run_stop_sets;

    run_ms(20000);
    CHECK_EQ(fdw.run_stop_sets, sets + 5);
    CHECK_EQ(d.reenum_tries, 5);
    CHECK(traced(cur, "re-enumerate 5/5"));
    CHECK(!traced(cur, "re-enumerate 6/5"));
}

TEST(reenum_retries_when_the_restart_fails) {
    int sets;

    start();
    sets = fdw.run_stop_sets;
    fdw.csftrst_stuck = true; /* the bring-up stops before RUN_STOP: no CONNECTDONE follows */
    run_ms(2100);
    CHECK_EQ(d.reenum_tries, 1);
    CHECK_EQ(fdw.run_stop_sets, sets);
    CHECK(d.restart_pending);
    fdw.csftrst_stuck = false;
    run_ms(1100);
    CHECK_EQ(d.reenum_tries, 1); /* the pending restart brought the link back, not a second try */
    CHECK_EQ(fdw.run_stop_sets, sets + 1);
    CHECK(!d.restart_pending);
    run_ms(2100);
    CHECK_EQ(d.reenum_tries, 2); /* the window the new CONNECTDONE opened */
}

TEST(reenum_window_closes_on_disconnect) {
    start();
    run_ms(1000);
    fake_dwc3_disconnect();
    fake_dwc3_drive(&d, 1);
    run_ms(10000);
    CHECK_EQ(d.reenum_tries, 0);

    fake_dwc3_bus_reset(); /* the cable is back */
    fake_dwc3_drive(&d, 1);
    run_ms(2100);
    CHECK_EQ(d.reenum_tries, 1);
}

TEST(restart_failure_while_configured_is_retried) {
    u64 cur = start();
    int sets;

    set_configuration();
    sets = fdw.run_stop_sets;
    fdw.csftrst_stuck = true; /* `monitor usb reset` on a configured link, and the bring-up fails */
    CHECK_EQ(dwc3_restart(&d, fake_now), DWC3_ETIMEDOUT);
    CHECK(d.restart_pending);
    CHECK_EQ(fdw.run_stop_sets, sets);
    run_ms(3000);
    CHECK_EQ(fdw.run_stop_sets, sets); /* it keeps trying while the core is stuck */
    CHECK(d.stats.restarts >= 3);
    CHECK(traced(cur, "restart retry failed"));

    fdw.csftrst_stuck = false;
    run_ms(2000);
    CHECK_EQ(fdw.run_stop_sets, sets + 1);
    CHECK(!d.restart_pending);
    CHECK_EQ(d.reenum_tries, 0); /* reenum_tick never took part */
}

TEST(restart_ends_the_transfers_while_the_core_runs) {
    int ended = 0;

    start();
    set_configuration();
    fdw.ncmd = 0;
    CHECK_EQ(dwc3_restart(&d, fake_now), 0);
    for (int i = 0; i < fdw.ncmd; i++)
        ended += fdw.cmdlog[i][0] == 2 && (fdw.cmdlog[i][1] & 0xf) == DWC3_DEPCMD_ENDTRANSFER;
    CHECK_EQ(ended, 1); /* the OUT transfer */
    CHECK_EQ(fdw.endxfer_halted, 0);
}

TEST(restart_waits_for_the_core_to_halt) {
    u64 cur = start();
    u64 t = fake_now, normal, stuck;

    CHECK_EQ(dwc3_restart(&d, fake_now), 0);
    normal = fake_now - t;
    CHECK(!traced(cur, "did not halt"));

    fdw.halt_stuck = true;
    t = fake_now;
    CHECK_EQ(dwc3_restart(&d, fake_now), 0); /* the bring-up goes on after the bounded wait */
    stuck = fake_now - t;
    CHECK(stuck >= normal + (u64)cfg.tun->cmd_wait_ms * MS / 2);
    CHECK(traced(cur, "did not halt"));
}

TEST(dark_never_sets_run_stop) {
    cfg = (struct dbg_dwc3_cfg){
        .regs = FAKE_DWC3_BASE,
        .iova_base = DBG_IOVA_BASE_DEFAULT,
        .dma = dma,
        .dma_size = sizeof dma,
        .tun = &dbg_cfgpage_default.tun,
        .dark = 1,
    };
    fake_dwc3_reset(dma, cfg.iova_base, cfg.dma_size);
    CHECK_EQ(dwc3_init(&d, &cfg, fake_now), 0);
    fake_dwc3_attach(&d);
    run_ms(5000);
    CHECK_EQ(fdw.run_stop_sets, 0);
    CHECK_EQ(fdw.regs[DWC3_DCTL / 4] & DWC3_DCTL_RUN_STOP, 0);
    CHECK_EQ(dwc3_restart(&d, fake_now), 0); /* `monitor usb reset` does not light the port either */
    CHECK_EQ(fdw.run_stop_sets, 0);
}
