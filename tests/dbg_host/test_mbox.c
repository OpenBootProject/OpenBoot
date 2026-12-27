// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The mailbox's request slot (DC-14): handshake, timeout, stale replies, stage refusal. */
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "fake_mem.h"
#include "dbg/dbg_mbox.h"

#define MS      1000 /* fake_now ticks per millisecond */
#define TIMEOUT (5000 * MS)

static struct dbg_mbox mb;

static void mbox_reset(void)
{
    memset(&mb, 0, sizeof mb);
    mb.main_stage = DBG_STAGE_MAINLOOP;
    fake_now = 0;
}

/* The main side, one pass: takes the pending request and answers it with text. */
static u32 served;

static u32 serve(const char *text)
{
    struct dbg_mbox_req r;

    if (!dbg_mbox_take(&mb, &served, &r))
        return 0;
    dbg_mbox_answer(&mb, r.seq, 0, r.arg[0], 0, text);
    return r.seq;
}

static int check(struct dbg_mbox_client *c, char *text)
{
    s32 status;
    u64 ret[2];

    return dbg_mbox_check(c, &mb, fake_now, &status, ret, text, 64);
}

TEST(mbox_seq_handshake) {
    struct dbg_mbox_client c = {0};
    struct dbg_mbox_req r;
    u64 arg[6] = {11, 22, 33, 44, 55, 66};
    u64 ret[2];
    s32 status = 99;
    char text[64];

    mbox_reset();
    served = 0;
    int seq = dbg_mbox_post(&c, &mb, DBG_CMD_LOG_CLEAR, arg, "args", fake_now, TIMEOUT);
    CHECK(seq > 0);
    CHECK_EQ(dbg_mbox_check(&c, &mb, fake_now, &status, ret, text, sizeof text), 0);

    CHECK(dbg_mbox_take(&mb, &served, &r));
    CHECK_EQ(r.seq, seq);
    CHECK_EQ(r.cmd, DBG_CMD_LOG_CLEAR);
    CHECK_MEM(r.arg, arg, sizeof arg);
    CHECK_STR(r.text, "args");
    CHECK(!dbg_mbox_take(&mb, &served, &r));

    dbg_mbox_answer(&mb, r.seq, 0, 7, 8, "log cleared");
    CHECK_EQ(dbg_mbox_check(&c, &mb, fake_now, &status, ret, text, sizeof text), 1);
    CHECK_EQ(status, 0);
    CHECK_EQ(ret[0], 7);
    CHECK_EQ(ret[1], 8);
    CHECK_STR(text, "log cleared");
    CHECK_EQ(mb.rsp_seq, mb.req_seq);
    CHECK_EQ(c.outstanding, 0);
}

TEST(mbox_timeout_answer) {
    struct dbg_mbox_client c = {0};
    char text[64];

    mbox_reset();
    CHECK(dbg_mbox_post(&c, &mb, DBG_CMD_LOG_CLEAR, NULL, NULL, fake_now, TIMEOUT) > 0);
    fake_now += 5000 * MS - 1;
    CHECK_EQ(check(&c, text), 0);
    fake_now += 1;
    CHECK_EQ(check(&c, text), -110);
    CHECK_EQ(c.outstanding, 0);
}

TEST(mbox_late_response_dropped) {
    struct dbg_mbox_client c = {0};
    char text[64];

    mbox_reset();
    served = 0;
    int first = dbg_mbox_post(&c, &mb, DBG_CMD_LOG_CLEAR, NULL, NULL, fake_now, TIMEOUT);
    fake_now += 5000 * MS;
    CHECK_EQ(check(&c, text), -110);
    CHECK_EQ(serve("late"), first);

    int second = dbg_mbox_post(&c, &mb, DBG_CMD_LOG_CLEAR, NULL, NULL, fake_now, TIMEOUT);
    CHECK(second > first);
    CHECK_EQ(check(&c, text), 0);
    CHECK_EQ(serve("fresh"), second);
    CHECK_EQ(check(&c, text), 1);
    CHECK_STR(text, "fresh");

    /* the main core is still running the timed-out command when the next one is posted */
    struct dbg_mbox_req r;
    int third = dbg_mbox_post(&c, &mb, DBG_CMD_LOG_CLEAR, NULL, NULL, fake_now, TIMEOUT);
    CHECK(dbg_mbox_take(&mb, &served, &r));
    fake_now += 5000 * MS;
    CHECK_EQ(check(&c, text), -110);
    int fourth = dbg_mbox_post(&c, &mb, DBG_CMD_LOG_CLEAR, NULL, NULL, fake_now, TIMEOUT);
    CHECK(fourth > third);
    dbg_mbox_answer(&mb, third, 0, 0, 0, "late");
    CHECK_EQ(check(&c, text), 0);
    CHECK_EQ(c.outstanding, fourth);
    CHECK_EQ(serve("fresh"), fourth);
    CHECK_EQ(check(&c, text), 1);
    CHECK_STR(text, "fresh");
}

TEST(mbox_stage_refusal_immediate) {
    struct dbg_mbox_client c = {0};
    u32 stages[] = {DBG_STAGE_BOOT, DBG_STAGE_LAUNCHING, DBG_STAGE_IN_UEFI, DBG_STAGE_PARKED};

    mbox_reset();
    for (int i = 0; i < 4; i++) {
        mb.main_stage = stages[i];
        CHECK_EQ(dbg_mbox_post(&c, &mb, DBG_CMD_CALL, NULL, NULL, fake_now, TIMEOUT), -1);
    }
    CHECK_EQ(c.outstanding, 0);
    CHECK_EQ(mb.req_seq, 0);
}

TEST(mbox_one_slot_busy) {
    struct dbg_mbox_client c = {0};

    mbox_reset();
    int seq = dbg_mbox_post(&c, &mb, DBG_CMD_LOG_CLEAR, NULL, NULL, fake_now, TIMEOUT);
    CHECK(seq > 0);
    CHECK_EQ(dbg_mbox_post(&c, &mb, DBG_CMD_CALL, NULL, NULL, fake_now, TIMEOUT), -16);
    CHECK_EQ(mb.req_seq, seq);
    CHECK_EQ(mb.req_cmd, DBG_CMD_LOG_CLEAR);
}

TEST(mbox_session_reset_drops_late_reply) {
    struct dbg_mbox_client c = {0};
    struct dbg_mbox_req r;
    char text[64];

    mbox_reset();
    served = 0;
    /* the reply lands before the next post */
    CHECK(dbg_mbox_post(&c, &mb, DBG_CMD_LOG_CLEAR, NULL, NULL, fake_now, TIMEOUT) > 0);
    dbg_mbox_cancel(&c);
    CHECK_EQ(c.outstanding, 0);
    CHECK(serve("old") > 0);

    CHECK(dbg_mbox_post(&c, &mb, DBG_CMD_LOG_CLEAR, NULL, NULL, fake_now, TIMEOUT) > 0);
    CHECK_EQ(check(&c, text), 0);
    CHECK(serve("new") > 0);
    CHECK_EQ(check(&c, text), 1);
    CHECK_STR(text, "new");

    /* the main core finishes the cancelled command after the next one is posted */
    int old = dbg_mbox_post(&c, &mb, DBG_CMD_LOG_CLEAR, NULL, NULL, fake_now, TIMEOUT);
    CHECK(old > 0);
    CHECK(dbg_mbox_take(&mb, &served, &r));
    dbg_mbox_cancel(&c);
    int fresh = dbg_mbox_post(&c, &mb, DBG_CMD_LOG_CLEAR, NULL, NULL, fake_now, TIMEOUT);
    CHECK(fresh > old);
    dbg_mbox_answer(&mb, old, 0, 0, 0, "old");
    CHECK_EQ(check(&c, text), 0);
    CHECK_EQ(c.outstanding, fresh);
    CHECK_EQ(serve("new"), fresh);
    CHECK_EQ(check(&c, text), 1);
    CHECK_STR(text, "new");
}

/* The debug core restarts (DC-21) with a zeroed client; the mailbox keeps the last seq and reply. */
TEST(mbox_seq_continues_after_client_restart) {
    struct dbg_mbox_client c = {0};
    char text[64];

    mbox_reset();
    served = 0;
    CHECK(dbg_mbox_post(&c, &mb, DBG_CMD_LOG_CLEAR, NULL, NULL, fake_now, TIMEOUT) > 0);
    CHECK(serve("before restart") > 0);

    struct dbg_mbox_client restarted = {0};
    CHECK(dbg_mbox_post(&restarted, &mb, DBG_CMD_LOG_CLEAR, NULL, NULL, fake_now, TIMEOUT) > 1);
    CHECK_EQ(check(&restarted, text), 0);
    CHECK(serve("after restart") > 0);
    CHECK_EQ(check(&restarted, text), 1);
    CHECK_STR(text, "after restart");
}

/* The seq stays a positive int: it wraps to 1 at 0x7fffffff, as does a corrupted value above it. */
TEST(mbox_seq_wraps_to_one) {
    u32 start[] = {0x7ffffffe, 0x7fffffff, 0x80000000};
    u32 want[] = {0x7fffffff, 1, 1};

    for (int i = 0; i < 3; i++) {
        struct dbg_mbox_client c = {0};

        mbox_reset();
        mb.req_seq = start[i];
        CHECK_EQ(dbg_mbox_post(&c, &mb, DBG_CMD_LOG_CLEAR, NULL, NULL, fake_now, TIMEOUT), want[i]);
    }
}

/* A post is in progress when req_seq reads 0: the args are not all there yet. */
TEST(mbox_take_skips_post_in_progress) {
    struct dbg_mbox_req r;
    u32 last = 7;

    mbox_reset();
    mb.req_seq = 0;
    mb.req_cmd = DBG_CMD_FREE;
    CHECK(!dbg_mbox_take(&mb, &last, &r));
    CHECK_EQ(last, 7);
}

#define ROUNDS 10000

static volatile int stop;

static void *main_side(void *unused)
{
    u32 last = 0;
    struct dbg_mbox_req r;
    char text[32];

    while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
        if (!dbg_mbox_take(&mb, &last, &r)) {
            sched_yield();
            continue;
        }
        snprintf(text, sizeof text, "r%llx", (unsigned long long)r.arg[0]);
        dbg_mbox_answer(&mb, r.seq, 0, r.arg[0], ~r.arg[0], text);
    }
    return NULL;
}

TEST(mbox_two_threads_10000_rounds) {
    struct dbg_mbox_client c = {0};
    pthread_t t;
    int bad = 0, done = 0;

    mbox_reset();
    stop = 0;
    pthread_create(&t, NULL, main_side, NULL);
    for (u64 i = 1; i <= ROUNDS; i++) {
        u64 arg[6] = {i * 0x100000001ULL};
        u64 ret[2] = {0, 0};
        s32 status = -1;
        char text[32], want[32];
        int rc = 0;

        if (dbg_mbox_post(&c, &mb, DBG_CMD_CALL, arg, NULL, fake_now, TIMEOUT) <= 0) {
            bad++;
            break;
        }
        for (long spin = 0; rc == 0 && spin < 50000000; spin++) {
            rc = dbg_mbox_check(&c, &mb, fake_now, &status, ret, text, sizeof text);
            if (rc == 0)
                sched_yield();
        }
        snprintf(want, sizeof want, "r%llx", (unsigned long long)arg[0]);
        if (rc != 1 || status != 0 || ret[0] != arg[0] || ret[1] != ~arg[0] || strcmp(text, want)) {
            bad++;
            break;
        }
        done++;
    }
    __atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
    pthread_join(t, NULL);
    CHECK_EQ(bad, 0);
    CHECK_EQ(done, ROUNDS);
}

/* Every field of the request with sequence number s is derived from s. */
static u32 cmd_of(u32 s)
{
    return s & 1 ? DBG_CMD_CALL : DBG_CMD_FREE;
}

static void fill_args(u32 s, u64 arg[6], char text[16])
{
    for (int i = 0; i < 6; i++)
        arg[i] = s * 0x100000001ULL;
    snprintf(text, 16, "r%x", s);
}

static u64 taken, torn;

static void *copying_side(void *unused)
{
    u32 last = 0;
    struct dbg_mbox_req r;

    while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
        u64 want_arg[6];
        char want_text[16];

        if (!dbg_mbox_take(&mb, &last, &r))
            continue;
        fill_args(r.seq, want_arg, want_text);
        taken++;
        if (r.cmd != cmd_of(r.seq) || memcmp(r.arg, want_arg, sizeof want_arg) ||
            strcmp(r.text, want_text))
            torn++;
    }
    return NULL;
}

/* The debug side cancels and re-posts at full speed while the main side copies: the main side never
 * sees half of one request and half of the next. */
TEST(mbox_repost_during_take_is_never_torn) {
    struct dbg_mbox_client c = {0};
    pthread_t t;

    mbox_reset();
    stop = 0;
    taken = torn = 0;
    pthread_create(&t, NULL, copying_side, NULL);
    for (int i = 0; i < 1000000; i++) {
        u32 seq = mb.req_seq + 1;
        u64 arg[6];
        char text[16];

        fill_args(seq, arg, text);
        if (dbg_mbox_post(&c, &mb, cmd_of(seq), arg, text, fake_now, TIMEOUT) != (int)seq)
            break;
        dbg_mbox_cancel(&c);
    }
    __atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
    pthread_join(t, NULL);
    CHECK_EQ(mb.req_seq, 1000000);
    CHECK(taken > 0);
    CHECK_EQ(torn, 0);
}

TEST(mbox_core_up_only_when_started_or_running) {
    mbox_reset();
    CHECK(!dbg_mbox_core_up(NULL));
    CHECK(!dbg_mbox_core_up(&mb));
    mb.dbg_state = DBG_STATE_STARTED;
    CHECK(dbg_mbox_core_up(&mb));
    mb.dbg_state = DBG_STATE_RUNNING;
    CHECK(dbg_mbox_core_up(&mb));
    mb.dbg_state = DBG_STATE_RESTARTING;
    CHECK(!dbg_mbox_core_up(&mb));
}

TEST(mbox_layout) {
    CHECK(sizeof(struct dbg_mbox) <= 0x4000);
    CHECK_EQ(offsetof(struct dbg_mbox, magic), 0);
    CHECK_EQ(DBG_MBOX_VERSION, 3);
    CHECK_EQ(offsetof(struct dbg_mbox, el2_status), offsetof(struct dbg_mbox, host_sessions) + sizeof(u32));
    CHECK_EQ(offsetof(struct dbg_mbox, fb_shadow), offsetof(struct dbg_mbox, el2_status) + sizeof(u64));
    CHECK_EQ(offsetof(struct dbg_mbox, fbconv_slice_max_us), offsetof(struct dbg_mbox, fbconv_max_ms) + sizeof(u32));
    /* the zero-copy GOP fields come last, and the version stays 3: nothing before them moved */
    CHECK_EQ(offsetof(struct dbg_mbox, zc_fb), (offsetof(struct dbg_mbox, fbconv_slice_max_us) + sizeof(u32) + 7) / 8 * 8);
    CHECK_EQ(offsetof(struct dbg_mbox, zc_state), offsetof(struct dbg_mbox, zc_fb) + sizeof(u64));
    CHECK_EQ(offsetof(struct dbg_mbox, input_status), (offsetof(struct dbg_mbox, zc_state) + sizeof(u32) + 7) / 8 * 8);
    CHECK_EQ(offsetof(struct dbg_mbox, el2_vcpus), offsetof(struct dbg_mbox, input_status) + sizeof(u64));
    CHECK_EQ(offsetof(struct dbg_mbox, el2_vcpu_count), offsetof(struct dbg_mbox, el2_vcpus) + sizeof(u64));
    CHECK(sizeof(struct dbg_mbox) >= offsetof(struct dbg_mbox, el2_vcpu_count) + sizeof(u32));
    CHECK_EQ(offsetof(struct dbg_mbox, el2_vregs), (offsetof(struct dbg_mbox, el2_vcpu_count) + sizeof(u32) + 7) / 8 * 8);
    /* the virtual xHCI page address follows the SMP fields: el2_vcpus, el2_vcpu_count and el2_vregs keep their offsets */
    CHECK_EQ(offsetof(struct dbg_mbox, vinput), offsetof(struct dbg_mbox, el2_vregs) + sizeof(u64));
    /* the internal-disk S1 record address follows the virtual xHCI page address (it moved from after el2_vregs to after vinput in the main merge) */
    CHECK_EQ(offsetof(struct dbg_mbox, nvme_status), offsetof(struct dbg_mbox, vinput) + sizeof(u64));
    /* the USB passthrough counters' address follows it, the firmware FD's state record address is the last field (standalone-boot ) */
    CHECK_EQ(offsetof(struct dbg_mbox, usbpt_stat), offsetof(struct dbg_mbox, nvme_status) + sizeof(u64));
    /* the executable pool of `execpool` is followed by fd_state (3537ff8 + 1) and by guest_off (`ms` off=), a u32 padded to 8 */
    CHECK_EQ(offsetof(struct dbg_mbox, exec_pool), offsetof(struct dbg_mbox, usbpt_stat) + sizeof(u64));
    CHECK_EQ(offsetof(struct dbg_mbox, exec_pool_size) + sizeof(u64), offsetof(struct dbg_mbox, fd_state));
    CHECK_EQ(offsetof(struct dbg_mbox, fd_state) + sizeof(u64), offsetof(struct dbg_mbox, guest_off));
    /* the sideload fields follow: the handover request fills the pad after guest_off, then the window's base and size, the console verbose mask and the verification of it follow */
    CHECK_EQ(offsetof(struct dbg_mbox, sl_handover), offsetof(struct dbg_mbox, guest_off) + sizeof(u32));
    CHECK_EQ(offsetof(struct dbg_mbox, sl_base), offsetof(struct dbg_mbox, sl_handover) + sizeof(u32));
    CHECK_EQ(offsetof(struct dbg_mbox, sl_ready), offsetof(struct dbg_mbox, sl_size) + sizeof(u64));
    /* then the address of the console verbose mask */
    CHECK_EQ(offsetof(struct dbg_mbox, log_verbose), (offsetof(struct dbg_mbox, sl_ready) + sizeof(u32) + 7) / 8 * 8);
    /* and the verification of the window by the debug core: the state, the pages probed and failed, the first failing address and its ESR */
    CHECK_EQ(offsetof(struct dbg_mbox, sl_vstate), offsetof(struct dbg_mbox, log_verbose) + sizeof(u64));
    CHECK_EQ(offsetof(struct dbg_mbox, sl_vpages), offsetof(struct dbg_mbox, sl_vstate) + sizeof(u32));
    CHECK_EQ(offsetof(struct dbg_mbox, sl_vbad), offsetof(struct dbg_mbox, sl_vpages) + sizeof(u32));
    CHECK_EQ(offsetof(struct dbg_mbox, sl_vfirst), (offsetof(struct dbg_mbox, sl_vbad) + sizeof(u32) + 7) / 8 * 8);
    CHECK_EQ(offsetof(struct dbg_mbox, sl_vesr), offsetof(struct dbg_mbox, sl_vfirst) + sizeof(u64));
    /* then the reconnect handshake after a Type-C re-attach: four u32 */
    CHECK_EQ(offsetof(struct dbg_mbox, usb_rc_req), offsetof(struct dbg_mbox, sl_vesr) + sizeof(u64));
    CHECK_EQ(offsetof(struct dbg_mbox, usb_rc_resets), offsetof(struct dbg_mbox, usb_rc_req) + sizeof(u32));
    CHECK_EQ(offsetof(struct dbg_mbox, usb_rc_done), offsetof(struct dbg_mbox, usb_rc_resets) + sizeof(u32));
    CHECK_EQ(offsetof(struct dbg_mbox, usb_rc_result), offsetof(struct dbg_mbox, usb_rc_done) + sizeof(u32));
    /* the reconnect trigger is appended after the reconnect words; nothing before it moved */
    CHECK_EQ(offsetof(struct dbg_mbox, usb_rc_trig), offsetof(struct dbg_mbox, usb_rc_result) + sizeof(u32));
    CHECK_EQ(DBG_RC_TRIG_TYPEC, 0); /* the zeroed mailbox means a Type-C request */
    /* MON_DOCKCHANNEL's base and lock follow, in every build; nothing before them moved. dockch_lock is not the last field */
    CHECK_EQ(offsetof(struct dbg_mbox, dockch_base), (offsetof(struct dbg_mbox, usb_rc_trig) + sizeof(u32) + 7) / 8 * 8);
    CHECK_EQ(offsetof(struct dbg_mbox, dockch_lock), offsetof(struct dbg_mbox, dockch_base) + sizeof(u64));
    /* and the transport's counters for the main core's `dockch:` line; dockch_last is not the last field */
    CHECK_EQ(offsetof(struct dbg_mbox, dockch_passes), offsetof(struct dbg_mbox, dockch_lock) + sizeof(u32));
    CHECK_EQ(offsetof(struct dbg_mbox, dockch_lost), offsetof(struct dbg_mbox, dockch_passes) + 4 * sizeof(u32));
    CHECK_EQ(offsetof(struct dbg_mbox, dockch_last), offsetof(struct dbg_mbox, dockch_lost) + sizeof(u32)); /* already 8-aligned */
    /* then the RX trace ring and the last packet record (struct dockch_shared) */
    CHECK_EQ(offsetof(struct dbg_mbox, dockch), offsetof(struct dbg_mbox, dockch_last) + sizeof(u64));
    /* the native KIS words follow it, in every build; con_drop is not the last field */
    CHECK_EQ(offsetof(struct dbg_mbox, native_ev_seq), offsetof(struct dbg_mbox, dockch) + sizeof(struct dockch_shared));
    CHECK_EQ(offsetof(struct dbg_mbox, native_ev), offsetof(struct dbg_mbox, native_ev_seq) + sizeof(u32));
    CHECK_EQ(offsetof(struct dbg_mbox, native_state), offsetof(struct dbg_mbox, native_ev) + sizeof(u32));
    CHECK_EQ(offsetof(struct dbg_mbox, native_publishes), offsetof(struct dbg_mbox, native_state) + sizeof(u32));
    CHECK_EQ(offsetof(struct dbg_mbox, native_fails), offsetof(struct dbg_mbox, native_publishes) + sizeof(u32));
    CHECK_EQ(offsetof(struct dbg_mbox, native_rc), offsetof(struct dbg_mbox, native_fails) + sizeof(u32));
    CHECK_EQ(offsetof(struct dbg_mbox, native_phys), (offsetof(struct dbg_mbox, native_rc) + sizeof(s32) + 7) / 8 * 8);
    CHECK_EQ(offsetof(struct dbg_mbox, native_len), offsetof(struct dbg_mbox, native_phys) + sizeof(u64));
    CHECK_EQ(offsetof(struct dbg_mbox, native_launch_req), offsetof(struct dbg_mbox, native_len) + sizeof(u64));
    CHECK_EQ(offsetof(struct dbg_mbox, native_launch_ack), offsetof(struct dbg_mbox, native_launch_req) + sizeof(u32));
    CHECK_EQ(offsetof(struct dbg_mbox, native_latched), offsetof(struct dbg_mbox, native_launch_ack) + sizeof(u32));
    CHECK_EQ(offsetof(struct dbg_mbox, native_why), offsetof(struct dbg_mbox, native_latched) + sizeof(u32));
    /* the console's dropped-byte count follows them */
    CHECK_EQ(offsetof(struct dbg_mbox, con_drop), offsetof(struct dbg_mbox, native_why) + sizeof(u32));
    /* P:T16's obhid test-input words (docs/obhid-debug.md 1-2) are appended after con_drop; nothing before them moves */
    CHECK_EQ(offsetof(struct dbg_mbox, host_attached), offsetof(struct dbg_mbox, con_drop) + sizeof(u32));
    CHECK_EQ(offsetof(struct dbg_mbox, obhid_test), (offsetof(struct dbg_mbox, host_attached) + sizeof(u32) + 7) / 8 * 8);
    CHECK_EQ(offsetof(struct dbg_mbox, obhid_test) % 8, 0); /* one aligned 8-byte store */
    /* the cpuperf status page address (cpu-perf ) follows obhid_test */
    CHECK_EQ(offsetof(struct dbg_mbox, cpuperf_status), offsetof(struct dbg_mbox, obhid_test) + sizeof(u64));
    /* the G-TS sweep switch and its host marker (cpuperf_gts_host.h) are appended after it */
    CHECK_EQ(offsetof(struct dbg_mbox, gts_enable), offsetof(struct dbg_mbox, cpuperf_status) + sizeof(u64));
    CHECK_EQ(offsetof(struct dbg_mbox, gts_host), offsetof(struct dbg_mbox, gts_enable) + sizeof(u32));
    /* the EL2 tick's WDT re-disarm count follows (all-cores T1), padded to a multiple of 8 */
    CHECK_EQ(offsetof(struct dbg_mbox, wdt_redisarm_tick), offsetof(struct dbg_mbox, gts_host) + sizeof(u32));
    CHECK_EQ(offsetof(struct dbg_mbox, el2_lat), offsetof(struct dbg_mbox, reserved_t1) + sizeof(u32));
    CHECK_EQ(offsetof(struct dbg_mbox, cpuperf_bias_req), offsetof(struct dbg_mbox, el2_lat) + sizeof(u64));
    /* the give's SError record (dbgcore=give, review F1) is appended after the T5 words; the trailing bytes up to the guard words are alignment pad */
    CHECK_EQ(offsetof(struct dbg_mbox, serror_seen), offsetof(struct dbg_mbox, cpuperf_bias_seq) + sizeof(u32));
    CHECK(sizeof(struct dbg_mbox) <= 0x4000); /* the mailbox page bound (dbg_mbox.h) */
    CHECK_EQ(DBG_GTS_HOST_TICK, 3);
    /* the guard test request and its ack (cpuperf_greq.h) are appended after serror_seen, 8-aligned (one aligned 8-byte store each); guard_ack is the last field; no field moved */
    CHECK_EQ(offsetof(struct dbg_mbox, guard_req), (offsetof(struct dbg_mbox, serror_seen) + sizeof(u32) + 7) / 8 * 8);
    CHECK_EQ(offsetof(struct dbg_mbox, guard_req) % 8, 0);
    CHECK_EQ(offsetof(struct dbg_mbox, guard_ack), offsetof(struct dbg_mbox, guard_req) + sizeof(u64));
    /* the park probe's answer (DBG_HO_PROBE) is appended after guard_ack; park_probe_far is the last field; no field moved */
    CHECK_EQ(offsetof(struct dbg_mbox, park_probe), offsetof(struct dbg_mbox, guard_ack) + sizeof(u64));
    CHECK_EQ(offsetof(struct dbg_mbox, park_probe_esr), offsetof(struct dbg_mbox, park_probe) + 2 * sizeof(u32));
    CHECK_EQ(offsetof(struct dbg_mbox, park_pad), offsetof(struct dbg_mbox, park_probe_far) + sizeof(u64));
    /* the profiler's block address (el2_prof.h) is appended after park_pad_rsvd, 8-aligned; it is the last field; no field moved */
    CHECK_EQ(offsetof(struct dbg_mbox, el2_prof), offsetof(struct dbg_mbox, park_pad_rsvd) + sizeof(u32));
    /* the N1 boot log (wlan_boot.h) is appended after el2_prof; no field moved */
    CHECK_EQ(offsetof(struct dbg_mbox, wlan_log), offsetof(struct dbg_mbox, el2_prof) + sizeof(u64));
    /* the GIC model's address (vgic.h, `monitor vgic`) is appended after wlan_log; it is the last field; no field moved */
    CHECK_EQ(offsetof(struct dbg_mbox, el2_vgic), offsetof(struct dbg_mbox, wlan_log) + sizeof(u64));
    /* the guest debug UART's page (kdvuart.h, `monitor kd`) is appended after el2_vgic; no field moved */
    CHECK_EQ(offsetof(struct dbg_mbox, kd_vuart), offsetof(struct dbg_mbox, el2_vgic) + sizeof(u64));
    /* the hold's one-line record (dbg_hold_summary, `info`) is appended after kd_vuart; it is the last field; no field moved */
    CHECK_EQ(offsetof(struct dbg_mbox, hold_line), offsetof(struct dbg_mbox, kd_vuart) + sizeof(u64));
    CHECK_EQ(offsetof(struct dbg_mbox, hold_log), offsetof(struct dbg_mbox, hold_line) + sizeof(((struct dbg_mbox *)0)->hold_line)); /* the hold's cfg and diag lines */
    CHECK_EQ(offsetof(struct dbg_mbox, smc_telem), offsetof(struct dbg_mbox, hold_log) + sizeof(((struct dbg_mbox *)0)->hold_log)); /* the telemetry page's address */
    CHECK_EQ(offsetof(struct dbg_mbox, floor_lease), offsetof(struct dbg_mbox, smc_telem) + 8); /* the clock-floor lease: the last field */
    CHECK_EQ(offsetof(struct dbg_mbox, floor_lease) + 8, sizeof(struct dbg_mbox));
    CHECK_EQ(DBG_PROBE_NONE, 0); /* a zeroed mailbox has no answer */
    CHECK_EQ(DBG_SLV_NONE, 0); /* a zeroed mailbox asks for nothing */
    CHECK_EQ(sizeof(((struct dbg_mbox_req *)0)->text), sizeof(mb.req_text));
}
