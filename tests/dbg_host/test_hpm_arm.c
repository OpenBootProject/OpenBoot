// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* hpm_arm_core.c: the debug-mux arming sequence over a fake port controller (which registers are written and in which order, what a refusal, a timeout, a
 * foreign claim and a failing bus do), the register decode, the CC-only watch with its settle time, one re-arm per episode and its caps, the poll schedule
 * and the console text. The SPMI transport and the main-loop hook are hardware glue (hpm_debug.c, hpm_arm.c): proven on the hardware, not here. */
#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "hpm_arm_core.h"
#include "dbg/native_kis_core.h"

/* ---- a fake sn201202x: reg 0x08 is the mailbox. Behaviour of the opcode write: accept (0 after `delay` polls), reject ("!CMD"), hang (stays the opcode) ---- */

enum behave { B_ACCEPT, B_REJECT, B_HANG };

struct wlog {
    u8 reg, len;
    u8 data[8];
};

static struct {
    u8 claim[4];           /* reg 0x08 */
    u8 pending[4];         /* the opcode the chip is working on */
    int delay;             /* polls of 0x08 that still read the opcode */
    enum behave behave;
    int accept_first;      /* this many opcodes are accepted before `behave` applies */
    bool abort_frees;      /* a foreign claim is freed by "ABRT" */
    int fail_read_reg;     /* -1 none */
    int fail_read_after;   /* reads of that register that still succeed */
    int fail_write_reg;    /* -1 none */
    u8 status[5], data[5], mode[4];
    struct wlog w[16];
    int nw;
    int reads[256];
    int pauses;
} F;

static void reset_fake(enum behave b)
{
    memset(&F, 0, sizeof F);
    F.behave = b;
    F.abort_frees = true;
    F.fail_read_reg = -1;
    F.fail_write_reg = -1;
    memcpy(F.mode, "APP ", 4);
}

static int f_read(void *ctx, u8 reg, u8 *buf, size_t len)
{
    (void)ctx;
    F.reads[reg]++;
    if (F.fail_read_reg == reg) {
        if (F.fail_read_after <= 0)
            return -1;
        F.fail_read_after--;
    }
    switch (reg) {
    case HPM_REG_CMD:
        memcpy(buf, F.claim, len < 4 ? len : 4);
        if (F.pending[0] && F.delay > 0) { /* still working: the register keeps the opcode */
            F.delay--;
            return 0;
        }
        if (F.pending[0]) {
            if (F.behave == B_ACCEPT || F.accept_first > 0) {
                if (F.accept_first > 0)
                    F.accept_first--;
                memset(F.claim, 0, 4);
                memset(F.pending, 0, 4);
            } else if (F.behave == B_REJECT) {
                memcpy(F.claim, "!CMD", 4);
                memset(F.pending, 0, 4);
            }
        }
        return 0;
    case HPM_REG_STATUS:
        memcpy(buf, F.status, len);
        return 0;
    case HPM_REG_DATA_STATUS:
        memcpy(buf, F.data, len);
        return 0;
    case HPM_REG_MODE:
        memcpy(buf, F.mode, len);
        return 0;
    default:
        memset(buf, 0, len);
        return 0;
    }
}

static int f_write(void *ctx, u8 reg, const u8 *buf, size_t len)
{
    (void)ctx;
    if (F.nw < 16) {
        F.w[F.nw].reg = reg;
        F.w[F.nw].len = (u8)len;
        memcpy(F.w[F.nw].data, buf, len < 8 ? len : 8);
        F.nw++;
    }
    if (F.fail_write_reg == reg)
        return -1;
    if (reg == HPM_REG_CMD) {
        if (!memcmp(buf, "ABRT", 4)) {
            if (F.abort_frees)
                memset(F.claim, 0, 4);
            return 0;
        }
        memcpy(F.claim, buf, 4); /* the register shows the opcode until the chip has answered */
        memcpy(F.pending, buf, 4);
        F.delay = 2;
    }
    return 0;
}

static void f_pause(void *ctx)
{
    (void)ctx;
    F.pauses++;
}

static const struct hpm_io IO = {f_read, f_write, f_pause, NULL};

static bool wrote(int i, u8 reg, const char *bytes, int len)
{
    return i < F.nw && F.w[i].reg == reg && F.w[i].len == len && !memcmp(F.w[i].data, bytes, len);
}

/* ---- the write policy ---- */

TEST(only_the_command_register_and_its_payload_window_may_be_written) {
    for (int r = 0; r < 256; r++)
        CHECK_EQ(hpm_write_allowed((u8)r), r == 0x08 || r == 0x09);
    CHECK(!hpm_write_allowed(0x18)); /* the interrupt clear: the SMC acknowledges events through it */
    CHECK(!hpm_write_allowed(0x16));
    CHECK(!hpm_write_allowed(0x03));
}

/* ---- the sequence ---- */

TEST(the_sequence_is_ufpf_0x81_then_kdp_in_that_order) {
    size_t n = 0;
    const struct hpm_step *s = hpm_arm_steps(&n);

    CHECK_EQ(n, 2);
    CHECK_STR(s[0].name, "UFPf");
    CHECK_MEM(s[0].op, "UFPf", 4); /* plain ASCII, first character first: not reversed */
    CHECK_EQ(s[0].len, 1);
    CHECK_EQ(s[0].data[0], 0x81);
    CHECK_STR(s[1].name, "KDP");
    CHECK_MEM(s[1].op, "KDP ", 4);
    CHECK_EQ(s[1].len, 0);
}

TEST(arming_writes_payload_then_opcode_for_each_step_and_nothing_else) {
    struct hpm_arm_result r;

    reset_fake(B_ACCEPT);
    CHECK_EQ(hpm_arm_run(&IO, &r), HPM_OK);
    CHECK_EQ(r.rc, HPM_OK);
    CHECK(r.cmd == NULL);
    CHECK_EQ(r.steps_ok, 2);
    CHECK_EQ(r.claim, 0);
    CHECK_EQ(F.nw, 3);
    CHECK(wrote(0, HPM_REG_DATA, "\x81", 1));
    CHECK(wrote(1, HPM_REG_CMD, "UFPf", 4));
    CHECK(wrote(2, HPM_REG_CMD, "KDP ", 4)); /* no payload for KDP, no write between the steps */
}

TEST(no_run_ever_writes_a_register_other_than_08_and_09) {
    enum behave all[] = {B_ACCEPT, B_REJECT, B_HANG};

    for (int b = 0; b < 3; b++) {
        for (int variant = 0; variant < 4; variant++) {
            struct hpm_arm_result r;

            reset_fake(all[b]);
            if (variant == 1)
                memcpy(F.claim, "XXXX", 4); /* a foreign claim at the start */
            if (variant == 2)
                memcpy(F.claim, "!CMD", 4);
            if (variant == 3) {
                memcpy(F.claim, "XXXX", 4);
                F.abort_frees = false;
            }
            hpm_arm_run(&IO, &r);
            for (int i = 0; i < F.nw; i++)
                CHECK(F.w[i].reg == 0x08 || F.w[i].reg == 0x09);
        }
    }
}

TEST(a_refusal_does_not_stop_the_next_step_and_is_left_in_place) {
    struct hpm_arm_result r;

    reset_fake(B_REJECT);
    CHECK_EQ(hpm_arm_run(&IO, &r), HPM_E_REJECTED);
    CHECK_EQ(r.rc, -100); /* the first failure */
    CHECK_STR(r.cmd, "UFPf");
    CHECK_EQ(r.steps_ok, 0);
    CHECK_EQ(r.steps_run, 2);
    CHECK_EQ(r.step_rc[0], HPM_E_REJECTED);
    CHECK_EQ(r.step_rc[1], HPM_E_REJECTED);
    CHECK_EQ(r.claim, HPM_CLAIM_REJECT);
    CHECK_EQ(F.nw, 3); /* payload and opcode of UFPf, then KDP: the chip may take one command and not the other; no write clears the "!CMD" */
    CHECK(wrote(1, HPM_REG_CMD, "UFPf", 4));
    CHECK(wrote(2, HPM_REG_CMD, "KDP ", 4));
    CHECK(!memcmp(F.claim, "!CMD", 4));
}

TEST(a_timeout_or_a_bus_fault_stops_the_sequence) {
    struct hpm_arm_result r;

    reset_fake(B_HANG);
    CHECK_EQ(hpm_arm_run(&IO, &r), HPM_E_TIMEOUT);
    CHECK_STR(r.cmd, "UFPf");
    CHECK_EQ(r.steps_run, 1);
    CHECK_EQ(F.nw, 2); /* KDP is not sent onto a mailbox with a command still pending */

    reset_fake(B_ACCEPT);
    F.fail_write_reg = HPM_REG_DATA;
    CHECK_EQ(hpm_arm_run(&IO, &r), HPM_E_PAYLOAD);
    CHECK_EQ(r.steps_run, 1);
    CHECK_EQ(F.nw, 1);
}

TEST(a_refusal_of_the_second_step_names_it) {
    struct hpm_arm_result r;

    reset_fake(B_REJECT);
    F.accept_first = 1; /* UFPf is accepted, then the chip refuses */
    CHECK_EQ(hpm_arm_run(&IO, &r), HPM_E_REJECTED);
    CHECK_STR(r.cmd, "KDP");
    CHECK_EQ(r.steps_ok, 1);
    CHECK_EQ(r.step_rc[0], HPM_OK);
    CHECK_EQ(r.step_rc[1], HPM_E_REJECTED);
    CHECK_EQ(r.claim, HPM_CLAIM_REJECT);
    CHECK_EQ(F.nw, 3);
}

TEST(a_chip_that_never_answers_times_out_after_the_poll_bound) {
    u32 claim = 0;

    reset_fake(B_HANG);
    CHECK_EQ(hpm_cc_exec(&IO, "KDP ", NULL, 0, &claim), HPM_E_TIMEOUT);
    CHECK_EQ(claim, 0x2050444b); /* "KDP " as the register still reads it */
    CHECK(F.reads[HPM_REG_CMD] <= HPM_POLLS + 2);
    CHECK(F.pauses <= HPM_POLLS + 2);
}

TEST(a_claim_left_by_a_refusal_counts_as_a_free_mailbox) {
    u32 claim = 0;

    reset_fake(B_ACCEPT);
    memcpy(F.claim, "!CMD", 4);
    CHECK_EQ(hpm_cc_exec(&IO, "KDP ", NULL, 0, &claim), HPM_OK);
    CHECK_EQ(F.nw, 1); /* no ABRT: just the opcode */
    CHECK(wrote(0, HPM_REG_CMD, "KDP ", 4));
}

TEST(a_foreign_claim_gets_abrt_and_the_command_goes_on_once_it_is_free) {
    u32 claim = 0;

    reset_fake(B_ACCEPT);
    memcpy(F.claim, "XXXX", 4);
    CHECK_EQ(hpm_cc_exec(&IO, "KDP ", NULL, 0, &claim), HPM_OK);
    CHECK_EQ(F.nw, 2);
    CHECK(wrote(0, HPM_REG_CMD, "ABRT", 4));
    CHECK(wrote(1, HPM_REG_CMD, "KDP ", 4));
}

TEST(a_claim_abrt_cannot_free_is_busy_and_nothing_else_is_written) {
    u32 claim = 0;

    reset_fake(B_ACCEPT);
    F.abort_frees = false;
    memcpy(F.claim, "XXXX", 4);
    CHECK_EQ(hpm_cc_exec(&IO, "UFPf", (const u8 *)"\x81", 1, &claim), HPM_E_BUSY);
    CHECK_EQ(F.nw, 1); /* only ABRT: no payload, no opcode */
    CHECK(wrote(0, HPM_REG_CMD, "ABRT", 4));
    CHECK(F.reads[HPM_REG_CMD] <= HPM_POLLS + 3);
}

TEST(bus_failures_are_reported_by_where_they_happened) {
    u32 claim = 0;

    reset_fake(B_ACCEPT);
    F.fail_read_reg = HPM_REG_CMD;
    CHECK_EQ(hpm_cc_exec(&IO, "KDP ", NULL, 0, &claim), HPM_E_IO);
    CHECK_EQ(F.nw, 0); /* the claim could not be read: nothing is written blind */

    reset_fake(B_ACCEPT);
    F.fail_write_reg = HPM_REG_DATA;
    CHECK_EQ(hpm_cc_exec(&IO, "UFPf", (const u8 *)"\x81", 1, &claim), HPM_E_PAYLOAD);
    CHECK_EQ(F.nw, 1); /* the opcode is not written after a failed payload */

    reset_fake(B_ACCEPT);
    F.fail_write_reg = HPM_REG_CMD;
    CHECK_EQ(hpm_cc_exec(&IO, "KDP ", NULL, 0, &claim), HPM_E_WRITE);

    reset_fake(B_ACCEPT);
    F.fail_read_reg = HPM_REG_CMD;
    F.fail_read_after = 1; /* the claim reads, the poll after the opcode does not */
    CHECK_EQ(hpm_cc_exec(&IO, "KDP ", NULL, 0, &claim), HPM_E_IO);
}

TEST(return_codes_have_names) {
    CHECK_STR(hpm_rc_name(HPM_OK), "ok");
    CHECK_STR(hpm_rc_name(HPM_E_REJECTED), "rejected");
    CHECK_STR(hpm_rc_name(HPM_E_TIMEOUT), "timeout");
    CHECK_STR(hpm_rc_name(HPM_E_BUSY), "busy");
    CHECK_STR(hpm_rc_name(HPM_E_IO), "io");
    CHECK_STR(hpm_rc_name(-77), "?");
}

/* ---- reading the port ---- */

TEST(a_sample_reads_status_data_status_and_mode_and_writes_nothing) {
    struct hpm_port p;
    u8 bad = 0;

    reset_fake(B_ACCEPT);
    memcpy(F.status, "\x0d\xb2\x0c\x10\x00", 5);
    memcpy(F.data, "\x10\x00\x00\x00\x00", 5);
    CHECK_EQ(hpm_sample(&IO, &p, &bad), 0);
    CHECK_MEM(p.status, F.status, 5);
    CHECK_MEM(p.data, F.data, 5);
    CHECK_MEM(p.mode, "APP ", 4);
    CHECK_EQ(F.nw, 0);

    reset_fake(B_ACCEPT);
    F.fail_read_reg = HPM_REG_DATA_STATUS;
    CHECK_EQ(hpm_sample(&IO, &p, &bad), HPM_E_IO);
    CHECK_EQ(bad, HPM_REG_DATA_STATUS);
}

static struct hpm_port port(const char *status5, const char *data5)
{
    struct hpm_port p = {{0}, {0}, {'A', 'P', 'P', ' '}};

    memcpy(p.status, status5, 5);
    memcpy(p.data, data5, 5);
    return p;
}

TEST(decode_reads_the_kext_bits) {
    struct hpm_fields f;
    struct hpm_port usb2 = port("\x0d\xb2\x0c\x10\x00", "\x10\x00\x00\x00\x00");
    struct hpm_port usb3 = port("\x01\x00\x00\x00\x00", "\x20\x00\x00\x00\x00");
    struct hpm_port dp_ufp = port("\x01\x00\x00\x00\x00", "\x80\x01\x00\x00\x00");
    struct hpm_port tbt = port("\x01\x00\x00\x00\x00", "\x00\x00\x01\x00\x00");
    struct hpm_port tbt23 = port("\x01\x00\x00\x00\x00", "\x00\x00\x80\x00\x00");

    hpm_decode(&usb2, &f);
    CHECK(f.plug && f.usb2 && !f.usb3 && !f.dp && !f.tbt && !f.ufp);
    hpm_decode(&usb3, &f);
    CHECK(f.plug && f.usb2 && f.usb3); /* the kext's USB2 flag is the OR of bits 4 and 5 */
    hpm_decode(&dp_ufp, &f);
    CHECK(f.ufp && f.dp && !f.usb2);
    hpm_decode(&tbt, &f);
    CHECK(f.tbt && !f.usb2);
    hpm_decode(&tbt23, &f);
    CHECK(f.tbt);
}

TEST(cc_only_is_a_plug_without_a_usb_connection) {
    CHECK(hpm_port_cc_only(&(struct hpm_port){{0x01}, {0}, {0}}));                     /* plug, nothing connected */
    CHECK(!hpm_port_cc_only(&(struct hpm_port){{0x00}, {0}, {0}}));                    /* no plug: absent, not CC only */
    CHECK(!hpm_port_cc_only(&(struct hpm_port){{0x01}, {0x10}, {0}}));                 /* USB2 up */
    CHECK(!hpm_port_cc_only(&(struct hpm_port){{0x01}, {0x20}, {0}}));                 /* USB3 up */
    CHECK(hpm_port_cc_only(&(struct hpm_port){{0x01}, {0x00, 0x00, 0x01}, {0}}));      /* Thunderbolt alone carries no USB2 */
    CHECK(!hpm_port_cc_only(&(struct hpm_port){{0x01}, {0x10, 0x00, 0x01}, {0}}));     /* USB2 plus Thunderbolt */
}

TEST(equality_covers_all_three_registers) {
    struct hpm_port a = port("\x01\x00\x00\x00\x00", "\x10\x00\x00\x00\x00"), b = a;

    CHECK(hpm_port_equal(&a, &b));
    b.status[4] = 1;
    CHECK(!hpm_port_equal(&a, &b));
    b = a;
    b.data[2] = 1;
    CHECK(!hpm_port_equal(&a, &b));
    b = a;
    b.mode[0] = 'D';
    CHECK(!hpm_port_equal(&a, &b));
}

/* ---- the watch ---- */

static struct hpm_port UP, CC, GONE;

static void ports(void)
{
    UP = port("\x0d\xb2\x0c\x10\x00", "\x10\x00\x00\x00\x00");
    CC = port("\x0d\xb2\x00\x10\x00", "\x00\x00\x00\x00\x00");
    GONE = port("\x00\x00\x00\x00\x00", "\x00\x00\x00\x00\x00");
}

TEST(the_first_reading_seeds_and_an_unchanged_one_is_nothing) {
    struct hpm_watch w;
    struct hpm_port prev;

    ports();
    memset(&w, 0, sizeof w);
    CHECK_EQ(hpm_watch_step(&w, &UP, 100, &prev), HPM_ACT_NONE);
    CHECK(hpm_port_equal(&prev, &UP));
    CHECK_EQ(hpm_watch_step(&w, &UP, 350, &prev), HPM_ACT_NONE);
    CHECK_EQ(w.changes, 0);
}

TEST(a_change_that_is_not_cc_only_is_logged_not_rearmed) {
    struct hpm_watch w;
    struct hpm_port prev;

    ports();
    memset(&w, 0, sizeof w);
    hpm_watch_step(&w, &UP, 0, &prev);
    CHECK_EQ(hpm_watch_step(&w, &GONE, 250, &prev), HPM_ACT_CHANGED);
    CHECK(hpm_port_equal(&prev, &UP));
    CHECK_EQ(w.changes, 1);
    CHECK_EQ(hpm_watch_step(&w, &UP, 500, &prev), HPM_ACT_CHANGED);
    CHECK_EQ(w.changes, 2);
    CHECK_EQ(w.rearms, 0);
}

TEST(cc_only_that_lasts_the_settle_time_asks_for_one_rearm_per_episode) {
    struct hpm_watch w;
    struct hpm_port prev;

    ports();
    memset(&w, 0, sizeof w);
    hpm_watch_step(&w, &UP, 0, &prev);
    CHECK_EQ(hpm_watch_step(&w, &CC, 1000, &prev), HPM_ACT_CHANGED); /* the drop: logged, the episode starts */
    CHECK_EQ(hpm_watch_cc_ms(&w, 1000), 0);
    CHECK_EQ(hpm_watch_step(&w, &CC, 1000 + HPM_CC_SETTLE_MS - 1, &prev), HPM_ACT_NONE);
    CHECK_EQ(hpm_watch_step(&w, &CC, 1000 + HPM_CC_SETTLE_MS, &prev), HPM_ACT_REARM);
    CHECK_EQ(w.rearms, 1);
    CHECK_EQ(hpm_watch_cc_ms(&w, 1000 + HPM_CC_SETTLE_MS), HPM_CC_SETTLE_MS);
    CHECK_EQ(hpm_watch_step(&w, &CC, 1000 + HPM_CC_SETTLE_MS + 60000, &prev), HPM_ACT_NONE); /* still stuck: no second try in the same episode */
    CHECK_EQ(w.rearms, 1);
}

TEST(a_plug_in_that_gets_usb_inside_the_settle_time_is_not_rearmed) {
    struct hpm_watch w;
    struct hpm_port prev;

    ports();
    memset(&w, 0, sizeof w);
    hpm_watch_step(&w, &GONE, 0, &prev);
    CHECK_EQ(hpm_watch_step(&w, &CC, 1000, &prev), HPM_ACT_CHANGED);
    CHECK_EQ(hpm_watch_step(&w, &UP, 1000 + HPM_CC_SETTLE_MS - 1, &prev), HPM_ACT_CHANGED);
    CHECK_EQ(hpm_watch_step(&w, &UP, 1000 + HPM_CC_SETTLE_MS + 5000, &prev), HPM_ACT_NONE);
    CHECK_EQ(w.rearms, 0);
    CHECK_EQ(hpm_watch_cc_ms(&w, 1000 + HPM_CC_SETTLE_MS + 5000), 0);
}

TEST(a_second_episode_waits_for_the_gap_and_the_boot_arm_counts) {
    struct hpm_watch w;
    struct hpm_port prev;
    u32 t = 0;

    ports();
    memset(&w, 0, sizeof w);
    hpm_watch_armed(&w, 0); /* the boot arm at t=0 */
    hpm_watch_step(&w, &CC, 0, &prev); /* the port is CC-only from the start */
    CHECK_EQ(hpm_watch_step(&w, &CC, HPM_CC_SETTLE_MS, &prev), HPM_ACT_NONE); /* settled, but the boot arm was less than the gap ago */
    CHECK_EQ(hpm_watch_step(&w, &CC, HPM_REARM_MIN_GAP_MS - 1, &prev), HPM_ACT_NONE);
    CHECK_EQ(hpm_watch_step(&w, &CC, HPM_REARM_MIN_GAP_MS, &prev), HPM_ACT_REARM);
    t = HPM_REARM_MIN_GAP_MS + 1;
    hpm_watch_step(&w, &UP, t, &prev); /* the episode ends */
    hpm_watch_step(&w, &CC, t + 100, &prev);
    CHECK_EQ(hpm_watch_step(&w, &CC, t + 100 + HPM_CC_SETTLE_MS, &prev), HPM_ACT_NONE); /* a new episode, but the last arm is too near */
    CHECK_EQ(hpm_watch_step(&w, &CC, HPM_REARM_MIN_GAP_MS + HPM_REARM_MIN_GAP_MS, &prev), HPM_ACT_REARM);
    CHECK_EQ(w.rearms, 2);
}

TEST(re_arms_are_capped_for_the_boot) {
    struct hpm_watch w;
    struct hpm_port prev;
    u32 t = 0, n = 0;

    ports();
    memset(&w, 0, sizeof w);
    hpm_watch_step(&w, &UP, 0, &prev);
    for (int i = 0; i < HPM_REARM_MAX + 5; i++) {
        t += HPM_REARM_MIN_GAP_MS + 1000;
        hpm_watch_step(&w, &CC, t, &prev);
        t += HPM_CC_SETTLE_MS;
        if (hpm_watch_step(&w, &CC, t, &prev) == HPM_ACT_REARM)
            n++;
        hpm_watch_step(&w, &UP, t + 10, &prev);
    }
    CHECK_EQ(n, HPM_REARM_MAX);
    CHECK_EQ(w.rearms, HPM_REARM_MAX);
}

TEST(a_clock_that_wraps_does_not_stall_the_watch) {
    struct hpm_watch w;
    struct hpm_port prev;
    u32 t0 = 0xfffffe00u;

    ports();
    memset(&w, 0, sizeof w);
    hpm_watch_step(&w, &UP, t0, &prev);
    hpm_watch_step(&w, &CC, t0, &prev);
    CHECK_EQ(hpm_watch_step(&w, &CC, t0 + HPM_CC_SETTLE_MS, &prev), HPM_ACT_REARM); /* t0 + settle wrapped past zero */
}

/* ---- the poll schedule ---- */

TEST(the_poll_runs_every_250_ms_and_backs_off_after_three_failures) {
    CHECK_EQ(hpm_poll_next(1000, 0), 1000 + HPM_POLL_MS);
    CHECK_EQ(hpm_poll_next(1000, 1), 1000 + HPM_POLL_MS);
    CHECK_EQ(hpm_poll_next(1000, HPM_POLL_FAILS - 1), 1000 + HPM_POLL_MS);
    CHECK_EQ(hpm_poll_next(1000, HPM_POLL_FAILS), 1000 + HPM_POLL_BACKOFF_MS);
    CHECK_EQ(hpm_poll_next(1000, 99), 1000 + HPM_POLL_BACKOFF_MS);
    CHECK(!hpm_poll_due(1249, 1250));
    CHECK(hpm_poll_due(1250, 1250));
    CHECK(hpm_poll_due(1251, 1250));
    CHECK(!hpm_poll_due(0xfffffff0u, 0x10u)); /* next is past the wrap */
    CHECK(hpm_poll_due(0x10u, 0xfffffff0u));
}

/* ---- the console text ---- */

TEST(the_armed_line) {
    char b[200];
    struct hpm_arm_result r = {.steps_ok = 2, .steps_run = 2};
    struct hpm_port p = port("\x0d\xb2\x0c\x10\x00", "\x10\x00\x00\x00\x00");

    hpm_fmt_arm(b, sizeof b, &r, &p);
    CHECK_STR(b, "hpm: debug mux armed (mode=APP status=0db20c1000 data_status=1000000000)");
}

TEST(the_failed_line_names_the_command_and_the_code) {
    char b[200];
    struct hpm_arm_result r = {.rc = HPM_E_REJECTED, .cmd = "UFPf", .claim = HPM_CLAIM_REJECT};
    struct hpm_port p = port("\x0d\xb2\x0c\x10\x00", "\x00\x00\x00\x00\x00");

    hpm_fmt_arm(b, sizeof b, &r, &p);
    CHECK_STR(b, "hpm: debug mux arm FAILED (UFPf rc -100 rejected; mode=APP status=0db20c1000 data_status=0000000000)");
    hpm_fmt_arm(b, sizeof b, &r, NULL);
    CHECK_STR(b, "hpm: debug mux arm FAILED (UFPf rc -100 rejected; port unreadable)");
    r = (struct hpm_arm_result){.rc = HPM_E_TIMEOUT, .cmd = "KDP", .claim = 0x2050444b, .steps_ok = 1};
    hpm_fmt_arm(b, sizeof b, &r, &p);
    CHECK(strstr(b, "FAILED (KDP rc -101 timeout;"));
    /* both steps refused: the second is named after the first */
    reset_fake(B_REJECT);
    hpm_arm_run(&IO, &r);
    hpm_fmt_arm(b, sizeof b, &r, &p);
    CHECK_STR(b, "hpm: debug mux arm FAILED (UFPf rc -100 rejected; KDP rc -100 rejected; mode=APP status=0db20c1000 data_status=0000000000)");
    /* only the second refused: it is the one named, once */
    reset_fake(B_REJECT);
    F.accept_first = 1;
    hpm_arm_run(&IO, &r);
    hpm_fmt_arm(b, sizeof b, &r, &p);
    CHECK_STR(b, "hpm: debug mux arm FAILED (KDP rc -100 rejected; mode=APP status=0db20c1000 data_status=0000000000)");
}

TEST(the_mode_prints_as_text_with_unprintables_as_dots) {
    char b[200];
    struct hpm_port p = port("\x01\x00\x00\x00\x00", "\x00\x00\x00\x00\x00");

    memcpy(p.mode, "DBMa", 4);
    hpm_fmt_port(b, sizeof b, &p, false);
    CHECK_STR(b, "status=0100000000 data=0000000000 mode=DBMa");
    memcpy(p.mode, "\x00\x01zz", 4);
    hpm_fmt_port(b, sizeof b, &p, false);
    CHECK(strstr(b, "mode=..zz"));
    memcpy(p.mode, "APP ", 4);
    hpm_fmt_port(b, sizeof b, &p, true);
    CHECK_STR(b, "status=0100000000 data=0000000000 mode=APP plug=1 usb2=0 usb3=0 dp=0 tbt=0 ufp=0");
}

TEST(the_flags_text) {
    char b[80];
    struct hpm_port p = port("\x01\x00\x00\x00\x00", "\xb0\x01\x01\x00\x00");

    hpm_fmt_flags(b, sizeof b, &p);
    CHECK_STR(b, "plug=1 usb2=1 usb3=1 dp=1 tbt=1 ufp=1");
    p = port("\x00\x00\x00\x00\x00", "\x00\x00\x00\x00\x00");
    hpm_fmt_flags(b, sizeof b, &p);
    CHECK_STR(b, "plug=0 usb2=0 usb3=0 dp=0 tbt=0 ufp=0");
}

TEST(the_diff_names_only_what_changed) {
    char b[200];
    struct hpm_port a = port("\x0d\xb2\x0c\x10\x00", "\x10\x00\x00\x00\x00"), c = a;

    hpm_fmt_diff(b, sizeof b, &a, &c);
    CHECK_STR(b, "same");
    memset(c.data, 0, 5);
    hpm_fmt_diff(b, sizeof b, &a, &c);
    CHECK_STR(b, "data 1000000000->0000000000");
    c.status[2] = 0;
    memcpy(c.mode, "DBMa", 4);
    hpm_fmt_diff(b, sizeof b, &a, &c);
    CHECK_STR(b, "status 0db20c1000->0db2001000 data 1000000000->0000000000 mode APP->DBMa");
}

/* the on-screen line of a change of the port (hpm_arm.c puts it in the UI's event log): the state first, then why */
TEST(a_port_change_reads_as_one_line_with_the_state_and_the_reason) {
    char b[200];
    struct hpm_port none = port("\x00\x00\x00\x00\x00", "\x00\x00\x00\x00\x00");
    struct hpm_port cc = port("\x01\x00\x00\x00\x00", "\x00\x00\x00\x00\x00");
    struct hpm_port usb2 = port("\x01\x00\x00\x00\x00", "\x10\x00\x00\x00\x00");
    struct hpm_port usb3dp = port("\x01\x00\x00\x00\x00", "\x20\x01\x00\x00\x00");
    struct hpm_port cc_bits = port("\x01\x00\x0c\x00\x00", "\x00\x00\x00\x00\x00");
    struct hpm_port dbm = cc;

    hpm_fmt_event(b, sizeof b, &none, &cc);
    CHECK_STR(b, "CC-only, plug in (status=0100000000 data=0000000000 mode=APP)");
    hpm_fmt_event(b, sizeof b, &cc, &usb2);
    CHECK_STR(b, "USB2, was CC-only (status=0100000000 data=1000000000 mode=APP)");
    hpm_fmt_event(b, sizeof b, &usb2, &usb3dp);
    CHECK_STR(b, "USB3+DP, was USB2 (status=0100000000 data=2001000000 mode=APP)");
    hpm_fmt_event(b, sizeof b, &usb3dp, &none);
    CHECK_STR(b, "no plug, unplug (status=0000000000 data=0000000000 mode=APP)");
    hpm_fmt_event(b, sizeof b, &usb2, &cc);
    CHECK_STR(b, "CC-only, was USB2 (status=0100000000 data=0000000000 mode=APP)");
    memcpy(dbm.mode, "DBMa", 4);
    hpm_fmt_event(b, sizeof b, &cc, &dbm);
    CHECK_STR(b, "CC-only, mode APP->DBMa (status=0100000000 data=0000000000 mode=DBMa)");
    hpm_fmt_event(b, sizeof b, &cc, &cc_bits);
    CHECK_STR(b, "CC-only, status bits changed (status=01000c0000 data=0000000000 mode=APP)");
    CHECK(hpm_fmt_event(b, 20, &cc, &usb2) > 20); /* truncated, as snprintf does */
}

TEST(the_received_vdm_register_decodes_seq_sop_count_and_little_endian_words) {
    char b[128];
    const u8 raw[9] = {0xa2 /* seq 5, sop 0, n 2 */, 0x41, 0x80, 0x00, 0xff, 0x78, 0x56, 0x34, 0x12};
    const u8 sop1[9] = {0x4b /* seq 2, sop 1, n 3 */};

    hpm_fmt_vdm_rx(b, sizeof b, raw, 9);
    CHECK_STR(b, "seq=5 sop=0 n=2 w0=0xff008041 w1=0x12345678");
    hpm_fmt_vdm_rx(b, sizeof b, sop1, 9);
    CHECK_STR(b, "seq=2 sop=1 n=3 w0=0x00000000 w1=0x00000000");
    hpm_fmt_vdm_rx(b, sizeof b, raw, 5); /* only one word fits */
    CHECK_STR(b, "seq=5 sop=0 n=2 w0=0xff008041");
    hpm_fmt_vdm_rx(b, sizeof b, raw, 0);
    CHECK_STR(b, "seq=? sop=? n=?");
    hpm_fmt_hex(b, sizeof b, raw, 3);
    CHECK_STR(b, "a24180");
}

TEST(the_vdm_watch_baselines_once_then_reports_any_change_of_the_bytes_and_tags_known_words) {
    struct hpm_vdm_watch w = {0};
    char b[160];
    const u8 a[9] = {0x42, 0xc1, 0x01, 0xac, 0x05, 0x14, 0, 0, 0};
    u8 dbg[9] = {0x62 /* seq 3 */, 0x12, 0x80, 0xac, 0x05, 0x06, 0x46, 0x82, 0x01};
    u8 d2[9];

    CHECK_EQ(hpm_vdm_step(&w, a, 9), HPM_VDM_BASELINE);
    CHECK_EQ(hpm_vdm_step(&w, a, 9), HPM_VDM_NONE);
    CHECK_EQ(w.changes, 0);
    hpm_fmt_vdm_event(b, sizeof b, 0x4f, a, 9, true);
    CHECK_STR(b, "vdm rx at boot seq=2 sop=0 n=2 w0=0x05ac01c1 w1=0x00000014");
    CHECK_EQ(hpm_vdm_step(&w, dbg, 9), HPM_VDM_CHANGED);
    CHECK_EQ(w.changes, 1);
    hpm_fmt_vdm_event(b, sizeof b, 0x4f, dbg, 9, false);
    CHECK_STR(b, "vdm rx seq=3 sop=0 n=2 w0=0x05ac8012 w1=0x01824606 (debugusb)");
    memcpy(d2, dbg, 9);
    d2[8] = 0x00; /* a change in a payload byte alone, seq unchanged (bit 25 stays clear) */
    CHECK_EQ(hpm_vdm_step(&w, d2, 9), HPM_VDM_CHANGED);
    CHECK_EQ(hpm_vdm_step(&w, d2, 9), HPM_VDM_NONE);
    CHECK(hpm_vdm_tag(d2, 9) == NULL);
    d2[1] = 0x01; /* w0 not the Apple debug VDM: the debugusb tag needs it */
    d2[5] = 0x06; d2[6] = 0x46; d2[7] = 0x82; d2[8] = 0x01;
    CHECK(hpm_vdm_tag(d2, 9) == NULL);
    memcpy(d2, dbg, 9);
    d2[5] = 0x06; d2[6] = 0x03; d2[7] = 0x84; d2[8] = 0x01;
    CHECK_STR(hpm_vdm_tag(d2, 9), "serial");
    d2[5] = 0x05; d2[6] = 0x01; d2[7] = 0; d2[8] = 0;
    CHECK_STR(hpm_vdm_tag(d2, 9), "reboot");
    d2[5] = 0x06;
    CHECK_STR(hpm_vdm_tag(d2, 9), "dfu");
    CHECK(hpm_vdm_tag(d2, 5) == NULL);
    /* the debug-USB exit: action 0x4606 with bit 25 set in w1 */
    memcpy(d2, dbg, 9);
    d2[8] = 0x03; /* w1 = 0x03824606 */
    CHECK_STR(hpm_vdm_tag(d2, 9), "debugusb-exit");
    d2[8] = 0x01; d2[7] = 0x82; d2[6] = 0x46; d2[5] = 0x07; /* another action: not tagged */
    CHECK(hpm_vdm_tag(d2, 9) == NULL);
    CHECK(hpm_vdm_tag_is_debugusb("debugusb"));
    CHECK(!hpm_vdm_tag_is_debugusb("debugusb-exit"));
    CHECK(!hpm_vdm_tag_is_debugusb("serial"));
    CHECK(!hpm_vdm_tag_is_debugusb(NULL));
}

TEST(baseline_debugusb_is_a_publish_trigger) {
    CHECK_EQ(hpm_vdm_native_event(HPM_VDM_BASELINE, "debugusb"), NEV_BOOT_RECORD);
}

TEST(changed_debugusb_is_a_record) {
    CHECK_EQ(hpm_vdm_native_event(HPM_VDM_CHANGED, "debugusb"), NEV_RECORD);
}

TEST(other_tags_and_none_are_not_triggers) {
    CHECK_EQ(hpm_vdm_native_event(HPM_VDM_CHANGED, "reboot"), -1);
    CHECK_EQ(hpm_vdm_native_event(HPM_VDM_CHANGED, "serial"), -1);
    CHECK_EQ(hpm_vdm_native_event(HPM_VDM_BASELINE, NULL), -1);
    CHECK_EQ(hpm_vdm_native_event(HPM_VDM_NONE, "debugusb"), -1);
}

/* the tick watch of a boot with no debug core (all-cores plan): the first reading is the baseline, a debugusb record latches whether it is the baseline or a change, and the latch is sticky */
TEST(tick_watch_latches_on_a_debugusb_change_and_stays) {
    const u8 none[9] = {0};
    const u8 dbg[9] = {0x22, 0x12, 0x80, 0xac, 0x05, 0x06, 0x46, 0x82, 0x01};
    const u8 reboot[9] = {0x22, 0x12, 0x80, 0xac, 0x05, 0x05, 0x01, 0x00, 0x00};
    struct hpm_tick_watch t = {0};

    CHECK(!hpm_tick_watch_step(&t, none, 9)); /* baseline of an empty record */
    CHECK(!hpm_tick_watch_step(&t, none, 9));
    CHECK(!hpm_tick_watch_step(&t, reboot, 9)); /* another tag changed: not a debugusb */
    CHECK(hpm_tick_watch_step(&t, dbg, 9));
    CHECK(hpm_tick_watch_step(&t, none, 9)); /* sticky */
    CHECK_EQ(t.reads, 5);
}

TEST(tick_watch_latches_on_a_debugusb_baseline) {
    const u8 dbg[9] = {0x22, 0x12, 0x80, 0xac, 0x05, 0x06, 0x46, 0x82, 0x01};
    struct hpm_tick_watch t = {0};

    CHECK(hpm_tick_watch_step(&t, dbg, 9)); /* a record already there at boot may be stale; the TX-only relay takes it (a FIFO nobody reads costs nothing) */
}

TEST(the_0x4d_record_is_read_as_9_bytes_and_decodes_like_0x4f_with_the_raw_bytes_kept) {
    /* the hardware record of 2026-11-13 after macvdmtool debugusb: first byte 0x22 = seq 1, sop 0, n 2 */
    const u8 mb[9] = {0x22, 0x12, 0x80, 0xac, 0x05, 0x06, 0x46, 0x82, 0x01};
    struct hpm_vdm_watch m = {0};
    char b[200];

    CHECK_EQ(HPM_VDM_MBOX_LEN, 9);
    CHECK_EQ(hpm_vdm_step(&m, mb, HPM_VDM_MBOX_LEN), HPM_VDM_BASELINE);
    hpm_fmt_vdm_event(b, sizeof b, 0x4d, mb, 9, false);
    CHECK_STR(b, "vdm rx(0x4d) seq=1 sop=0 n=2 w0=0x05ac8012 w1=0x01824606 (debugusb) raw=221280ac0506468201");
    hpm_fmt_vdm_event(b, sizeof b, 0x4d, mb, 9, true);
    CHECK_STR(b, "vdm rx(0x4d) at boot seq=1 sop=0 n=2 w0=0x05ac8012 w1=0x01824606 (debugusb) raw=221280ac0506468201");
    hpm_fmt_vdm_event(b, sizeof b, 0x4f, mb, 9, false); /* 0x4f is unchanged: no raw, no (0x4d) */
    CHECK_STR(b, "vdm rx seq=1 sop=0 n=2 w0=0x05ac8012 w1=0x01824606 (debugusb)");
}

TEST(a_port_change_is_a_warning_only_while_the_port_is_CC_only_and_was_not_just_plugged_in) {
    struct hpm_port none = port("\x00\x00\x00\x00\x00", "\x00\x00\x00\x00\x00");
    struct hpm_port cc = port("\x01\x00\x00\x00\x00", "\x00\x00\x00\x00\x00");
    struct hpm_port cc_bits = port("\x01\x00\x0c\x00\x00", "\x00\x00\x00\x00\x00");
    struct hpm_port usb2 = port("\x01\x00\x00\x00\x00", "\x10\x00\x00\x00\x00");

    CHECK_EQ(hpm_event_level(&none, &cc), 1);    /* a plug-in is CC-only for a moment before USB comes up */
    CHECK_EQ(hpm_event_level(&cc, &usb2), 1);
    CHECK_EQ(hpm_event_level(&usb2, &none), 1);
    CHECK_EQ(hpm_event_level(&usb2, &cc), 2);    /* USB went away under a plugged cable */
    CHECK_EQ(hpm_event_level(&cc, &cc_bits), 2); /* and stays that way */
}

/* ---- the deaf-boot trace (read only): the line and its schedule ---- */

TEST(trace_line_has_the_four_registers_the_mode_and_the_pmu_crumb) {
    struct hpm_trace t = {.n = 3, .t_ms = 10012, .pwr_ok = true, .pwr = 0x00, .int_ok = true, .port_ok = true, .crumb_ok = true, .boot_stage = 0x30, .error_count = 1, .error_stage = 0x00};
    char b[300];

    memcpy(t.intev, "\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b", HPM_INT_EVENT_LEN);
    memcpy(t.port.status, "\xf3\x00\x00\x00\x00", 5);
    memcpy(t.port.data, "\x0c\x00\x00\x00\x00", 5);
    memcpy(t.port.mode, "APP ", 4);
    hpm_fmt_trace(b, sizeof b, &t);
    CHECK(strstr(b, "hpm: trace #3 +10012ms pwr=0x00 int=0102030405060708090a0b ") == b);
    CHECK(strstr(b, "status=f300000000 data=0c00000000 mode=APP"));
    CHECK(strstr(b, " | pmu boot_stage=0x30 error_count=1 error_stage=0x00"));
}

TEST(trace_line_marks_every_register_that_could_not_be_read_and_a_missing_crumb) {
    struct hpm_trace t = {.n = 1, .t_ms = 0, .bad_reg = 0x1a};
    char b[300];

    hpm_fmt_trace(b, sizeof b, &t);
    CHECK_STR(b, "hpm: trace #1 +0ms pwr=? int=? port=unreadable(reg 0x1a) | pmu crumb=unread");
}

TEST(trace_line_is_cut_cleanly_in_a_small_buffer) {
    struct hpm_trace t = {.n = 1, .pwr_ok = true, .int_ok = true, .port_ok = true, .crumb_ok = true};
    char b[40];

    hpm_fmt_trace(b, sizeof b, &t);
    CHECK(strlen(b) < sizeof b); /* terminated, no overrun (the -fsanitize build would trap) */
}

TEST(trace_schedule_is_one_line_every_5s_for_24_lines_and_survives_the_clock_wrap) {
    u32 next = 0, now = 1000, count = 0;

    CHECK_EQ(hpm_trace_due(0, now, 0), 1);          /* the first poll of the boot is due at once */
    while (count < HPM_TRACE_MAX) {
        u32 n = hpm_trace_due(count, now, next);

        CHECK_EQ(n, count + 1);
        count++;
        next = now + HPM_TRACE_MS;
        CHECK_EQ(hpm_trace_due(count, now + HPM_TRACE_MS - 1, next), 0); /* not before 5 s */
        now += HPM_TRACE_MS;
    }
    CHECK_EQ(hpm_trace_due(count, now + 100 * HPM_TRACE_MS, next), 0);   /* the 25th never comes */
    CHECK_EQ(hpm_trace_due(3, 0x10u, 0xfffffff8u), 4); /* 32-bit ms wrap: 0x18 past the stored time is due */
    CHECK_EQ(hpm_trace_due(3, 0xfffffff0u, 0xfffffff8u), 0);
}

TEST(the_trace_reads_the_chip_only_through_the_read_registers_it_names) {
    /* the trace's registers: the read-only decode in hpm_arm_core.c never writes, and none of the four is writable by hpm_write_allowed */
    CHECK(!hpm_write_allowed(HPM_REG_POWER_STATE));
    CHECK(!hpm_write_allowed(HPM_REG_INT_EVENT));
    CHECK(!hpm_write_allowed(HPM_REG_STATUS));
    CHECK(!hpm_write_allowed(HPM_REG_DATA_STATUS));
    CHECK(!hpm_write_allowed(HPM_REG_MODE));
}
