// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* mutant (a): the hook is gone from park(); the name survives only in this comment, which must not count: cpuperf_svc_hook(); */
static void __attribute__((noreturn)) park(void)
{
    u32 wakes;

    for (;;) {
        wait_wfi(&wakes);
        el2_usbpt_kick_poll();
        /* cpuperf_svc_hook(); */
    }
}
