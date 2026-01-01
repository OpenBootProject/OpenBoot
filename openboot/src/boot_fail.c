/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "boot_fail.h"

enum fail_next boot_fail_next(u8 code, enum hold_verdict hold, bool launched, u8 fails)
{
    if (hold != HOLD_DARK)
        return launched ? FAIL_STAY : FAIL_MENU;
    switch (code) {
        case BOOT_E2_NVME_DOWN:
        case BOOT_E4_FATAL_EARLY:
        case BOOT_E5_FATAL_LATE:
            return FAIL_RESTART;
        case BOOT_E3_NOTHING_STARTED:
            /* A launched guest has no menu to go to (the main core is a guest vCPU): a failure after the launch must restart and be counted, or the
             * vCPU parks for good and BOOT_FAILS_TO_MENU is never reached. Before the launch the menu is the second stop. */
            return (launched || fails < 1) ? FAIL_RESTART : FAIL_MENU;
        case BOOT_E8_NO_RECORD:
        default: /* E1, E6, E8, and a code this table does not know: stop where a person can read it */
            return FAIL_MENU;
    }
}

bool boot_fail_from_firmware(u64 hvc_code, u8 *code, const char **text)
{
    switch (hvc_code) {
        case BOOT_FW_NOTHING_STARTED:
            *code = BOOT_E3_NOTHING_STARTED;
            *text = "firmware: nothing started";
            return true;
        case BOOT_FW_LOADER_RETURNED:
            *code = BOOT_E3_NOTHING_STARTED; /* a loader that came back is a start that did not hold: restart, count, the menu at the third */
            *text = "firmware: loader returned";
            return true;
        case BOOT_FW_NO_RECORD:
            *code = BOOT_E8_NO_RECORD;
            *text = "firmware: boot ended, no record";
            return true;
        default:
            return false;
    }
}

bool boot_fail_kernel_up(u64 vbar, u32 cpus_on, u32 total)
{
    return (vbar >> 48) == 0xffff && cpus_on + 1 >= total;
}

bool boot_fail_next_count(u8 code, u8 fails, char *val, u32 cap)
{
    u8 n = fails >= 15 ? 15 : fails + 1;
    u32 i = 0;

    if (code != BOOT_E2_NVME_DOWN && code != BOOT_E3_NOTHING_STARTED && code != BOOT_E4_FATAL_EARLY)
        return false;
    if (cap < (n >= 10 ? 6u : 5u)) /* "E4:2" or "E4:12" and the NUL */
        return false;
    val[i++] = 'E';
    val[i++] = (char)('0' + code);
    val[i++] = ':';
    if (n >= 10)
        val[i++] = (char)('0' + n / 10);
    val[i++] = (char)('0' + n % 10);
    val[i] = 0;
    return true;
}

bool boot_fail_clear_on_reset(bool kernel_up_60s, u8 fails)
{
    return kernel_up_60s && fails > 0;
}
