// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The monitor of a DBG_GADGET=0 image (docs/debug-channel.md, the DBG_GADGET=0 paragraph): `kis`, `usb` and `wait tadfu` answer that there is no gadget, `info` says so and prints the
 * native state's line without the gadget's counters, and no command asks for the gadget (this group links no dwc3 and no KIS channel code). */
#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "fake_mem.h"
#include "dbg/dbg_mon.h"
#include "dbg/dbg_region.h"
#include "dbg/dbg_util.h"

#define RING_BASE 0x10023500000ULL

static lifeline_log_t ring;
static struct dbg_mbox mbox;
static struct dbg_stall stall;
static struct dbg_dwc3 usb;
static struct dbg_link kis;
static struct dbg_console con;
static u32 crashes, redisarm;
static struct dbg_mon mon;
static char text[8192];

static const char *run(const char *line)
{
    struct dbg_mon_out o = {text, 0, sizeof text};

    CHECK_EQ(mon_exec(&mon, line, &o, fake_now), MON_OK);
    text[o.len] = 0;
    return text;
}

static void start(void)
{
    memset(&mbox, 0, sizeof mbox);
    memset(&ring, 0, sizeof ring);
    mbox.cfg.dram[0] = (struct dbg_dram_range){RING_BASE, LIFELINE_LOG_SIZE};
    mbox.cfg.n_dram = 1;
    mon_init(&mon, &(struct dbg_mon_env){.mbox = &mbox, .usb = &usb, .link = &kis, .con = &con, .stall = &stall, .ring = &ring, .crashes = &crashes,
                                         .wdt_redisarm = &redisarm, .mbox_timeout_ms = 5000});
}

TEST(nogadget_kis_usb_and_wait_tadfu_say_there_is_none) {
    start();
    CHECK(strstr(run("kis tadfu"), "no gadget in this image (DBG_GADGET=0)"));
    CHECK(strstr(run("kis tadfu"), "no gadget in this image (DBG_GADGET=0)"));
    CHECK(strstr(run("usb"), "no gadget in this image (DBG_GADGET=0)"));
    CHECK(strstr(run("usb reset"), "no gadget in this image (DBG_GADGET=0)"));
    CHECK(strstr(run("wait tadfu"), "no gadget in this image (DBG_GADGET=0)"));
}

TEST(nogadget_info_has_no_gadget_counters) {
    start();
    run("info");
    CHECK(strstr(text, "usb: no gadget in this image (DBG_GADGET=0)\n"));
    CHECK(strstr(text, "kis:"));
    CHECK(!strstr(text, "frames="));
    CHECK(!strstr(text, "configured="));
}

TEST(nogadget_other_waits_still_work) {
    start();
    mbox.main_stage = DBG_STAGE_MAINLOOP;
    CHECK(strstr(run("wait mainloop"), "wait: reached"));
}
