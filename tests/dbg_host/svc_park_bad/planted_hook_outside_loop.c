// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* mutant (b): the hook runs once before the loop, not between the waits */
static void __attribute__((noreturn)) park(void)
{
    u32 wakes;

    cpuperf_svc_hook();
    for (;;) {
        wait_wfi(&wakes);
        el2_usbpt_kick_poll();
    }
}
