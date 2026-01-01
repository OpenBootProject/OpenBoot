// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* mutant (c): the hook is there, but the parked core touches the MTP again after the claim */
static void __attribute__((noreturn)) park(void)
{
    u32 wakes;

    for (;;) {
        wait_wfi(&wakes);
        ui_mtp_service(ui_clock_ms());
        el2_usbpt_kick_poll();
        cpuperf_svc_hook();
    }
}
