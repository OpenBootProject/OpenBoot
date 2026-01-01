/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/* Pure steps of the trackpad firmware load (owner binding 1): the DockChannel bodies of the commit and the TP_WATCH verdict.
 * No MMIO, no print; ui_mtp_probe.c sends the bodies (tp_send) and acts on the verdict. Host-tested in tests/dbg_host/test_mtfw_load.c. */

#include "mtfw_load.h"
#include "input_status.h"

/* PROVEN (ui_mtp_probe.c tp_commit before the extraction, hardware record "mtfw: load ok (0 touch reports, 194 ms after upload)"):
 * after C1 02 and the 95 02 00 01 <iova> <len> upload descriptor, these three 9-byte bodies in this order. */
static const u8 mtfw_enable[3][9] = {{0x40, 2, 1, 0, 0, 0, 0, 0, 0}, {0x40, 2, 1, 2, 0, 0, 0, 0, 0}, {0x40, 2, 1, 2, 1, 0, 0, 0, 0}};

UI_BX u32 mtfw_commit_bodies(u64 iova, u32 len, u8 body[MTFW_BODIES][16], u32 blen[MTFW_BODIES])
{
    body[0][0] = 0xC1;
    body[0][1] = 2;
    blen[0] = 2;
    body[1][0] = 0x95;
    body[1][1] = 2;
    body[1][2] = 0;
    body[1][3] = 1;
    for (u32 i = 0; i < 8; i++)
        body[1][4 + i] = (u8)(iova >> (8 * i));
    for (u32 i = 0; i < 4; i++)
        body[1][12 + i] = (u8)(len >> (8 * i));
    blen[1] = 16;
    for (u32 k = 0; k < 3; k++) {
        for (u32 i = 0; i < 9; i++)
            body[2 + k][i] = mtfw_enable[k][i];
        blen[2 + k] = 9;
    }
    return MTFW_BODIES;
}

UI_BX u32 mtfw_watch(u32 touch_ready, u32 touch_reports, u32 elapsed_ms, u32 tries)
{
    if (touch_ready || touch_reports > MTFW_READY_REPORTS)
        return MTFW_W_OK;
    if (elapsed_ms <= MTFW_WATCH_MS)
        return MTFW_W_WAIT;
    return tries < MTFW_REPULSES ? MTFW_W_REPULSE : MTFW_W_GIVEUP;
}

UI_BX u32 mtfw_tp_loaded_flag(u32 load)
{
    return load == INPUT_LOAD_OK ? 1 : 0;
}
