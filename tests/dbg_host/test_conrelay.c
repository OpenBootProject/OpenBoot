// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The tick console relay's pure decisions (el2_con_relay_core.c). */
#include "dbg_test.h"
#include "dbg/dbg_dockch.h"
#include "el2_con_relay_core.h"

TEST(relay_takes_min) {
    CHECK_EQ(con_relay_take(1000, 64, 256), 64);
    CHECK_EQ(con_relay_take(10, 2048, 256), 10);
    CHECK_EQ(con_relay_take(5000, 2048, 256), 256);
}

TEST(relay_zero_when_tx_full) {
    struct con_relay r = {0};

    CHECK_EQ(con_relay_take(5000, 0, 256), 0);
    CHECK_EQ(con_relay_plan(&r, 100, 65472, 0, 256), 0);
    CHECK_EQ(r.pos, 0); /* nothing moved: the bytes wait in the ring */
    CHECK_EQ(r.sent, 0);
}

TEST(relay_counts_overrun) {
    struct con_relay r = {0};

    r.started = true;
    r.pos = 0;
    CHECK_EQ(con_relay_plan(&r, 100000, 65472, 2048, 256), 256);
    CHECK_EQ(r.lost, 100000 - 65472);
    CHECK_EQ(r.overruns, 1);
    CHECK_EQ(r.pos, 100000 - 65472); /* resumes at the oldest byte that is still in the ring */
    con_relay_note_overrun(&r, 5);
    CHECK_EQ(r.lost, 100000 - 65472 + 5);
    CHECK_EQ(r.overruns, 2);
}

TEST(relay_first_call_starts_one_backlog_back) {
    struct con_relay r = {0};

    CHECK_EQ(con_relay_plan(&r, 300, 65472, 2048, 256), 256); /* a short ring: from the start */
    CHECK_EQ(r.pos, 0);
    con_relay_done(&r, 256);
    CHECK_EQ(r.pos, 256);
    CHECK_EQ(r.sent, 256);
    struct con_relay q = {0};
    CHECK_EQ(con_relay_plan(&q, 20000, 65472, 2048, 256), 256);
    CHECK_EQ(q.pos, 20000 - CON_RELAY_BACKLOG);
    CHECK_EQ(q.overruns, 0);
}

TEST(relay_follows_a_restarted_ring) {
    struct con_relay r = {0};

    r.started = true;
    r.pos = 9000;
    CHECK_EQ(con_relay_plan(&r, 120, 65472, 2048, 256), 0); /* a new generation cleared the ring */
    CHECK_EQ(r.pos, 120);
    CHECK_EQ(con_relay_plan(&r, 150, 65472, 2048, 256), 30);
}

/* finding 1: one writer. No debug core may serve the monitor on the FIFO while the relay writes it. */
TEST(relay_gate_single_writer) {
    CHECK_EQ(con_relay_gate(true, 0x288e28000ULL, true), CRG_DBG_SERVING); /* a serving debug core stops the relay even when everything else is ready */
    CHECK_EQ(con_relay_gate(false, 0x288e28000ULL, true), CRG_DBG_SERVING);
    CHECK_EQ(con_relay_gate(true, 0x288e28000ULL, false), CRG_RUN);
    CHECK_EQ(con_relay_gate(true, 0, false), CRG_NO_BASE); /* no mapped node: nothing to write */
    CHECK_EQ(con_relay_gate(false, 0x288e28000ULL, false), CRG_NOT_NATIVE); /* not latched native: the host reads no ch-0 */
}

TEST(relay_gate_counts_what_stopped_it) {
    struct con_relay r = {0};

    con_relay_note_gate(&r, CRG_RUN); /* a run is not a stop */
    con_relay_note_gate(&r, CRG_DBG_SERVING);
    con_relay_note_gate(&r, CRG_DBG_SERVING);
    con_relay_note_gate(&r, CRG_NOT_NATIVE);
    CHECK_EQ(r.gated[CRG_RUN], 0);
    CHECK_EQ(r.gated[CRG_DBG_SERVING], 2);
    CHECK_EQ(r.gated[CRG_NOT_NATIVE], 1);
    CHECK_EQ(r.gated[CRG_NO_BASE], 0);
}

/* finding 3: TX_FREE is read & 0xfff; the upper bits are not a count */
TEST(relay_tx_room_masks_the_register) {
    CHECK_EQ(CON_RELAY_TX_FREE_MASK, DOCKCH_TX_FREE_MASK);
    CHECK_EQ(con_relay_tx_room(0x1000), 0); /* only a high bit set: the FIFO has no room */
    CHECK_EQ(con_relay_tx_room(0xfffff001), 1);
    CHECK_EQ(con_relay_tx_room(0x0abc), 0xabc);
    /* garbage in the high bits does not widen the burst past the budget either */
    CHECK_EQ(con_relay_take(5000, con_relay_tx_room(0xdead0040), 256), 0x40);
}

/* finding 1: a tick that finds the FIFO lock taken goes on and counts; nothing is written */
TEST(relay_lock_skip_counts) {
    struct con_relay r = {0};

    CHECK(!con_relay_lock_admit(&r, false));
    CHECK(!con_relay_lock_admit(&r, false));
    CHECK(con_relay_lock_admit(&r, true));
    CHECK_EQ(r.lock_skips, 2);
    CHECK_EQ(r.sent, 0);
}
