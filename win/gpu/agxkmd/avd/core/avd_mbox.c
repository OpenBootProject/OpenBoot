// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* avdkmd core: M3 start and the mailbox round trip (T3.2 steps 11-15). Polling only; every wait is bounded. */
#include "avd_core.h"

#define MS 1000u

u32 avd_mcpu_start(struct avd_dev *d, struct avd_result *res)
{
    u32 i, v, last = 0;
    u64 pio;
    avd_begin(d, res);
    if (d->state != AVD_S_FW)
        return avd_refuse(d, AVD_ST_ORDER, "refused: MCPU_START needs FW_LOAD passed");
    if (!avd_live_power_check(d))
        return avd_fail(d, AVD_ST_POWER, 1, "AVD_SYS is no longer on (live PS read)");

    /* step 11 */
    d->m3_touched = 1;
    avd_m3_halt_writes(d);
    avd_wr(d, R_INBOX0, 1);
    avd_wr(d, R_INBOX1, 1);
    avd_wr(d, R_OUTBOX, 1);
    avd_wr(d, R_OTHER_MBOX_EN, 1);
    v = avd_rd(d, R_INT_B);
    avd_wr(d, R_INT_B, v | 0x8);
    avd_wr(d, R_MCPU_CTL, 1);

    /* step 12: M3 ready flag, 2 s */
    if (!avd_poll(d, R_M3_READY, 0xffffffffu, 1, 200, 10 * MS, &last)) {
        avd_rd(d, R_MCPU_CTL);
        for (i = 0; i < 8; i++)
            avd_log(d, AVD_LK_INFO, AVD_INFO_SRAM_WORD, avd_rd_quiet(d, M3_DATA + 4ull * i));
        return avd_fail(d, AVD_ST_TIMEOUT, 12, "M3 ready flag did not reach 1 in 2 s; M3 halted, power words restored");
    }

    /* step 13: initAvdWrap */
    pio = AVD_B + 0x1070000;
    avd_wr(d, R_PIODMA_PIORD_LO, (u32)(pio >> 4));
    avd_wr(d, R_PIODMA_PIORD_HI, (u32)(pio >> 36));
    d->state = AVD_S_M3_UP;
    avd_msg(d, "M3 ready (0x10a8090 == 1), initAvdWrap done");
    return avd_finish(d, AVD_ST_OK);
}

u32 avd_start_cmd(struct avd_dev *d, struct avd_result *res)
{
    u32 i, last = 0, off, w0, ack;
    static const u8 dma_idx[] = {0, 2, 3, 4, 10, 12, 13, 14, 20, 22, 23, 24, 30, 32, 33, 34};
    u32 dma[40];
    avd_begin(d, res);
    if (d->state != AVD_S_M3_UP)
        return avd_refuse(d, AVD_ST_ORDER, "refused: START_CMD needs MCPU_START passed and no start command sent yet");
    if (!avd_live_power_check(d))
        return avd_fail(d, AVD_ST_POWER, 1, "AVD_SYS is no longer on (live PS read)");

    /* step 14: record (type 0 = start, client 0), ConfigureDMA, doorbell */
    for (i = 0; i < 24; i++)
        avd_wr_quiet(d, M3_CMD_RING + 4ull * i, 0); /* word0 = clientID << 22 = 0 */
    avd_log(d, AVD_LK_WRITE, M3_CMD_RING, 0);
    for (i = 0; i < 40; i++)
        dma[i] = 0;
    for (i = 0; i < sizeof(dma_idx); i++)
        dma[dma_idx[i]] = 0x04000000u | ((0u & 0xffu) << 16); /* DSID 0 */
    for (i = 0; i < 40; i++)
        avd_wr_quiet(d, M3_CFGDMA + 4ull * i, dma[i]);
    avd_log(d, AVD_LK_WRITE, M3_CFGDMA, dma[0]);
    if (!avd_poll(d, R_INBOX0, 0x10000u, 0, 100, 100, &last))
        return avd_fail(d, AVD_ST_TIMEOUT, 14, "inbox 0 stays full; M3 halted, power words restored");
    avd_wr(d, R_INBOX0_DATA, AVD_CMD_DOORBELL_OFF);

    /* step 15: reply, 100 ms */
    if (!avd_poll(d, R_OUTBOX, 0x20000u, 0, 100, 1 * MS, &last))
        return avd_fail(d, AVD_ST_TIMEOUT, 15, "no reply in the outbox in 100 ms; M3 halted, power words restored");
    off = avd_rd(d, R_OUTBOX_DATA);
    avd_log(d, AVD_LK_INFO, AVD_INFO_REPLY_OFF, off);
    if (off < 0x1094000u || off + 20 > 0x10a6000u || (off & 3)) {
        avd_wr(d, R_INT_CLR, 8);
        return avd_fail(d, AVD_ST_REPLY, 15, "reply offset outside the data SRAM; M3 halted, power words restored");
    }
    w0 = avd_rd(d, AVD_B + off);
    for (i = 1; i < 5; i++)
        avd_rd(d, AVD_B + off + 4ull * i);
    ack = (w0 >> 5) & 0xf;
    avd_log(d, AVD_LK_INFO, AVD_INFO_REPLY_W0, w0);
    avd_log(d, AVD_LK_INFO, AVD_INFO_REPLY_ACK, ack);
    avd_wr(d, R_INT_CLR, 8);
    if ((w0 & 0x1f) != 0 || (w0 >> 22) != 0)
        return avd_fail(d, AVD_ST_REPLY, 15, "reply word0 is not type 0 / client 0; M3 halted, power words restored");
    if (ack != 0) {
        res->flags |= AVD_FL_WARN;
        avd_msg(d, "A2 gate passed; reply ack field is not 0 (see log)");
    } else {
        avd_msg(d, "A2 gate passed: M3 ready and start-command round trip ok");
    }
    d->state = AVD_S_STARTED;
    d->ring_q = 1; /* the start command used ring slot 0 */
    d->seq = 0;
    return avd_finish(d, AVD_ST_OK);
}
