// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The built-in input status page: ABI offsets, report capture into the rings, and the pure verdicts. */
#include <string.h>
#include "dbg_test.h"
#include "dbg/dbg_mbox.h"
#include "dbg/dbg_mon.h"
#include "fake_mem.h"
#include "input_ring.h"
#include "spin_wait.h"

static struct input_status st;

static void fresh(void)
{
    input_status_init(&st, MTFW_NONE, 0, 0);
}

/* payload = {flags lo, hi, len lo, hi, 0, 0, 0, 0, body...} */
static u32 pl(u8 *out, u32 flags, u32 len, const u8 *body, u32 body_n)
{
    memset(out, 0, 8);
    out[0] = flags & 0xff;
    out[1] = flags >> 8;
    out[2] = len & 0xff;
    out[3] = len >> 8;
    memcpy(out + 8, body, body_n);
    return 8 + body_n;
}

TEST(abi_offsets_are_fixed) {
    CHECK_EQ(offsetof(struct input_status, ignored), 108);
    CHECK_EQ(offsetof(struct input_status, uncaptured), 112);
    CHECK_EQ(offsetof(struct input_status, cmd), 128);
    CHECK_EQ(offsetof(struct input_status, key), 384);
    CHECK_EQ(offsetof(struct input_status, touch), 6528);
    CHECK(offsetof(struct dbg_mbox, input_status) > offsetof(struct dbg_mbox, zc_state));
}

TEST(capture_keyboard_report_goes_to_key_ring) {
    static const u8 body[9] = {0x01, 0x02, 0x00, 0x04, 0, 0, 0, 0, 0};
    u8 p[64], zero[55] = {0};

    fresh();
    CHECK_EQ(input_capture(&st, 2, p, pl(p, 0, 9, body, 9), 100), INPUT_RING_KEY);
    CHECK_EQ(st.key_head, 1);
    CHECK_EQ(st.key[0].h.seq, 1);
    CHECK_EQ(st.key[0].h.t_ms, 100);
    CHECK_EQ(st.key[0].h.iface, 2);
    CHECK_EQ(st.key[0].h.len, 9);
    CHECK_EQ(st.key[0].h.report_len, 9);
    CHECK_EQ(st.key[0].h.flags, 0);
    CHECK_MEM(st.key[0].data, body, 9);
    CHECK_MEM(st.key[0].data + 9, zero, 55);
}

TEST(capture_routes_stm_and_actuator_to_key_ring) {
    static const u8 body[1] = {7};
    u8 p[16];

    fresh();
    CHECK_EQ(input_capture(&st, 3, p, pl(p, 0, 1, body, 1), 1), INPUT_RING_KEY);
    CHECK_EQ(input_capture(&st, 4, p, pl(p, 0, 1, body, 1), 2), INPUT_RING_KEY);
    CHECK_EQ(st.key_head, 2);
}

TEST(capture_touch_frame_keeps_every_finger) {
    u8 body[128], p[8 + 128];

    fresh();
    memset(body, 0, sizeof(body));
    body[22] = 3;
    for (int i = 0; i < 3; i++)
        body[38 + 30 * i + 4] = 100 + i;
    CHECK_EQ(input_capture(&st, 1, p, pl(p, 0, 128, body, 128), 5), INPUT_RING_TOUCH);
    CHECK_EQ(st.touch_head, 1);
    CHECK_EQ(st.touch[0].h.len, 128);
    CHECK_MEM(st.touch[0].data, body, 128);
}

TEST(capture_truncates_oversize_reports) {
    static u8 body[600], p[8 + 600];

    fresh();
    memset(body, 0xa5, sizeof(body));
    CHECK_EQ(input_capture(&st, 2, p, pl(p, 0, 100, body, 100), 1), INPUT_RING_KEY);
    CHECK_EQ(st.key[0].h.len, 64);
    CHECK_EQ(st.key[0].h.report_len, 100);
    CHECK_EQ(st.key[0].h.flags, INPUT_REC_TRUNC);
    CHECK_MEM(st.key[0].data, body, 64);
    CHECK_EQ(input_capture(&st, 1, p, pl(p, 0, 600, body, 600), 1), INPUT_RING_TOUCH);
    CHECK_EQ(st.touch[0].h.len, 544);
    CHECK_EQ(st.touch[0].h.flags, INPUT_REC_TRUNC);
    CHECK_EQ(st.touch[0].h.report_len, 600);
    CHECK_MEM(st.touch[0].data, body, 544);
}

TEST(capture_ignores_non_reports) {
    static const u8 body[32] = {0};
    u8 p[64];

    fresh();
    CHECK_EQ(input_capture(&st, 2, p, 7, 1), INPUT_RING_NONE);
    CHECK_EQ(st.uncaptured, 1);
    CHECK_EQ(input_capture(&st, 2, p, pl(p, 0, 20, body, 8), 1), INPUT_RING_NONE);
    CHECK_EQ(st.uncaptured, 2);
    CHECK_EQ(input_capture(&st, 2, p, pl(p, 0x80, 4, body, 4), 1), INPUT_RING_NONE);
    CHECK_EQ(input_capture(&st, 5, p, pl(p, 0x40, 4, body, 4), 1), INPUT_RING_NONE); /* flags win over the iface */
    CHECK_EQ(st.uncaptured, 4);
    CHECK_EQ(st.ignored, 0);
    CHECK_EQ(input_capture(&st, 0, p, pl(p, 0, 4, body, 4), 1), INPUT_RING_NONE);
    CHECK_EQ(st.ignored, 1);
    CHECK_EQ(input_capture(&st, 5, p, pl(p, 0, 4, body, 4), 1), INPUT_RING_NONE);
    CHECK_EQ(st.ignored, 2);
    CHECK_EQ(st.uncaptured, 4);
    CHECK_EQ(st.key_head, 0);
    CHECK_EQ(st.touch_head, 0);
}

TEST(capture_counts_each_drop_in_its_own_counter) {
    static const u8 body[9] = {0x01, 0x02, 0x00, 0x04, 0, 0, 0, 0, 0};
    u8 p[32];
    static struct input_status before;

    fresh();
    input_capture(&st, 2, p, pl(p, 0x40, 9, body, 9), 1); /* non-zero flags */
    CHECK_EQ(st.uncaptured, 1);
    CHECK_EQ(st.ignored, 0);
    CHECK_EQ(st.key_head, 0);
    memcpy(&before, &st, sizeof st);
    input_capture(&st, 5, p, pl(p, 0, 9, body, 9), 2); /* iface 5 */
    CHECK_EQ(st.ignored, 1);
    CHECK_EQ(st.uncaptured, 1);
    CHECK_EQ(st.key_head, 0);
    CHECK_EQ(st.touch_head, 0);
    CHECK_MEM(st.key, before.key, sizeof st.key);
    CHECK_MEM(st.touch, before.touch, sizeof st.touch);
}

TEST(capture_wraps_and_marks_overwritten) {
    static const u8 body[1] = {1};
    u8 p[16];

    fresh();
    for (int i = 0; i < 65; i++)
        input_capture(&st, 2, p, pl(p, 0, 1, body, 1), i);
    CHECK_EQ(st.key_head, 65);
    CHECK(!input_rec_live(&st.key[0].h, 0));
    CHECK(input_rec_live(&st.key[0].h, 64));
    CHECK(input_rec_live(&st.key[1].h, 1));
    CHECK_EQ(st.key[0].h.t_ms, 64);
    CHECK_EQ(st.key[0].data[0], 1);
}

TEST(capture_reused_slot_tail_is_zeroed) {
    static u8 big[60], one[1] = {9};
    u8 p[80], zero[63] = {0};

    fresh();
    memset(big, 0xff, sizeof(big));
    memset(st.key, 0xee, sizeof(st.key)); /* a page that was not zero */
    input_capture(&st, 2, p, pl(p, 0, 60, big, 60), 1);
    for (int i = 0; i < 64; i++)
        input_capture(&st, 2, p, pl(p, 0, 1, one, 1), 2 + i);
    CHECK_EQ(st.key[0].data[0], 9);
    CHECK_MEM(st.key[0].data + 1, zero, 63);
    CHECK_EQ(st.key[0].h.len, 1);
}

TEST(rec_stable_accepts_only_unchanged_live_seq) {
    CHECK(input_rec_stable(5, 5, 4));
    CHECK(!input_rec_stable(5, 69, 4)); /* torn: seq changed during the copy */
    CHECK(!input_rec_stable(0, 0, 4)); /* being rewritten */
    CHECK(!input_rec_stable(0, 0, 0xffffffffULL)); /* idx 2^32-1 would expect the rewrite mark */
    CHECK(!input_rec_stable(69, 69, 4)); /* stale: the slot holds another record */
}

TEST(mtfw_verdict_ok_corrupt_none) {
    CHECK_EQ(mtfw_verdict((const u8 *)"abc", 3, 0x352441c2), MTFW_OK);
    CHECK_EQ(mtfw_verdict((const u8 *)"abc", 3, 0x352441c3), MTFW_CORRUPT);
    CHECK_EQ(mtfw_verdict((const u8 *)"abc", 2, 0x352441c2), MTFW_CORRUPT);
    CHECK_EQ(mtfw_verdict(NULL, 0, 0), MTFW_NONE);
}

TEST(settle_verdict_table) {
    static const struct {
        u8 d, booted, kbd, tp;
        u32 el, want;
    } t[] = {
        {MTP_D_RUN, 2, 1, MTP_TP_DONE, 0, INPUT_SETTLE_DONE},
        {MTP_D_RUN, 2, 1, MTP_TP_GIVEUP, 0, INPUT_SETTLE_DONE},
        {MTP_D_RUN, 2, 1, MTP_TP_WATCH, 1000, INPUT_SETTLE_WAIT},
        {MTP_D_RUN, 2, 0, MTP_TP_DONE, 1000, INPUT_SETTLE_WAIT},
        {MTP_D_RUN, 1, 1, MTP_TP_DONE, 0, INPUT_SETTLE_WAIT},
        {MTP_D_RUN, 2, 1, MTP_TP_WATCH, 30000, INPUT_SETTLE_DONE},
        {MTP_D_RUN, 2, 0, MTP_TP_WATCH, 30000, INPUT_SETTLE_DONE},
        {MTP_D_RUN, 1, 0, MTP_TP_OFF, 30000, INPUT_SETTLE_DONE},
        {MTP_D_START, 0, 0, MTP_TP_OFF, 30000, INPUT_SETTLE_FAIL},
        {MTP_D_FAIL, 0, 0, MTP_TP_OFF, 0, INPUT_SETTLE_FAIL},
        {MTP_D_HOLD, 0, 0, MTP_TP_OFF, 0, INPUT_SETTLE_FAIL},
        {MTP_D_MAP, 0, 0, MTP_TP_OFF, 100, INPUT_SETTLE_WAIT},
    };

    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        struct mtp_snapshot m = {.dstate = t[i].d, .tp = t[i].tp, .kbd_ready = t[i].kbd, .booted = t[i].booted};

        CHECK_EQ(input_settle_verdict(&m, t[i].el, 30000), t[i].want);
    }
}

/* C8-S1: input_mtp_up is the settle's "up" (the only state that ends a settle before its limit, with the trackpad done) and the records
 * gate; a D_RUN settle that reaches its limit without it still ends DONE, which is why D_RUN alone must not give the guest records. */
TEST(settle_up_is_input_mtp_up) {
    for (u8 d = MTP_D_OFF; d <= MTP_D_RUN; d++)
        for (u8 booted = 0; booted <= 2; booted++)
            for (u8 kbd = 0; kbd <= 1; kbd++) {
                struct mtp_snapshot m = {.dstate = d, .tp = MTP_TP_DONE, .kbd_ready = kbd, .booted = booted};
                bool up = d == MTP_D_RUN && booted == 2 && kbd;

                CHECK_EQ(input_mtp_up(&m), up);
                if (d != MTP_D_HOLD)
                    CHECK_EQ(input_settle_verdict(&m, 0, 30000) == INPUT_SETTLE_DONE, up);
                if (d == MTP_D_RUN)
                    CHECK_EQ(input_settle_verdict(&m, 30000, 30000), INPUT_SETTLE_DONE); /* up or not */
            }
}

TEST(pick_cpu_table) {
    bool alive[32];

    for (int i = 0; i < 32; i++)
        alive[i] = true;
    CHECK_EQ(input_pick_cpu(18, 0, 17, alive), 16);
    CHECK_EQ(input_pick_cpu(18, 16, 17, alive), 15);
    CHECK_EQ(input_pick_cpu(18, 0, -1, alive), 17);
    alive[16] = false;
    CHECK_EQ(input_pick_cpu(18, 0, 17, alive), 15);
    alive[16] = true;
    CHECK_EQ(input_pick_cpu(2, 0, 1, alive), -1);
    CHECK_EQ(input_pick_cpu(1, 0, -1, alive), -1);
    CHECK_EQ(input_pick_cpu(4, 0, 9, alive), 3); /* dbg_idx past ncpus is ignored */
}

TEST(cmd_poll_acks_unsupported_and_stops_at_unwritten) {
    fresh();
    st.cmd_head = 3;
    st.cmd[0].seq = 1;
    st.cmd[0].kind = INPUT_CMD_KBD_BACKLIGHT;
    st.cmd[1].seq = 2;
    st.cmd[1].kind = INPUT_CMD_KBD_BACKLIGHT;
    st.cmd[2].seq = 0;
    CHECK_EQ(input_cmd_poll(&st), 2);
    CHECK_EQ(st.cmd_tail, 2);
    CHECK_EQ(st.cmd[0].status, INPUT_CMD_UNSUPPORTED);
    CHECK_EQ(st.cmd[1].status, INPUT_CMD_UNSUPPORTED);
    CHECK_EQ(st.cmd_unsupported, 2);
    st.cmd[2].seq = 3;
    CHECK_EQ(input_cmd_poll(&st), 1);
    CHECK_EQ(st.cmd_tail, 3);
    CHECK_EQ(input_cmd_poll(&st), 0);
}

TEST(load_names_cover_driver_failed) {
    CHECK_STR(input_load_name(INPUT_LOAD_DRIVER_FAILED), "driver failed");
    CHECK_STR(input_load_name(INPUT_LOAD_DRIVER_FAILED + 1), "?");
}

TEST(names_cover_every_state) {
    CHECK_STR(input_load_name(INPUT_LOAD_NOT_AT_LAUNCH), "not finished at launch");
    CHECK_STR(input_mtp_name(MTP_D_RUN), "run");
    CHECK_STR(input_tp_name(9), "?");
    CHECK_STR(input_state_name(INPUT_STATE_SERVICED), "serviced");
    CHECK_STR(input_state_name(INPUT_STATE_STARTING), "starting");
    CHECK_STR(input_state_name(INPUT_STATE_FAULTED), "faulted");
    CHECK_STR(input_state_name(INPUT_STATE_HANDED), "handed");
    CHECK_STR(input_state_name(7), "?");
    CHECK_STR(input_idle_name(INPUT_IDLE_NONE), "none");
    CHECK_STR(input_idle_name(INPUT_IDLE_SPIN), "spin");
    CHECK_STR(input_idle_name(INPUT_IDLE_WFI), "wfi");
    CHECK_STR(input_idle_name(3), "?");
    CHECK_STR(input_snap_name(INPUT_SNAP_XMIN), "xmin");
    CHECK_STR(input_snap_name(INPUT_SNAP_PMAX), "pmax");
    CHECK_STR(input_snap_name(INPUT_SNAPS), "?");
}

TEST(snap_and_stats_stability_rules) {
    CHECK(input_snap_stable(2, 2));
    CHECK(!input_snap_stable(0, 0)); /* never written, or being rewritten */
    CHECK(!input_snap_stable(2, 3));
    CHECK(input_stats_stable(4, 4));
    CHECK(!input_stats_stable(5, 5)); /* the writer is inside the update */
    CHECK(!input_stats_stable(4, 6));
}

/* ---- the stage B1 evidence: counters, logs, ranges, snapshots ---- */
TEST(ext_offsets_are_fixed) {
    CHECK_EQ(offsetof(struct input_status, ext), 153984);
    CHECK_EQ(sizeof(struct input_status), 247040);
    CHECK_EQ(offsetof(struct input_ext, core), 64);
    CHECK_EQ(offsetof(struct input_ext, keys), 144);
    CHECK_EQ(offsetof(struct input_ext, touch), 192);
    CHECK_EQ(offsetof(struct input_ext, trans_head), 448);
    CHECK_EQ(offsetof(struct input_ext, snap), 512);
    CHECK_EQ(offsetof(struct input_ext, trans), 3968);
    CHECK_EQ(offsetof(struct input_ext, keylog), 77696);
    CHECK_EQ(offsetof(struct input_ext, other), 89984);
    CHECK_EQ(sizeof(struct input_ext), 93056);
    CHECK_EQ(INPUT_STATUS_VERSION, 4);
    CHECK_EQ(sizeof(struct input_core_stats), 80);
    CHECK_EQ(sizeof(struct input_tick_stats), 32);
    CHECK_EQ(offsetof(struct input_status, cmd), 128);
    CHECK_EQ(offsetof(struct input_status, key), 384);
    CHECK_EQ(offsetof(struct input_status, touch), 6528);
}

/* A 0x75 touch body of 38 + 30 * n bytes; finger i: x s16 at +4, y s16 at +6, m u16 at +18, p u16 at +26. */
static u32 tf(u8 *body, u8 n, u8 b23, const s16 (*xy)[2], const u16 *m, const u16 *p)
{
    u32 len = INPUT_TOUCH_HDR + INPUT_TOUCH_FINGER * n;

    memset(body, 0, len);
    body[0] = 0x75;
    body[22] = n;
    body[23] = b23;
    for (u32 i = 0; i < n; i++) {
        u8 *f = body + INPUT_TOUCH_HDR + INPUT_TOUCH_FINGER * i;

        f[4] = xy[i][0] & 0xff, f[5] = (u16)xy[i][0] >> 8;
        f[6] = xy[i][1] & 0xff, f[7] = (u16)xy[i][1] >> 8;
        f[18] = m[i] & 0xff, f[19] = m[i] >> 8;
        f[26] = p[i] & 0xff, f[27] = p[i] >> 8;
    }
    return len;
}

static u32 cap_touch(const u8 *body, u32 len, u32 t)
{
    u8 p[8 + 600];

    return input_capture(&st, 1, p, pl(p, 0, len, body, len), t);
}

/* n 1 (100,-200) m300 p120; then n 2 (-5,7) m10 p5 and (900,50) m20 p400 */
static void feed_touch_stats(void)
{
    static const s16 xy1[1][2] = {{100, -200}}, xy2[2][2] = {{-5, 7}, {900, 50}};
    static const u16 m1[1] = {300}, p1[1] = {120}, m2[2] = {10, 20}, p2[2] = {5, 400};
    u8 b[128];

    cap_touch(b, tf(b, 1, 0, xy1, m1, p1), 1);
    cap_touch(b, tf(b, 2, 0, xy2, m2, p2), 2);
}

TEST(init_sets_stats_extremes) {
    fresh();
    CHECK_EQ(st.ext.touch.x_min, 0x7fff);
    CHECK_EQ(st.ext.touch.x_max, -32768);
    CHECK_EQ(st.ext.touch.y_min, 0x7fff);
    CHECK_EQ(st.ext.touch.y_max, -32768);
    CHECK_EQ(st.ext.touch.hdr_min[37], 0xff);
    CHECK_EQ(st.ext.touch.fin_min[29], 0xff);
    CHECK_EQ(st.ext.trans_head, 0);
    CHECK_EQ(st.ext.stats_seq, 0);
}

TEST(stats_seq_is_even_after_each_capture) {
    static const u8 body[1] = {7};
    u8 p[16];

    fresh();
    input_capture(&st, 2, p, pl(p, 0, 1, body, 1), 1);
    CHECK_EQ(st.ext.stats_seq, 2);
    input_capture(&st, 9, p, pl(p, 0, 1, body, 1), 1);
    input_capture(&st, 2, p, 3, 1);
    CHECK_EQ(st.ext.stats_seq, 6);
}

TEST(ifc_counts_reports_and_other_per_iface) {
    static const u8 body[9] = {1, 0, 0, 4, 0, 0, 0, 0, 0};
    u8 p[32];

    fresh();
    CHECK_EQ(input_capture(&st, 2, p, pl(p, 0, 9, body, 9), 1), INPUT_RING_KEY);
    CHECK_EQ(st.ext.ifc[2].reports, 1);
    CHECK_EQ(input_capture(&st, 0, p, pl(p, 0x80, 4, body, 4), 2), INPUT_RING_NONE);
    CHECK_EQ(st.ext.ifc[0].other, 1);
    CHECK_EQ(st.uncaptured, 1);
    CHECK_EQ(input_capture(&st, 9, p, pl(p, 0, 9, body, 9), 3), INPUT_RING_NONE);
    CHECK_EQ(st.ext.ifc[7].reports, 1);
    CHECK_EQ(st.ignored, 1);
    CHECK_EQ(input_capture(&st, 2, p, 7, 4), INPUT_RING_NONE);
    CHECK_EQ(st.ext.ifc[2].other, 1);
    CHECK_EQ(st.ext.ifc[2].reports, 1);
}

TEST(other_log_dedupes_and_counts) {
    static const u8 body[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    static u8 body2[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    u8 p[32];

    fresh();
    input_capture(&st, 0, p, pl(p, 0x80, 8, body, 8), 10);
    input_capture(&st, 0, p, pl(p, 0x80, 8, body, 8), 20);
    CHECK_EQ(st.ext.other_head, 1);
    CHECK_EQ(st.ext.other[0].count, 2);
    CHECK_EQ(st.ext.other[0].t_first, 10);
    CHECK_EQ(st.ext.other[0].t_last, 20);
    CHECK_EQ(st.ext.other[0].flags, 0x80);
    CHECK_EQ(st.ext.other[0].len, 8);
    CHECK_EQ(st.ext.other[0].size, 16);
    CHECK_EQ(st.ext.other[0].iface, 0);
    CHECK_EQ(st.ext.other[0].seq, 1);
    CHECK_EQ(st.ext.other[0].data[8], 1);
    CHECK_EQ(st.ext.other[0].data[15], 8);
    body2[1] = 9;
    input_capture(&st, 0, p, pl(p, 0x80, 8, body2, 8), 30);
    CHECK_EQ(st.ext.other_head, 2);
    CHECK_EQ(st.ext.other[1].seq, 2);
    CHECK_EQ(st.ext.other[1].count, 1);
}

TEST(other_log_keeps_ignored_short_and_long_frames) {
    static u8 body[40];
    u8 p[8 + 40];

    fresh();
    for (u32 i = 0; i < sizeof body; i++)
        body[i] = i;
    input_capture(&st, 5, p, pl(p, 0, 32, body, 32), 1); /* ignored iface, size 40: only 24 bytes are kept */
    CHECK_EQ(st.ext.other_head, 1);
    CHECK_EQ(st.ext.other[0].size, 40);
    CHECK_EQ(st.ext.other[0].iface, 5);
    CHECK_EQ(st.ext.other[0].data[23], 15); /* payload byte 23 = body[15] */
    input_capture(&st, 2, p, 3, 2); /* 3 bytes: no inner header to decode */
    CHECK_EQ(st.ext.other_head, 2);
    CHECK_EQ(st.ext.other[1].size, 3);
    CHECK_EQ(st.ext.other[1].flags, 0);
    CHECK_EQ(st.ext.other[1].len, 0);
    CHECK_EQ(st.ext.stats_seq, 4);
}

TEST(keylog_dedupes_and_wraps) {
    static const u8 a[2] = {0xa0, 0}, b[2] = {0xb0, 0};
    u8 d[2], p[16];

    fresh();
    input_capture(&st, 2, p, pl(p, 0, 2, a, 2), 1);
    input_capture(&st, 2, p, pl(p, 0, 2, b, 2), 2);
    input_capture(&st, 2, p, pl(p, 0, 2, a, 2), 3);
    CHECK_EQ(st.ext.keylog_head, 2);
    for (int i = 0; i < 128; i++) {
        d[0] = i, d[1] = 1;
        input_capture(&st, 2, p, pl(p, 0, 2, d, 2), 4 + i);
    }
    CHECK_EQ(st.ext.keylog_head, 130);
    input_capture(&st, 2, p, pl(p, 0, 2, a, 2), 200);
    CHECK_EQ(st.ext.keylog_head, 131);
    CHECK_EQ(st.ext.keylog[130 % 128].h.seq, 131);
    CHECK_EQ(st.ext.keylog[130 % 128].data[0], 0xa0);
    CHECK_EQ(st.ext.keylog[130 % 128].h.t_ms, 200);
    CHECK_EQ(st.key_head, 132);
}

TEST(keylog_dedupe_sees_past_the_stored_bytes) {
    static u8 a[100], b[100];
    u8 p[8 + 100];

    fresh();
    memset(a, 0x33, sizeof a);
    memcpy(b, a, sizeof b);
    b[80] = 0x34; /* same first 64 bytes, differs beyond the slot */
    input_capture(&st, 2, p, pl(p, 0, 100, a, 100), 1);
    input_capture(&st, 2, p, pl(p, 0, 100, b, 100), 2);
    input_capture(&st, 2, p, pl(p, 0, 100, a, 100), 3);
    CHECK_EQ(st.ext.keylog_head, 2);
    CHECK_EQ(st.ext.keylog[0].h.flags, INPUT_REC_TRUNC);
    CHECK_EQ(st.key_head, 3);
}

TEST(key_stats_collect_usages_mods_vendor) {
    static const u8 body[10] = {0x01, 0x02, 0x00, 0x04, 0x3a, 0, 0, 0, 0, 0x02};
    u8 p[32];

    fresh();
    input_capture(&st, 2, p, pl(p, 0, 10, body, 10), 1);
    CHECK(st.ext.keys.usage_seen[0x04 / 8] & 1 << (0x04 % 8));
    CHECK(st.ext.keys.usage_seen[0x3a / 8] & 1 << (0x3a % 8));
    CHECK(!(st.ext.keys.usage_seen[0x05 / 8] & 1 << (0x05 % 8)));
    CHECK_EQ(st.ext.keys.mods_or, 0x02);
    CHECK_EQ(st.ext.keys.vendor_or, 0x02);
}

TEST(key_stats_ignore_other_ids_and_short_reports) {
    static const u8 id2[10] = {0x02, 0xff, 0, 0x04, 0, 0, 0, 0, 0, 0xff}, shortk[8] = {1, 0xff, 0, 5, 0, 0, 0, 0};
    u8 p[32];

    fresh();
    input_capture(&st, 2, p, pl(p, 0, 10, id2, 10), 1);
    input_capture(&st, 2, p, pl(p, 0, 8, shortk, 8), 2);
    input_capture(&st, 3, p, pl(p, 0, 8, (const u8[8]){1, 0xff, 0, 6, 0, 0, 0, 0}, 8), 3);
    CHECK_EQ(st.ext.keys.mods_or, 0);
    CHECK_EQ(st.ext.keys.vendor_or, 0);
    CHECK_EQ(st.ext.keys.usage_seen[0], 0);
    CHECK_EQ(st.ext.keys.usage_seen[0x04 / 8], 0);
}

TEST(touch_stats_ranges_hist_and_bytes) {
    fresh();
    feed_touch_stats();
    CHECK_EQ(st.ext.touch.x_min, -5);
    CHECK_EQ(st.ext.touch.x_max, 900);
    CHECK_EQ(st.ext.touch.y_min, -200);
    CHECK_EQ(st.ext.touch.y_max, 50);
    CHECK_EQ(st.ext.touch.m_max, 300);
    CHECK_EQ(st.ext.touch.p_max, 400);
    CHECK_EQ(st.ext.touch.n_max, 2);
    CHECK_EQ(st.ext.touch.n_hist[1], 1);
    CHECK_EQ(st.ext.touch.n_hist[2], 1);
    CHECK_EQ(st.ext.touch.frames75, 2);
    CHECK_EQ(st.ext.touch.hdr_min[22], 1);
    CHECK_EQ(st.ext.touch.hdr_max[22], 2);
    CHECK_EQ(st.ext.touch.fin_min[26], 5);
}

TEST(stats_fingers_bounded_by_len) {
    static const s16 xy[1][2] = {{50, 60}};
    static const u16 m[1] = {1}, p[1] = {2};
    u8 b[128], q[8 + 128];

    fresh();
    tf(b, 1, 0, xy, m, p);
    b[22] = 16;
    cap_touch(b, 68, 1);
    CHECK_EQ(st.ext.touch.n_hist[15], 1);
    CHECK_EQ(st.ext.touch.n_max, 16);
    CHECK_EQ(st.ext.touch.x_min, 50);
    CHECK_EQ(st.ext.touch.x_max, 50);
    memset(b, 0, sizeof b);
    b[0] = 0x75;
    b[22] = 200;
    CHECK_EQ(input_capture(&st, 1, q, pl(q, 0, 38, b, 38), 2), INPUT_RING_TOUCH);
    CHECK_EQ(st.ext.touch.n_max, 200);
    CHECK_EQ(st.ext.touch.n_hist[15], 2);
    CHECK_EQ(st.ext.touch.x_min, 50);
    CHECK_EQ(st.ext.touch.x_max, 50);
    CHECK_EQ(st.ext.touch.p_max, 2);
}

TEST(stats_fingers_beyond_the_stored_bytes_still_count) {
    static u8 b[38 + 30 * 20];
    u8 q[8 + sizeof b];

    fresh();
    memset(b, 0, sizeof b);
    b[0] = 0x75;
    b[22] = 20;
    b[38 + 30 * 19 + 4] = 0x2c, b[38 + 30 * 19 + 5] = 0x01; /* finger 19 (past the 544 stored bytes): x 300 */
    CHECK_EQ(input_capture(&st, 1, q, pl(q, 0, sizeof b, b, sizeof b), 1), INPUT_RING_TOUCH);
    CHECK_EQ(st.touch[0].h.len, 544);
    CHECK_EQ(st.ext.touch.x_max, 300);
}

TEST(empty_touch_report_reads_no_stale_byte) {
    u8 p[16];

    fresh();
    CHECK_EQ(input_capture(&st, 1, p, pl(p, 0, 0, p, 0), 1), INPUT_RING_TOUCH);
    CHECK_EQ(st.ext.touch.frames_other, 1);
    CHECK_EQ(st.ext.touch.frames75, 0);
}

TEST(touch_snapshots_follow_extremes) {
    fresh();
    feed_touch_stats();
    CHECK_EQ(st.ext.snap[INPUT_SNAP_XMIN].h.seq, 2);
    CHECK_EQ(st.ext.snap[INPUT_SNAP_XMIN].h.len, 98);
    CHECK_EQ(st.ext.snap[INPUT_SNAP_XMIN].h.t_ms, 2);
    CHECK_MEM(st.ext.snap[INPUT_SNAP_XMIN].data, st.touch[1].data, 98);
    CHECK_MEM(st.ext.snap[INPUT_SNAP_PMAX].data, st.touch[1].data, 98);
    CHECK_EQ(st.ext.snap[INPUT_SNAP_PMAX].h.seq, 2);
    CHECK_EQ(st.ext.snap[INPUT_SNAP_NMAX].h.seq, 2);
    CHECK_EQ(st.ext.snap[INPUT_SNAP_XMAX].h.seq, 2);
    CHECK_EQ(st.ext.snap[INPUT_SNAP_YMAX].h.seq, 2);
    CHECK_EQ(st.ext.snap[INPUT_SNAP_YMIN].h.seq, 1); /* the second frame did not lower y */
    CHECK_MEM(st.ext.snap[INPUT_SNAP_YMIN].data, st.touch[0].data, 68);
}

TEST(transitions_log_n_and_b23_changes) {
    static const s16 xy[2][2] = {{1, 2}, {3, 4}};
    static const u16 m[2] = {1, 1}, p[2] = {1, 1};
    static const struct { u8 n, b23; } seq[] = {{0, 0}, {1, 0}, {1, 0}, {2, 0}, {2, 1}, {0, 0}};
    u8 b[128];

    fresh();
    for (u32 i = 0; i < sizeof(seq) / sizeof(seq[0]); i++)
        cap_touch(b, tf(b, seq[i].n, seq[i].b23, xy, m, p), 10 + i);
    CHECK_EQ(st.ext.trans_head, 4);
    CHECK_EQ(st.ext.trans[0].h.seq, 1);
    CHECK_EQ(st.ext.trans[0].h.t_ms, 11);
    CHECK_EQ(st.ext.trans[0].data[22], 1);
    CHECK_EQ(st.ext.trans[3].h.seq, 4);
    CHECK_EQ(st.ext.trans[3].h.t_ms, 15);
    CHECK_EQ(st.ext.trans[3].data[22], 0);
    CHECK_EQ(st.ext.trans[2].data[23], 1);
    CHECK_EQ(st.touch_head, 6);
}

TEST(non_75_touch_reports_counted_other) {
    static const u8 body[2] = {0x60, 0x02};
    u8 p[16];

    fresh();
    CHECK_EQ(input_capture(&st, 1, p, pl(p, 0, 2, body, 2), 1), INPUT_RING_TOUCH);
    CHECK_EQ(st.ext.touch.frames_other, 1);
    CHECK_EQ(st.ext.touch.frames75, 0);
    CHECK_EQ(st.ext.touch.n_max, 0);
    CHECK_EQ(st.touch_head, 1);
    CHECK_EQ(st.ext.trans_head, 0);
}

/* ---- monitor input: read-only reader of the status page on the debug core ---- */
#define INPUT_BASE 0x20010000ULL
#define MS         1000 /* fake_now ticks per millisecond */

static struct dbg_mbox mbox;
static struct dbg_mon mon;
static char text[0x10000];

static int run(const char *line)
{
    struct dbg_mon_out o = {text, 0, sizeof text};
    int rc;

    memset(text, 0, sizeof text);
    rc = mon_exec(&mon, line, &o, fake_now);
    text[o.len] = 0;
    return rc;
}

static void mon_start(bool field)
{
    static bool mapped;

    if (!mapped) {
        fake_mem_map(INPUT_BASE, &st, sizeof st);
        mapped = true;
    }
    memset(&mbox, 0, sizeof mbox);
    mbox.input_status = field ? INPUT_BASE : 0;
    fake_now = 10000 * MS;
    fake_now_step = 0;
    mon_init(&mon, &(struct dbg_mon_env){.mbox = &mbox});
}

static u32 count(const char *needle)
{
    u32 n = 0;

    for (const char *p = text; (p = strstr(p, needle)); p++)
        n++;
    return n;
}

TEST(mon_input_not_running) {
    mon_start(false);
    CHECK_EQ(run("input"), MON_OK);
    CHECK_STR(text, "input: not running\n");
}

TEST(mon_input_bad_magic) {
    mon_start(true);
    memset(&st, 0, sizeof st);
    CHECK_EQ(run("input"), MON_ERR);
    CHECK_STR(text, "input: bad magic 0x0\n");
}

TEST(mon_input_read_fault_is_reported) {
    mon_start(true);
    mbox.input_status = 0x7ff00000ULL; /* not mapped */
    CHECK_EQ(run("input"), MON_ERR);
    CHECK(strstr(text, "fault ESR 0x") == text);
}

TEST(mon_input_prints_state_and_key_report) {
    static const u8 body[9] = {0x01, 0x02, 0x00, 0x04, 0, 0, 0, 0, 0};
    u8 p[32];

    mon_start(true);
    fresh();
    input_status_init(&st, MTFW_OK, 81388, 0x6282d8d8);
    st.state = INPUT_STATE_SERVICED;
    st.cpu = 16;
    st.settle_ms = 640;
    st.core_hb = 1234;
    st.core_hb_t = fake_now - 5 * MS;
    st.mtp_state = MTP_D_RUN;
    st.tp_state = MTP_TP_DONE;
    st.kbd_ready = 2;
    st.load = INPUT_LOAD_OK;
    CHECK_EQ(input_capture(&st, 2, p, pl(p, 0, 9, body, 9), 100), INPUT_RING_KEY);
    CHECK_EQ(run("input"), MON_OK);
    CHECK(strstr(text, "input: state serviced cpu 16 settle 640 ms hb 1234 age 5 ms\n"));
    CHECK(strstr(text, "input: frames 0 key 1 touch 0 desync 0 badcsum 0 rxmax 0 cmds 0 unsupported 0 ignored 0 uncaptured 0\n"));
    CHECK(strstr(text, "input: mtp run tp done keyboard ready mtfw ok 81388 bytes crc32 6282d8d8 load ok\n"));
    CHECK(strstr(text, "key[0] t=100 if2 len 9: 01 02 00 04 00 00 00 00 00 | mods 02 keys 04 00 00 00 00 00\n"));
}

/* The obhid claim (el2_obhid.h): the state name `handed` and, once claimed, ` claim <rc> at <ms> ms` on the state line only. */
TEST(mon_input_state_line_claim) {
    mon_start(true);
    fresh();
    input_status_init(&st, MTFW_OK, 81388, 0x6282d8d8);
    st.state = INPUT_STATE_HANDED;
    st.cpu = 16;
    st.settle_ms = 640;
    st.core_hb = 1234;
    st.core_hb_t = fake_now - 5 * MS;
    st.claimed = 1;
    st.claim_ms = 15432;
    st.claim_rc = 0;
    CHECK_EQ(run("input"), MON_OK);
    CHECK(strstr(text, "input: state handed cpu 16 settle 640 ms hb 1234 age 5 ms claim 0 at 15432 ms\n"));
    st.claim_rc = -3;
    st.core_hb_t = 0;
    CHECK_EQ(run("input"), MON_OK);
    CHECK(strstr(text, "input: state handed cpu 16 settle 640 ms hb 1234 age never claim -3 at 15432 ms\n"));
    CHECK_EQ(count(" claim "), 1);
    st.claimed = 0; /* not claimed: the line is the one it always was */
    CHECK_EQ(run("input"), MON_OK);
    CHECK(strstr(text, "input: state handed cpu 16 settle 640 ms hb 1234 age never\n"));
}

TEST(mon_input_prints_drop_counters) {
    static const u8 body[4] = {1, 2, 3, 4};
    u8 p[16];

    mon_start(true);
    fresh();
    input_capture(&st, 2, p, pl(p, 0x40, 4, body, 4), 1);
    input_capture(&st, 2, p, 5, 1);
    input_capture(&st, 5, p, pl(p, 0, 4, body, 4), 1);
    st.ignored += 3; /* oversize frames, counted by the driver */
    CHECK_EQ(run("input"), MON_OK);
    CHECK(strstr(text, " ignored 4 uncaptured 2\n"));
    CHECK_EQ(count("key["), 0);
}

TEST(mon_input_age_never_before_the_first_beat) {
    mon_start(true);
    fresh();
    CHECK_EQ(run("input"), MON_OK);
    CHECK(strstr(text, " hb 0 age never\n"));
    st.core_hb_t = fake_now - 2 * MS;
    CHECK_EQ(run("input"), MON_OK);
    CHECK(strstr(text, " hb 0 age 2 ms\n"));
}

TEST(mon_input_shows_truncated_reports) {
    static u8 body[600], p[8 + 600];

    mon_start(true);
    fresh();
    memset(body, 0x11, sizeof body);
    input_capture(&st, 2, p, pl(p, 0, 100, body, 100), 1);
    input_capture(&st, 1, p, pl(p, 0, 600, body, 600), 2);
    CHECK_EQ(run("input"), MON_OK);
    CHECK(strstr(text, " 11 11 ... trunc 100\n"));
    CHECK(strstr(text, "touch[0] t=2 len 544: 11 11 11 11 11 11 11 11 11 11 11 11 11 11 11 11 trunc 600\n"));
    CHECK_EQ(run("input raw key 0"), MON_OK);
    CHECK(strstr(text, "raw key[0] len 64 trunc 100\n"));
    CHECK_EQ(run("input raw touch 0"), MON_OK);
    CHECK(strstr(text, "raw touch[0] len 544 trunc 600\n"));
}

TEST(mon_input_raw_relative_index) {
    static const u8 b1[1] = {0xa1}, b2[1] = {0xa2};
    u8 p[16];

    mon_start(true);
    fresh();
    input_capture(&st, 2, p, pl(p, 0, 1, b1, 1), 1);
    input_capture(&st, 2, p, pl(p, 0, 1, b2, 1), 2);
    CHECK_EQ(run("input raw key -1"), MON_OK);
    CHECK_STR(text, "raw key[1] len 1\n  000: a2\n");
    CHECK_EQ(run("input raw key -2"), MON_OK);
    CHECK_STR(text, "raw key[0] len 1\n  000: a1\n");
    CHECK_EQ(run("input raw key -3"), MON_ERR);
    CHECK_STR(text, "raw key[-3] not captured yet\n");
    CHECK_EQ(run("input raw key -0"), MON_ERR);
    CHECK_EQ(run("input raw key -x"), MON_ERR);
    CHECK_EQ(run("input raw touch -1"), MON_ERR);
}

TEST(mon_input_decodes_touch_fingers) {
    u8 body[98], p[8 + 98];

    mon_start(true);
    fresh();
    memset(body, 0, sizeof body);
    body[0] = 0x75;
    body[22] = 2;
    body[23] = 0x01;
    /* finger 0 at 38: x 100, y -200, m 300 (u16 +18), p 120 (u16 +26) */
    body[38 + 4] = 100;
    body[38 + 6] = 0x38, body[38 + 7] = 0xff;
    body[38 + 18] = 300 & 0xff, body[38 + 19] = 300 >> 8;
    body[38 + 26] = 120;
    /* finger 1 at 68: x -5, y 7 */
    body[68 + 4] = 0xfb, body[68 + 5] = 0xff;
    body[68 + 6] = 7;
    CHECK_EQ(input_capture(&st, 1, p, pl(p, 0, 98, body, 98), 200), INPUT_RING_TOUCH);
    CHECK_EQ(run("input touch"), MON_OK);
    CHECK(strstr(text, "touch[0] t=200 len 98 id 75 n 2 b23 01 f0 100,-200 m300 p120 f1 -5,7 m0 p0\n"));
    CHECK_EQ(count("key["), 0);
}

TEST(mon_input_touch_other_id_and_short_frames) {
    u8 body[20], p[8 + 20];

    mon_start(true);
    fresh();
    for (u32 i = 0; i < sizeof body; i++)
        body[i] = 0xa0 + i;
    CHECK_EQ(input_capture(&st, 1, p, pl(p, 0, 20, body, 20), 7), INPUT_RING_TOUCH);
    CHECK_EQ(run("input touch"), MON_OK);
    CHECK(strstr(text, "touch[0] t=7 len 20: a0 a1 a2 a3 a4 a5 a6 a7 a8 a9 aa ab ac ad ae af\n"));
}

TEST(mon_input_marks_overwritten_slots) {
    static const u8 body[9] = {0x01, 0x02, 0x00, 0x04, 0, 0, 0, 0, 0};
    u8 p[32];

    mon_start(true);
    fresh();
    input_capture(&st, 2, p, pl(p, 0, 9, body, 9), 1);
    input_capture(&st, 2, p, pl(p, 0, 9, body, 9), 2);
    st.key[1].h.seq = 0;
    CHECK_EQ(run("input key 2"), MON_OK);
    CHECK(strstr(text, "key[1] overwritten\n"));
    CHECK(strstr(text, "key[0] t=1 "));
    CHECK(!strstr(text, "key[1] t="));
}

TEST(mon_input_raw_dumps_one_record) {
    static const u8 body[9] = {0x01, 0x02, 0x00, 0x04, 0, 0, 0, 0, 0};
    u8 p[32];

    mon_start(true);
    fresh();
    input_capture(&st, 2, p, pl(p, 0, 9, body, 9), 1);
    CHECK_EQ(run("input raw key 0"), MON_OK);
    CHECK_STR(text, "raw key[0] len 9\n  000: 01 02 00 04 00 00 00 00 00\n");
    CHECK_EQ(run("input raw key 1"), MON_ERR);
    CHECK_STR(text, "raw key[1] overwritten\n");
    CHECK_EQ(run("input raw touch 0"), MON_ERR);
    CHECK_STR(text, "raw touch[0] overwritten\n");
}

TEST(mon_input_raw_wraps_lines_at_32_bytes) {
    static u8 body[40], p[8 + 40];

    mon_start(true);
    fresh();
    for (u32 i = 0; i < sizeof body; i++)
        body[i] = i;
    input_capture(&st, 2, p, pl(p, 0, 40, body, 40), 1);
    CHECK_EQ(run("input raw key 0"), MON_OK);
    CHECK(strstr(text, "raw key[0] len 40\n  000: 00 01 02 "));
    CHECK(strstr(text, "1e 1f\n  020: 20 21 22 23 24 25 26 27\n"));
}

TEST(mon_input_caps_and_rejects) {
    static const u8 body[1] = {1};
    u8 p[16];

    mon_start(true);
    fresh();
    for (int i = 0; i < 70; i++)
        input_capture(&st, 2, p, pl(p, 0, 1, body, 1), i);
    CHECK_EQ(run("input key 1000"), MON_OK);
    CHECK_EQ(count("key["), 64);
    CHECK(strstr(text, "key[6] t=6 "));
    CHECK(strstr(text, "key[69] t=69 "));
    CHECK_EQ(run("input key"), MON_OK);
    CHECK_EQ(count("key["), 16);
    CHECK_EQ(run("input key x"), MON_ERR);
    CHECK_EQ(run("input mouse"), MON_ERR);
    CHECK_EQ(run("input key 1 2"), MON_ERR);
    CHECK_EQ(run("input raw key"), MON_ERR);
    CHECK_EQ(run("input raw key x"), MON_ERR);
    CHECK_EQ(run("input raw mouse 0"), MON_ERR);
}

TEST(mon_input_default_shows_both_rings) {
    static const u8 body[1] = {1};
    u8 p[16], f[98];

    mon_start(true);
    fresh();
    memset(f, 0, sizeof f);
    for (int i = 0; i < 20; i++)
        input_capture(&st, 2, p, pl(p, 0, 1, body, 1), i);
    for (int i = 0; i < 6; i++)
        input_capture(&st, 1, p, pl(p, 0, 20, f, 20), i);
    CHECK_EQ(run("input"), MON_OK);
    CHECK_EQ(count("key["), 16);
    CHECK_EQ(count("touch["), 4);
}

TEST(mon_input_never_writes_the_page) {
    static const u8 body[1] = {1};
    static struct input_status copy;
    u8 p[16];

    mon_start(true);
    fresh();
    input_capture(&st, 2, p, pl(p, 0, 1, body, 1), 1);
    memcpy(&copy, &st, sizeof st);
    run("input");
    run("input key 5");
    run("input raw key 0");
    CHECK_MEM(&copy, &st, sizeof st);
    run("input stats");
    run("input snap");
    run("input trans");
    run("input raw snap xmin");
    CHECK_MEM(&copy, &st, sizeof st);
}

TEST(mon_input_key_line_shows_vendor_byte) {
    static const u8 body[10] = {0x01, 0x00, 0x00, 0x3a, 0, 0, 0, 0, 0, 0x02};
    u8 p[32];

    mon_start(true);
    fresh();
    input_capture(&st, 2, p, pl(p, 0, 10, body, 10), 100);
    CHECK_EQ(run("input key"), MON_OK);
    CHECK(strstr(text, "| mods 00 keys 3a 00 00 00 00 00 vendor 02\n"));
}

TEST(mon_input_stats_lines) {
    static const u8 body[9] = {1, 0, 0, 4, 0, 0, 0, 0, 0};
    u8 p[32];

    mon_start(true);
    fresh();
    feed_touch_stats();
    input_capture(&st, 2, p, pl(p, 0, 9, body, 9), 3);
    input_capture(&st, 0, p, pl(p, 0x80, 8, body, 8), 4);
    CHECK_EQ(run("input stats"), MON_OK);
    CHECK(strstr(text, "input: ifaces if0 0/1 if1 2/0 if2 1/0 if3 0/0 if4 0/0 if5 0/0 if6 0/0 if7 0/0\n"));
    CHECK(strstr(text, "input: touch frames75 2 other 0 nmax 2 hist n1:1 n2:1\n"));
    CHECK(strstr(text, "input: touch x -5..900 y -200..50 mmax 300 pmax 400\n"));
    CHECK(strstr(text, "input: touch hdr 00:"));
    CHECK(strstr(text, " 22:01-02"));
    CHECK(strstr(text, "input: touch fin 00:"));
    CHECK(strstr(text, " 26:05-90")); /* p 400 = 0x190: low byte 0x90 */
    CHECK(strstr(text, "input: keys mods 00 vendor 00 usages 04 | keylog 1 other 1 trans 2\n"));
}

TEST(mon_input_stats_on_a_fresh_page) {
    mon_start(true);
    fresh();
    CHECK_EQ(run("input stats"), MON_OK);
    CHECK(strstr(text, "input: touch frames75 0 other 0 nmax 0 hist\n"));
    CHECK(strstr(text, "input: touch x none\n"));
    CHECK(!strstr(text, "input: touch hdr"));
    CHECK(!strstr(text, "input: touch fin"));
    CHECK(strstr(text, "input: keys mods 00 vendor 00 usages | keylog 0 other 0 trans 0\n"));
}

TEST(mon_input_other_trans_keylog_lines) {
    static const u8 body[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    static const u8 kb[9] = {1, 0, 0, 4, 0, 0, 0, 0, 0};
    u8 p[32];

    mon_start(true);
    fresh();
    input_capture(&st, 0, p, pl(p, 0x80, 8, body, 8), 10);
    input_capture(&st, 0, p, pl(p, 0x80, 8, body, 8), 20);
    input_capture(&st, 2, p, pl(p, 0, 9, kb, 9), 21);
    feed_touch_stats();
    CHECK_EQ(run("input other"), MON_OK);
    CHECK(strstr(text, "other[0] if0 flags 0080 len 8 size 16 count 2 t=10..20: 80 00 08 00 00 00 00 00 01 02 03 04 05 06 07 08\n"));
    CHECK_EQ(count("key["), 0);
    CHECK_EQ(run("input trans"), MON_OK);
    CHECK(strstr(text, "trans[0] t=1 len 68 id 75 n 1 b23 00 f0 100,-200 m300 p120\n"));
    CHECK(strstr(text, "trans[1] t=2 "));
    CHECK_EQ(run("input keylog"), MON_OK);
    CHECK(strstr(text, "keylog[0] t=21 if2 len 9: 01 00 00 04 00 00 00 00 00 | mods 00 keys 04 00 00 00 00 00\n"));
    CHECK_EQ(run("input trans 1"), MON_OK);
    CHECK_EQ(count("trans["), 1);
    CHECK(strstr(text, "trans[1] t=2 "));
}

TEST(mon_input_ext_ring_caps) {
    static u8 body[2];
    u8 p[16];

    mon_start(true);
    fresh();
    for (int i = 0; i < 200; i++) {
        body[0] = i, body[1] = i >> 8;
        input_capture(&st, 2, p, pl(p, 0, 2, body, 2), i);
    }
    CHECK_EQ(run("input keylog"), MON_OK);
    CHECK_EQ(count("keylog["), 128);
    CHECK_EQ(run("input keylog 9999"), MON_OK);
    CHECK_EQ(count("keylog["), 128);
    CHECK_EQ(run("input keylog 3"), MON_OK);
    CHECK_EQ(count("keylog["), 3);
    for (int i = 0; i < 100; i++) {
        body[0] = i, body[1] = 0x55;
        input_capture(&st, 3, p, pl(p, 0, 2, body, 2), i);
    }
    CHECK_EQ(run("input other 5"), MON_OK);
    CHECK_EQ(count("other["), 0); /* nothing was dropped, so nothing is logged */
}

TEST(mon_input_snap_lines) {
    mon_start(true);
    fresh();
    CHECK_EQ(run("input snap"), MON_OK);
    CHECK(strstr(text, "snap pmax empty\n"));
    CHECK(strstr(text, "snap xmin empty\n"));
    feed_touch_stats();
    CHECK_EQ(run("input snap"), MON_OK);
    CHECK(strstr(text, "snap xmin gen 2 t=2 len 98 id 75 n 2 b23 00 f0 -5,7 m10 p5 f1 900,50 m20 p400\n"));
    CHECK(strstr(text, "snap nmax gen 2"));
    CHECK(strstr(text, "snap ymin gen 1 t=1 "));
    CHECK_EQ(count("snap "), 6);
}

TEST(mon_input_raw_counts_and_snap) {
    mon_start(true);
    fresh();
    feed_touch_stats();
    CHECK_EQ(run("input raw trans 0 2"), MON_OK);
    CHECK(strstr(text, "raw trans[0] len 68\n"));
    CHECK(strstr(text, "raw trans[1] len 98\n"));
    CHECK_EQ(count("raw "), 2);
    CHECK_EQ(run("input raw trans 0 17"), MON_ERR);
    CHECK_EQ(run("input raw trans 0 0"), MON_ERR);
    CHECK_EQ(run("input raw trans -2 2"), MON_OK);
    CHECK(strstr(text, "raw trans[0] len 68\n"));
    CHECK_EQ(run("input raw trans 1 2"), MON_ERR); /* [2] is past the head */
    CHECK(strstr(text, "raw trans[1] len 98\n"));
    CHECK(strstr(text, "raw trans[2] not captured yet\n"));
    CHECK_EQ(run("input raw touch 0 2"), MON_OK);
    CHECK_EQ(count("raw touch["), 2);
    CHECK_EQ(run("input raw snap pmax"), MON_OK);
    CHECK(strstr(text, "raw snap pmax gen 2 len 98\n  000: 75 "));
    CHECK_EQ(run("input raw snap zz"), MON_ERR);
    CHECK_EQ(run("input raw snap"), MON_ERR);
    CHECK_EQ(run("input raw snap pmax 1"), MON_ERR);
    CHECK_EQ(run("input raw keylog -1"), MON_ERR); /* nothing captured yet */
}

TEST(mon_input_raw_snap_of_an_unwritten_snapshot) {
    mon_start(true);
    fresh();
    CHECK_EQ(run("input raw snap xmin"), MON_ERR);
    CHECK_STR(text, "raw snap xmin empty\n");
}

TEST(mon_input_version1_page_has_no_stats) {
    mon_start(true);
    fresh();
    st.version = 1;
    CHECK_EQ(run("input stats"), MON_ERR);
    CHECK_STR(text, "input: no stats (page version 1)\n");
    CHECK_EQ(run("input snap"), MON_ERR);
    CHECK_STR(text, "input: no stats (page version 1)\n");
    CHECK_EQ(run("input trans"), MON_ERR);
    CHECK_STR(text, "input: no stats (page version 1)\n");
    CHECK_EQ(run("input raw keylog 0"), MON_ERR);
    CHECK_STR(text, "input: no stats (page version 1)\n");
    CHECK_EQ(run("input raw snap xmin"), MON_ERR);
    CHECK_STR(text, "input: no stats (page version 1)\n");
    CHECK_EQ(run("input"), MON_OK);
    CHECK(strstr(text, "input: state "));
    CHECK(strstr(text, "input: mtp "));
    CHECK(strstr(text, "input: frames "));
}

/* ---- a writer racing the reader ---- */
static u32 hook_n;
static u64 hook_addr;

#define KEY0_ADDR (INPUT_BASE + offsetof(struct input_status, key))
#define SNAP_ADDR(i) (INPUT_BASE + offsetof(struct input_status, ext) + offsetof(struct input_ext, snap) + (i) * sizeof(struct input_touch_rec))

/* read 1 is the seq before, 2 the copy, 3 the seq after, 4 the next attempt's seq before */
static void hook_tear_once(u64 addr, u64 len, void *ctx)
{
    if (addr != hook_addr)
        return;
    hook_n++;
    if (hook_n == 2)
        st.key[0].h.seq = 0;
    if (hook_n == 4)
        st.key[0].h.seq = 1;
}

static void hook_bump_copy(u64 addr, u64 len, void *ctx)
{
    u32 *seq = ctx;

    if (addr == hook_addr && len > 4)
        *seq += 2;
}

TEST(mon_input_torn_read_retries) {
    static const u8 body[9] = {0x01, 0x02, 0x00, 0x04, 0, 0, 0, 0, 0};
    u8 p[32];

    mon_start(true);
    fresh();
    input_capture(&st, 2, p, pl(p, 0, 9, body, 9), 100);
    hook_n = 0;
    hook_addr = KEY0_ADDR;
    fake_mem_read_hook(hook_tear_once, NULL);
    CHECK_EQ(run("input key"), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    CHECK(hook_n >= 4);
    CHECK(strstr(text, "key[0] t=100 if2 len 9: 01 02 00 04 00 00 00 00 00 | mods 02 keys 04 00 00 00 00 00\n"));
    CHECK(!strstr(text, "overwritten"));

    st.key[0].h.seq = 1;
    fake_mem_read_hook(hook_bump_copy, &st.key[0].h.seq);
    CHECK_EQ(run("input key"), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    CHECK(strstr(text, "key[0] overwritten\n"));
    CHECK(!strstr(text, "key[0] t="));
}

TEST(mon_input_snap_torn_read_is_not_printed) {
    mon_start(true);
    fresh();
    feed_touch_stats();
    hook_addr = SNAP_ADDR(INPUT_SNAP_XMIN);
    fake_mem_read_hook(hook_bump_copy, &st.ext.snap[INPUT_SNAP_XMIN].h.seq);
    CHECK_EQ(run("input snap"), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    CHECK(strstr(text, "snap xmin overwritten\n"));
    CHECK(!strstr(text, "snap xmin gen"));
    CHECK(strstr(text, "snap xmax gen 2"));
}

static void hook_bump_stats(u64 addr, u64 len, void *ctx)
{
    if (len == 512)
        st.ext.stats_seq += 2;
}

TEST(mon_input_stats_torn_read_is_busy_but_rings_still_read) {
    mon_start(true);
    fresh();
    feed_touch_stats();
    fake_mem_read_hook(hook_bump_stats, NULL);
    CHECK_EQ(run("input stats"), MON_ERR);
    CHECK_STR(text, "input: stats busy (page changing)\n");
    /* the rings take their head with one 8-byte load and trust the per-record seqlock */
    CHECK_EQ(run("input trans"), MON_OK);
    CHECK(strstr(text, "trans[0] t=1 "));
    CHECK(!strstr(text, "busy"));
    CHECK_EQ(run("input raw trans 0"), MON_OK);
    CHECK(strstr(text, "raw trans[0] len 68\n"));
    fake_mem_read_hook(NULL, NULL);
}

static u32 sq_reads;

/* The writer is inside an update when the first copy starts and finishes only after twelve reads of the seq word: more than
 * four back-to-back attempts make, but fewer than the bounded wait between attempts polls. */
static void hook_writer_busy_a_while(u64 addr, u64 len, void *ctx)
{
    u64 sq = INPUT_BASE + offsetof(struct input_status, ext) + offsetof(struct input_ext, stats_seq);

    if (len == 512 && sq_reads == 1)
        st.ext.stats_seq += 1;
    if (addr == sq && len == 4 && ++sq_reads == 12)
        st.ext.stats_seq += 1;
}

TEST(mon_input_stats_waits_for_a_slow_writer) {
    mon_start(true);
    fresh();
    feed_touch_stats();
    sq_reads = 0;
    fake_mem_read_hook(hook_writer_busy_a_while, NULL);
    CHECK_EQ(run("input stats"), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    CHECK(strstr(text, "input: touch frames75 2 other 0 nmax 2 hist n1:1 n2:1\n"));
    CHECK(!strstr(text, "busy"));
    CHECK(!strstr(text, "stopped"));
    CHECK(sq_reads >= 12);
}

TEST(mon_input_stats_writer_stopped_mid_update) {
    static const u8 body[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    static const u8 kb[9] = {1, 0, 0, 4, 0, 0, 0, 0, 0};
    u8 p[32];

    mon_start(true);
    fresh();
    feed_touch_stats();
    input_capture(&st, 0, p, pl(p, 0x80, 8, body, 8), 10);
    input_capture(&st, 2, p, pl(p, 0, 9, kb, 9), 11);
    st.ext.stats_seq |= 1; /* the core stopped inside input_capture */
    CHECK_EQ(run("input stats"), MON_ERR);
    CHECK(strstr(text, "input: stats writer stopped mid-update (values may be inconsistent)\n") == text);
    CHECK(strstr(text, "input: touch x -5..900 y -200..50 mmax 300 pmax 400\n"));
    CHECK(strstr(text, "| keylog 1 other 1 trans 2\n"));
    /* the evidence the dead core left is still readable */
    CHECK_EQ(run("input other"), MON_OK);
    CHECK(strstr(text, "other[0] if0 flags 0080 "));
    CHECK_EQ(run("input keylog"), MON_OK);
    CHECK(strstr(text, "keylog[0] t=11 "));
    CHECK_EQ(run("input trans"), MON_OK);
    CHECK_EQ(count("trans["), 2);
    CHECK_EQ(run("input raw keylog -1"), MON_OK);
    CHECK_EQ(run("input snap"), MON_OK);
    CHECK(strstr(text, "snap xmin gen 2 "));
}

TEST(mon_input_rewritten_snapshot_is_not_called_empty) {
    mon_start(true);
    fresh();
    feed_touch_stats();
    st.ext.snap[INPUT_SNAP_XMIN].h.seq = 0; /* caught while the writer rewrites it: the counters say it was written */
    st.ext.snap[INPUT_SNAP_YMAX].h.seq = 0;
    st.ext.snap[INPUT_SNAP_NMAX].h.seq = 0;
    st.ext.snap[INPUT_SNAP_PMAX].h.seq = 0;
    CHECK_EQ(run("input snap"), MON_OK);
    CHECK(strstr(text, "snap xmin overwritten\n"));
    CHECK(strstr(text, "snap ymax overwritten\n"));
    CHECK(strstr(text, "snap nmax overwritten\n"));
    CHECK(strstr(text, "snap pmax overwritten\n"));
    CHECK(!strstr(text, "empty"));
    CHECK_EQ(run("input raw snap pmax"), MON_ERR);
    CHECK_STR(text, "raw snap pmax overwritten\n");
    fresh();
    CHECK_EQ(run("input snap"), MON_OK);
    CHECK_EQ(count(" empty\n"), 6);
}

TEST(mon_input_raw_past_the_head_is_refused) {
    static const u8 b1[1] = {0xa1}, b2[1] = {0xa2};
    u8 p[16];

    mon_start(true);
    fresh();
    input_capture(&st, 2, p, pl(p, 0, 1, b1, 1), 1);
    input_capture(&st, 2, p, pl(p, 0, 1, b2, 1), 2);
    CHECK_EQ(run("input raw key 0xffffffffffffffff"), MON_ERR);
    CHECK_STR(text, "raw key[18446744073709551615] overwritten\n");
    CHECK_EQ(run("input raw key 0xffffffffffffffff 16"), MON_ERR);
    CHECK_STR(text, "raw key[18446744073709551615] overwritten\n");
    CHECK_EQ(run("input raw key 0xfffffffffffffff0 16"), MON_ERR);
    CHECK_EQ(count("raw key["), 1);
    CHECK_EQ(run("input raw key -1 2"), MON_ERR);
    CHECK(strstr(text, "raw key[1] len 1\n  000: a2\n"));
    CHECK(strstr(text, "raw key[2] not captured yet\n"));
    CHECK_EQ(run("input raw key 0 2"), MON_OK);
    CHECK_EQ(count("raw key["), 2);
    CHECK_EQ(run("input raw key 2"), MON_ERR);
    CHECK_STR(text, "raw key[2] overwritten\n"); /* stage A text for an index past the head */
}

TEST(mon_input_rows_are_listed) {
    bool a = false, b = false, c = false, d = false;

    for (const struct mon_cmd *r = mon_cmds; r->name; r++) {
        a |= !strcmp(r->name, "input");
        b |= !strcmp(r->name, "input raw");
        c |= !strcmp(r->name, "input stats");
        d |= !strcmp(r->name, "input snap");
    }
    CHECK(a);
    CHECK(b);
    CHECK(c);
    CHECK(d);
}

TEST(idle_verdict_table) {
    CHECK_EQ(input_idle_verdict(12000, 24000000), INPUT_IDLE_WFI); /* 500 us */
    CHECK_EQ(input_idle_verdict(0, 24000000), INPUT_IDLE_WFI);
    CHECK_EQ(input_idle_verdict(48000, 24000000), INPUT_IDLE_WFI); /* exactly 2 ms */
    CHECK_EQ(input_idle_verdict(48001, 24000000), INPUT_IDLE_SPIN);
    CHECK_EQ(input_idle_verdict(~0ULL, 24000000), INPUT_IDLE_SPIN);
    CHECK_EQ(INPUT_IDLE_TRIALS, 8);
    CHECK_EQ(INPUT_IDLE_LATE_US, 2000);
    CHECK_EQ(INPUT_HANDOVER_MS, 100);
}

TEST(svc_account_keeps_maxima) {
    fresh();
    input_svc_account(&st.ext.core, 10, 100, 1);
    input_svc_account(&st.ext.core, 30, 50, 3);
    input_svc_account(&st.ext.core, 20, 200, 2);
    CHECK_EQ(st.ext.core.svc_calls, 3);
    CHECK_EQ(st.ext.core.svc_ticks_sum, 60);
    CHECK_EQ(st.ext.core.svc_ticks_max, 30);
    CHECK_EQ(st.ext.core.gap_ticks_max, 200);
    CHECK_EQ(st.ext.core.wake_max, 3);
}

TEST(fault_record_sets_state) {
    fresh();
    st.state = INPUT_STATE_SERVICED;
    input_fault_record(&st, 0x96000045, 0x1000, 0x2000);
    CHECK_EQ(st.state, INPUT_STATE_FAULTED);
    CHECK_EQ(st.ext.core.fault_count, 1);
    CHECK_EQ(st.ext.core.fault_esr, 0x96000045);
    CHECK_EQ(st.ext.core.fault_elr, 0x1000);
    CHECK_EQ(st.ext.core.fault_far, 0x2000);
    input_fault_record(&st, 1, 2, 3);
    CHECK_EQ(st.ext.core.fault_count, 2);
    CHECK_EQ(st.ext.core.fault_esr, 1);
}

static u64 sw_clock, sw_calls, sw_flip_at;
static u64 sw_word;

static u64 sw_now(void)
{
    sw_calls++;
    if (sw_calls == sw_flip_at)
        sw_word = 1;
    sw_clock += 10;
    return sw_clock;
}

TEST(spin_wait_change_times_out) {
    sw_clock = sw_calls = 0;
    sw_flip_at = 0;
    sw_word = 0;
    CHECK(!spin_wait_change(&sw_word, 0, 100, sw_now));
    CHECK(sw_clock > 100 && sw_clock <= 130); /* gave up as soon as the elapsed time passed the timeout */
    sw_clock = sw_calls = 0;
    sw_flip_at = 3;
    sw_word = 0;
    CHECK(spin_wait_change(&sw_word, 0, 100, sw_now));
    CHECK_EQ(sw_calls, 3);
    sw_word = 5; /* already changed: true without waiting for the clock */
    sw_clock = sw_calls = 0;
    sw_flip_at = 0;
    CHECK(spin_wait_change(&sw_word, 0, 0, sw_now));
}

/* A v2 page with the core block filled in; fake clock 1000 ticks per ms. */
static void core_page(u32 idle, u32 faults)
{
    fresh();
    st.ext.core.idle_mode = idle;
    st.ext.core.gap_ticks_max = 341;
    st.ext.core.wake_max = 1;
    st.ext.core.svc_calls = 4;
    st.ext.core.svc_ticks_max = 20 * MS;
    st.ext.core.svc_ticks_sum = 40 * MS;
    if (faults) {
        st.ext.core.fault_count = faults;
        st.ext.core.fault_esr = 0x96000045;
        st.ext.core.fault_elr = 0x1000;
        st.ext.core.fault_far = 0x2000;
    }
}

TEST(mon_input_core_line) {
    mon_start(true);
    core_page(INPUT_IDLE_WFI, 0);
    CHECK_EQ(run("input"), MON_OK);
    CHECK(strstr(text, "input: core idle wfi gapmax 341 us wakes 1 svc 4 max 20000 us mean 10000 us faults 0\n"));
    CHECK(!strstr(text, "input: fault"));
    /* after the counters line, before the records */
    CHECK(strstr(text, "uncaptured 0\ninput: core idle"));
    core_page(INPUT_IDLE_WFI, 1);
    CHECK_EQ(run("input"), MON_OK);
    CHECK(strstr(text, "faults 1\n"));
    CHECK(strstr(text, "input: fault esr 96000045 elr 1000 far 2000\n"));
}

/* INPUT_SVC=tick: the extra line of the tick-hosted run; a core image (all counters zero) prints no such line. */
TEST(mon_input_tick_line) {
    mon_start(true);
    core_page(INPUT_IDLE_NONE, 0);
    CHECK_EQ(run("input"), MON_OK);
    CHECK(!strstr(text, "input: tick"));
    st.ext.tick.runs = 8;
    st.ext.tick.ticks_max = 30 * MS;
    st.ext.tick.ticks_sum = 80 * MS;
    st.ext.tick.busy = 3;
    st.ext.tick.gated = 70;
    st.ext.tick.bound = 2;
    CHECK_EQ(run("input"), MON_OK);
    CHECK(strstr(text, "input: tick runs 8 max 30000 us mean 10000 us skipped busy 3 gated 70 bound-hit 2\n"));
    CHECK(strstr(text, "faults 0\ninput: tick runs")); /* right after the core line */
}

TEST(mon_input_core_line_before_the_first_poll) {
    mon_start(true);
    fresh();
    CHECK_EQ(run("input"), MON_OK);
    CHECK(strstr(text, "input: core idle none gapmax 0 us wakes 0 svc 0 max 0 us mean 0 us faults 0\n"));
}

TEST(mon_input_core_line_needs_a_v2_page) {
    mon_start(true);
    fresh();
    st.version = 1;
    CHECK_EQ(run("input"), MON_OK);
    CHECK(!strstr(text, "input: core"));
    st.version = INPUT_STATUS_VERSION;
}

static u64 core_lo, core_hi, core_reads, core_bad;

/* The core block is not covered by stats_seq: every read inside it must be one aligned load of at most 8 bytes. */
static void hook_core_loads(u64 addr, u64 len, void *ctx)
{
    if (addr + len <= core_lo || addr >= core_hi)
        return;
    core_reads++;
    if (len > 8 || (addr & (len - 1)))
        core_bad++;
}

TEST(mon_input_core_fields_are_single_loads) {
    mon_start(true);
    core_page(INPUT_IDLE_SPIN, 1);
    core_lo = INPUT_BASE + offsetof(struct input_status, ext) + offsetof(struct input_ext, core);
    core_hi = core_lo + sizeof(struct input_core_stats);
    core_reads = core_bad = 0;
    fake_mem_read_hook(hook_core_loads, NULL);
    CHECK_EQ(run("input"), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    CHECK(core_reads > 0);
    CHECK_EQ(core_bad, 0);
    CHECK(strstr(text, "input: core idle spin "));
}

TEST(mon_input_core_line_ignores_a_stuck_stats_seq) {
    mon_start(true);
    core_page(INPUT_IDLE_WFI, 0);
    st.ext.stats_seq |= 1; /* input_capture stopped inside an update: the core block has its own writer */
    CHECK_EQ(run("input"), MON_OK);
    CHECK(strstr(text, "input: core idle wfi gapmax 341 us wakes 1 svc 4 max 20000 us mean 10000 us faults 0\n"));
}

TEST(mon_input_state_names) {
    CHECK_STR(input_state_name(INPUT_STATE_STARTING), "starting");
    CHECK_STR(input_state_name(INPUT_STATE_FAULTED), "faulted");
    CHECK_STR(input_idle_name(INPUT_IDLE_WFI), "wfi");
    mon_start(true);
    fresh();
    st.state = INPUT_STATE_STARTING;
    CHECK_EQ(run("input"), MON_OK);
    CHECK(strstr(text, "input: state starting "));
    st.state = INPUT_STATE_FAULTED;
    CHECK_EQ(run("input"), MON_OK);
    CHECK(strstr(text, "input: state faulted "));
}

#define CORE_FIELD(f) (INPUT_BASE + offsetof(struct input_status, ext) + offsetof(struct input_ext, core) + offsetof(struct input_core_stats, f))
static u32 fault_hook_n;

/* The core faults again while the monitor reads: the first read of the ESR finds a new count and new detail. */
static void hook_fault_once(u64 addr, u64 len, void *ctx)
{
    if (addr != CORE_FIELD(fault_esr) || ++fault_hook_n != 1)
        return;
    st.ext.core.fault_esr = 0x1111;
    st.ext.core.fault_elr = 0x2222;
    st.ext.core.fault_far = 0x3333;
    st.ext.core.fault_count++;
}

static void hook_fault_always(u64 addr, u64 len, void *ctx)
{
    if (addr == CORE_FIELD(fault_esr))
        st.ext.core.fault_count++;
}

TEST(mon_input_fault_read_retries_when_the_count_moves) {
    mon_start(true);
    core_page(INPUT_IDLE_WFI, 1);
    fault_hook_n = 0;
    fake_mem_read_hook(hook_fault_once, NULL);
    CHECK_EQ(run("input"), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    CHECK(strstr(text, "faults 2\n"));
    CHECK(strstr(text, "input: fault esr 1111 elr 2222 far 3333\n"));
}

TEST(mon_input_fault_read_marks_a_count_that_keeps_moving) {
    mon_start(true);
    core_page(INPUT_IDLE_WFI, 1);
    fake_mem_read_hook(hook_fault_always, NULL);
    CHECK_EQ(run("input"), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    CHECK(strstr(text, " changing\n"));
    CHECK_EQ(count("input: fault"), 1);
}

TEST(mon_input_no_fault_reads_no_detail) {
    mon_start(true);
    core_page(INPUT_IDLE_WFI, 0);
    st.ext.core.fault_esr = 0x99; /* stale detail without a count is not printed */
    CHECK_EQ(run("input"), MON_OK);
    CHECK(!strstr(text, "input: fault"));
}

/* The settle wait is where the boot core sits for up to 30 s after an early vANS bring-up, while the guest's tick (the coprocessor's usual servicer)
 * does not run yet: every pass of it must give the service hook a turn. A fake clock, driver and coprocessor. */
struct settle_fake {
    u32 now, polls, services, pauses;
    u32 up_after_ms;       /* the driver is settled from this time on (UINT32_MAX: never) */
    u32 outbox;            /* messages the fake coprocessor has queued and nobody has taken */
    u32 outbox_max;
};

static u32 sf_poll(void *c, struct mtp_snapshot *m)
{
    struct settle_fake *f = c;

    f->polls++;
    *m = (struct mtp_snapshot){.dstate = MTP_D_RUN, .booted = 2, .kbd_ready = f->now >= f->up_after_ms, .tp = f->now >= f->up_after_ms ? MTP_TP_DONE : MTP_TP_WATCH};
    return f->now;
}

static void sf_service(void *c)
{
    struct settle_fake *f = c;

    f->services++;
    if (f->outbox)
        f->outbox--;
}

static void sf_pause(void *c)
{
    struct settle_fake *f = c;

    f->pauses++;
    f->now++;
    if (f->now % 10 == 0) { /* the coprocessor posts one message every 10 ms */
        f->outbox++;
        if (f->outbox > f->outbox_max)
            f->outbox_max = f->outbox;
    }
}

TEST(settle_loop_serves_the_coprocessor_on_every_pass_of_a_full_wait) {
    struct settle_fake f = {.up_after_ms = 0xffffffffu};
    struct input_settle_ops ops = {&f, sf_poll, sf_service, sf_pause};

    CHECK_EQ(input_settle_loop(&ops, 0, 30000), 30000);
    CHECK(f.polls > 30000);
    CHECK_EQ(f.services, f.polls);
    CHECK(f.outbox_max <= 1); /* never a backlog while the driver is settling */
}

TEST(settle_loop_without_a_service_lets_the_outbox_grow) {
    struct settle_fake f = {.up_after_ms = 0xffffffffu};
    struct input_settle_ops ops = {&f, sf_poll, NULL, sf_pause};

    input_settle_loop(&ops, 0, 30000);
    CHECK(f.outbox_max >= 2000);
}

TEST(settle_loop_that_is_done_on_the_first_pass_still_serves_once) {
    struct settle_fake f = {.up_after_ms = 0};
    struct input_settle_ops ops = {&f, sf_poll, sf_service, sf_pause};

    CHECK_EQ(input_settle_loop(&ops, 0, 30000), 0);
    CHECK_EQ(f.polls, 1);
    CHECK_EQ(f.services, 1);
    CHECK_EQ(f.pauses, 0);
}

TEST(settle_loop_measures_from_t0) {
    struct settle_fake f = {.now = 5000, .up_after_ms = 7500};
    struct input_settle_ops ops = {&f, sf_poll, sf_service, sf_pause};

    CHECK_EQ(input_settle_loop(&ops, 5000, 30000), 2500);
}

/* ---- INPUT_SVC=tick: the launch helper's choice between two calls (input_loop.c) ---- */
#define VCPU_BOOT 0x80123400ULL /* el2_vcpu_boot */
#define CORE_MAIN 0x80100000ULL /* input_core_main: the call the helper itself runs in its slot */

TEST(helper_works_until_vcpu_boot_posted) {
    CHECK_EQ(helper_next(0, VCPU_BOOT), HELPER_WORK);
    CHECK_EQ(helper_next(CORE_MAIN, VCPU_BOOT), HELPER_WORK);
    CHECK_EQ(helper_next(VCPU_BOOT + 4, VCPU_BOOT), HELPER_WORK); /* a call that is not el2_vcpu_boot is not run by the helper */
    CHECK_EQ(helper_next(0, 0), HELPER_WORK);                     /* nothing posted never matches an unknown el2_vcpu_boot */
}

TEST(helper_becomes_vcpu_on_post) {
    CHECK_EQ(helper_next(VCPU_BOOT, VCPU_BOOT), HELPER_BECOME_VCPU);
}

TEST(helper_never_posted_keeps_working) {
    for (int i = 0; i < 10000; i++)
        CHECK_EQ(helper_next(0, VCPU_BOOT), HELPER_WORK);
}

/* the launch-helper fields of the page: `input` prints a helper line only for a page that has a helper, `monitor input` reads each in one load */
TEST(mon_input_helper_line) {
    mon_start(true);
    core_page(INPUT_IDLE_NONE, 0);
    CHECK_EQ(run("input"), MON_OK);
    CHECK(!strstr(text, "input: helper"));
    st.ext.core.helper_cpu = 16;
    st.ext.core.helper_runs = 700;
    st.ext.tick.launch_gap_max_us = 2600;
    CHECK_EQ(run("input"), MON_OK);
    CHECK(strstr(text, "input: helper cpu16 runs 700 serving launch gap max 2600 us\n"));
    st.ext.core.helper_vcpu_ms = 1850;
    CHECK_EQ(run("input"), MON_OK);
    CHECK(strstr(text, "input: helper cpu16 runs 700 vcpu after 1850 ms launch gap max 2600 us\n"));
}
