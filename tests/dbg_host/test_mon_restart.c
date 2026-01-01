// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The monitor's `reboot` in an SMC_RESTART image (dbg_mon.c run_action under CPUPERF_RAISE): the answer, then 100 ms later the guard request RESTART (cpuperf_greq.h)
 * to the guard's host, then the debug core's own watchdog write as the net: 400 ms after the request when no host took it (no ack, or a refusal), 3 s after the claim
 * when the host did and the SoC is still up. `reboot wdt` is the watchdog alone. The group includes test_mon.c for its fixture. */
#include "test_mon.c"
#include "cpuperf_greq.h"

TEST(mon_reboot_asks_the_guard_host_first_and_says_so)
{
    start();
    CHECK_STR(qrcmd_out("reboot"), "rebooting (SMC restart first, watchdog fallback)\n");
    CHECK_EQ(mbox.guard_req, 0);  /* the answer goes out first, nothing is posted yet */
    tick(99);
    CHECK_EQ(mbox.guard_req, 0);
    CHECK_EQ(nwdt_writes, 0);
    tick(1);
    CHECK_EQ(cpuperf_greq_seq(mbox.guard_req), 1);
    CHECK_EQ(cpuperf_greq_kind(mbox.guard_req), CPUPERF_GREQ_RESTART);
    CHECK_EQ(nwdt_writes, 0);     /* the watchdog does not run with the request out */
}

TEST(mon_reboot_without_a_host_falls_back_to_the_watchdog_400ms_after_the_request)
{
    start();
    qrcmd_out("reboot");
    tick(100);
    tick(399);
    CHECK_EQ(nwdt_writes, 0);
    tick(1);
    CHECK_EQ(nwdt_writes, 3); /* the debug core's own reboot, whatever the main core is doing */
    CHECK(wdt_writes[0].off == WDT_B0_TIMEOUT1 && wdt_writes[0].val == 0x100000);
    CHECK(wdt_writes[1].off == WDT_B0_CMD1 && wdt_writes[1].val == 0);
    CHECK(wdt_writes[2].off == WDT_B0_GO && wdt_writes[2].val == 4);
}

TEST(mon_reboot_with_a_host_that_has_the_restart_waits_3s_then_the_net)
{
    start();
    qrcmd_out("reboot");
    tick(100);
    mbox.guard_ack = cpuperf_greq_pack(1, CPUPERF_GREQ_RESTART, CPUPERF_GREQ_RC_RESTARTING); /* the host took it and is restarting the platform */
    tick(400);
    CHECK_EQ(nwdt_writes, 0);     /* no watchdog from this core while the host restarts */
    tick(2999);
    CHECK_EQ(nwdt_writes, 0);
    tick(1);
    CHECK_EQ(nwdt_writes, 3);     /* still alive 3 s after the claim: the net */
}

TEST(mon_reboot_with_a_host_that_has_no_restart_is_the_watchdog_at_the_claim_check)
{
    start();
    qrcmd_out("reboot");
    tick(100);
    mbox.guard_ack = cpuperf_greq_pack(1, CPUPERF_GREQ_RESTART, CPUPERF_GREQ_RC_NO_RESTART);
    tick(399);
    CHECK_EQ(nwdt_writes, 0);
    tick(1);
    CHECK_EQ(nwdt_writes, 3);
}

TEST(mon_reboot_ignores_an_ack_of_an_older_request)
{
    start();
    mbox.guard_ack = cpuperf_greq_pack(1, CPUPERF_GREQ_BIAS, 0); /* a bias request's ack from before */
    mbox.guard_req = cpuperf_greq_pack(1, CPUPERF_GREQ_BIAS, 5);
    qrcmd_out("reboot");
    tick(100);
    CHECK_EQ(cpuperf_greq_seq(mbox.guard_req), 2); /* the restart is the next request of the word */
    CHECK_EQ(cpuperf_greq_kind(mbox.guard_req), CPUPERF_GREQ_RESTART);
    mbox.guard_ack = cpuperf_greq_pack(1, CPUPERF_GREQ_RESTART, CPUPERF_GREQ_RC_RESTARTING); /* seq 1 is not this request */
    tick(400);
    CHECK_EQ(nwdt_writes, 3);
}

TEST(mon_reboot_wdt_never_posts_a_request)
{
    start();
    CHECK_STR(qrcmd_out("reboot wdt"), "rebooting\n");
    tick(100);
    CHECK_EQ(mbox.guard_req, 0);
    CHECK_EQ(nwdt_writes, 3);
}

TEST(mon_reboot_without_a_wdt_bank_is_refused_and_posts_nothing)
{
    start();
    mbox.cfg.wdt_bank0 = 0;
    CHECK_STR(qrcmd_out("reboot"), "reboot: no WDT bank\n");
    tick(1000);
    CHECK_EQ(mbox.guard_req, 0);
}
