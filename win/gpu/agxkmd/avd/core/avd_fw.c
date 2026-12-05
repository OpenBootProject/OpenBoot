// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* avdkmd core: firmware copy (T3.2 step 9). The blob comes from the caller (a file read by the driver at run time); it is checked before any
 * hardware access: size 61432, SP 0x10012000, reset 0x275. A bad blob is an input error: nothing was touched, so nothing is restored. */
#include "avd_core.h"

static u32 le32(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }

u32 avd_fw_load(struct avd_dev *d, const u8 *blob, u32 size, struct avd_result *res)
{
    u32 i, nw, bad = 0;
    avd_begin(d, res);
    if (d->state != AVD_S_INIT && d->state != AVD_S_FW)
        return avd_refuse(d, AVD_ST_ORDER, "refused: FW_LOAD needs INIT passed (M3 halted) and the M3 not started");
    if (!blob || size != AVD_FW_SIZE)
        return avd_refuse(d, AVD_ST_FW, "firmware refused: size is not 61432");
    if (le32(blob) != AVD_FW_SP || le32(blob + 4) != AVD_FW_RESET)
        return avd_refuse(d, AVD_ST_FW, "firmware refused: vector table is not SP 0x10012000 / reset 0x275");
    if (!avd_live_power_check(d))
        return avd_fail(d, AVD_ST_POWER, 1, "AVD_SYS is no longer on (live PS read)");
    nw = size / 4;
    for (i = 0; i < nw; i++)
        avd_wr_quiet(d, M3_CODE + 4ull * i, le32(blob + 4ull * i));
    for (; i < M3_SRAM_WORDS; i++)
        avd_wr_quiet(d, M3_CODE + 4ull * i, 0);
    avd_log(d, AVD_LK_INFO, AVD_INFO_FW_WORDS, nw);
    for (i = 0; i < M3_SRAM_WORDS; i++) {
        u32 want = i < nw ? le32(blob + 4ull * i) : 0;
        u32 got = avd_rd_quiet(d, M3_CODE + 4ull * i);
        if (got != want) {
            if (bad < 8) {
                avd_log(d, AVD_LK_MISMATCH, M3_CODE + 4ull * i, got);
                avd_log(d, AVD_LK_INFO, AVD_INFO_EXPECTED, want);
            }
            bad++;
        }
    }
    avd_log(d, AVD_LK_INFO, AVD_INFO_TUN_MISMATCH, bad);
    avd_log(d, AVD_LK_READ, M3_CODE, avd_rd_quiet(d, M3_CODE));
    avd_log(d, AVD_LK_READ, M3_CODE + 4, avd_rd_quiet(d, M3_CODE + 4));
    if (bad)
        return avd_fail(d, AVD_ST_VERIFY, 9, "code SRAM read-back mismatch; power words restored");
    d->state = AVD_S_FW;
    avd_msg(d, "firmware copied and verified (all 0x4800 words)");
    return avd_finish(d, AVD_ST_OK);
}
