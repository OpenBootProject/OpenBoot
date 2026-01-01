// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The trackpad firmware load (owner binding 1): the five DockChannel bodies of the commit, byte for byte, the TP_WATCH verdict
 * table and the TP_LOADED flag. PROVEN reference: openboot/src/ui_mtp_probe.c tp_commit and the TP_WATCH branch of tp_tick as
 * they were before the helpers (bodies C1 02 / 95 02 00 01 <iova LE64> <len LE32> / 40 02 01 00.. / 40 02 01 02 00.. /
 * 40 02 01 02 01..; OK when touch_ready || touch_reports > 3, else after 5000 ms two AFE re-pulses, then give up). */
#include <string.h>
#include "dbg_test.h"
#include "mtfw_load.h"
#include "input_status.h"

TEST(mtfw_commit_bodies_exact) {
    u8 b[MTFW_BODIES][16];
    u32 n[MTFW_BODIES];
    memset(b, 0xAA, sizeof(b));
    memset(n, 0xAA, sizeof(n));
    /* the DART pool IOVA and the blob length of the proven M5 firmware (81388 bytes, check_mtfw.sh case 3) */
    CHECK_EQ(mtfw_commit_bodies(0x10000044000ULL, 81388, b, n), 5);
    static const u8 want0[2] = {0xC1, 0x02};
    static const u8 want1[16] = {0x95, 0x02, 0x00, 0x01, 0x00, 0x40, 0x04, 0x00, 0x00, 0x01, 0x00, 0x00, 0xEC, 0x3D, 0x01, 0x00};
    static const u8 want2[9] = {0x40, 0x02, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    static const u8 want3[9] = {0x40, 0x02, 0x01, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00};
    static const u8 want4[9] = {0x40, 0x02, 0x01, 0x02, 0x01, 0x00, 0x00, 0x00, 0x00};
    CHECK_EQ(n[0], 2);
    CHECK_EQ(n[1], 16);
    CHECK_EQ(n[2], 9);
    CHECK_EQ(n[3], 9);
    CHECK_EQ(n[4], 9);
    CHECK_MEM(b[0], want0, sizeof(want0));
    CHECK_MEM(b[1], want1, sizeof(want1));
    CHECK_MEM(b[2], want2, sizeof(want2));
    CHECK_MEM(b[3], want3, sizeof(want3));
    CHECK_MEM(b[4], want4, sizeof(want4));
}

TEST(mtfw_commit_le_order) {
    u8 b[MTFW_BODIES][16];
    u32 n[MTFW_BODIES];
    CHECK_EQ(mtfw_commit_bodies(0x0123456789abcdefULL, 0x01020304u, b, n), MTFW_BODIES);
    static const u8 head[4] = {0x95, 0x02, 0x00, 0x01};
    static const u8 tail[12] = {0xef, 0xcd, 0xab, 0x89, 0x67, 0x45, 0x23, 0x01, 0x04, 0x03, 0x02, 0x01};
    CHECK_EQ(n[1], 16);
    CHECK_MEM(b[1], head, sizeof(head));
    CHECK_MEM(b[1] + 4, tail, sizeof(tail));
}

TEST(mtfw_watch_table) {
    /* the hardware record "mtfw: load ok (0 touch reports, 194 ms after upload)": ready with no report */
    CHECK_EQ(mtfw_watch(1, 0, 0, 0), MTFW_W_OK);
    CHECK_EQ(mtfw_watch(0, 4, 0, 0), MTFW_W_OK);
    CHECK_EQ(mtfw_watch(0, 3, 5000, 0), MTFW_W_WAIT);
    CHECK_EQ(mtfw_watch(0, 3, 0, 0), MTFW_W_WAIT);
    CHECK_EQ(mtfw_watch(0, 0, 5001, 0), MTFW_W_REPULSE);
    CHECK_EQ(mtfw_watch(0, 0, 5001, 1), MTFW_W_REPULSE);
    CHECK_EQ(mtfw_watch(0, 0, 5001, 2), MTFW_W_GIVEUP);
    CHECK_EQ(mtfw_watch(1, 0, 9999, 2), MTFW_W_OK);
    CHECK_EQ(mtfw_watch(0, 4, 9999, 2), MTFW_W_OK);
    /* a non-zero touch_ready is ready (the source tested it as a truth value), and u32 elapsed wraps as now_ms - g_tp_t did */
    CHECK_EQ(mtfw_watch(0x80000000u, 0, 0, 0), MTFW_W_OK);
    CHECK_EQ(mtfw_watch(0, 0, 0xFFFFFFFFu, 2), MTFW_W_GIVEUP);
    CHECK_EQ(MTFW_W_WAIT, 0);
    CHECK_EQ(MTFW_W_OK, 1);
    CHECK_EQ(MTFW_W_REPULSE, 2);
    CHECK_EQ(MTFW_W_GIVEUP, 3);
    CHECK_EQ(MTFW_WATCH_MS, 5000);
    CHECK_EQ(MTFW_REPULSES, 2);
    CHECK_EQ(MTFW_READY_REPORTS, 3);
}

TEST(mtfw_tp_loaded_only_ok) {
    CHECK_EQ(INPUT_LOAD_OK, 1);
    CHECK_EQ(INPUT_LOAD_DRIVER_FAILED, 8);
    for (u32 load = 0; load <= INPUT_LOAD_DRIVER_FAILED; load++)
        CHECK_EQ(mtfw_tp_loaded_flag(load), load == INPUT_LOAD_OK ? 1u : 0u);
    CHECK_EQ(mtfw_tp_loaded_flag(0xFFFFFFFFu), 0);
}
