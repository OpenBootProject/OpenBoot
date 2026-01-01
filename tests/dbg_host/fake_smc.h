// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Scripted fake SMC for the engine host tests (tests only). A script entry answers the first sent
 * word whose ID-less form equals match_cmd_without_id, after delay_us of fake time; injected
 * messages (notifications, strays) appear at a given time. Due messages come out of try_recv in
 * due-time order, ties in the order they were queued, so out-of-order replies are scripted by delay.
 * The clock is a u64 that advances by `step` on every now_us() call (now_us returns the value
 * before the step). */
#ifndef FAKE_SMC_H
#define FAKE_SMC_H

#include "smc_engine.h"
#include "types.h"

#define FAKE_SMC_SCRIPT_MAX 64
#define FAKE_SMC_QUEUE_MAX 128
#define FAKE_SMC_LOG_MAX 512

struct fake_smc_reply {
    u64 match_cmd_without_id;
    u8 result;
    u32 value;
    u16 size_raw;
    u64 delay_us;
    s8 force_id; /* -1: echo the request's ID */
    bool used;
};

struct fake_smc_msg {
    u64 due_us;
    u64 msg;
    u32 seq;
    bool live;
};

struct fake_smc {
    struct fake_smc_reply script[FAKE_SMC_SCRIPT_MAX];
    u32 nscript;
    struct fake_smc_msg queue[FAKE_SMC_QUEUE_MAX];
    u32 seq;
    bool full;          /* try_send returns false */
    u64 full_until_us;  /* try_send returns false while now < full_until_us */
    bool crash;         /* try_recv returns -1 */
    u64 now, step;
    u64 idle_recv_advance_us; /* try_recv that finds only not-yet-due messages moves the clock by this much (0: never) */
    u32 now_calls;
    u64 log[FAKE_SMC_LOG_MAX];      /* words accepted by try_send */
    u32 nlog;
    u64 recv_log[FAKE_SMC_LOG_MAX]; /* words handed out by try_recv */
    u32 nrecv;
    /* optional: called at the end of every accepted try_send (after the scripted reply is queued),
     * so a test can fill a fake shmem, crash the transport or move the clock at a given request */
    void (*on_send)(struct fake_smc *f, u64 msg, void *ctx);
    void *on_send_ctx;
    struct smc_xport x;
};

void fake_smc_init(struct fake_smc *f, u64 step_us);
void fake_smc_script(struct fake_smc *f, u64 match_cmd_without_id, u8 result, u32 value, u16 size_raw,
                     u64 delay_us, s8 force_id);
void fake_smc_inject(struct fake_smc *f, u64 at_us, u64 msg);
void fake_smc_advance(struct fake_smc *f, u64 us);
void fake_smc_set_time(struct fake_smc *f, u64 us);
u32 fake_smc_pending(const struct fake_smc *f); /* queued messages not yet handed out */
const struct smc_xport *fake_smc_xport(struct fake_smc *f);

#endif
