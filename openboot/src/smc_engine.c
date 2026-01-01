/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* SMC request engine (smc_engine.h, design D§5.1.2). Pure.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with
 * EL2-backed registers), later a native Windows driver. */

#include "smc_engine.h"
#include "smc_proto.h"

void smc_eng_init(struct smc_engine *e, const struct smc_xport *x, u32 timeout_us, u8 first_id)
{
    e->x = x;
    e->timeout_us = timeout_us ? timeout_us : SMC_REQ_TIMEOUT_US;
    e->next_id = first_id & 0xf;
    for (u32 i = 0; i < SMC_ENG_IDS; i++) {
        e->state[i] = SMC_REQ_FREE;
        e->sent_us[i] = 0;
        e->reply[i] = 0;
    }
    e->consecutive_timeouts = 0;
    e->dead = false;
    e->extra_op = 0;
    e->ctr = (struct smc_engine_ctr){0};
}

bool smc_eng_set_timeout(struct smc_engine *e, u32 timeout_us)
{
    for (u32 i = 0; i < SMC_ENG_IDS; i++)
        if (e->state[i] == SMC_REQ_SENT)
            return false;
    e->timeout_us = timeout_us ? timeout_us : SMC_REQ_TIMEOUT_US;
    return true;
}

/* Elapsed time by u64 subtraction: a clock that went backwards reads as a huge age, so the
 * request times out (a missing sample is treated as hot by the guard). */
static bool expired(const struct smc_engine *e, u8 id, u64 now)
{
    return now - e->sent_us[id] > e->timeout_us;
}

static void check_dead(struct smc_engine *e)
{
    u32 lost = 0;
    for (u32 i = 0; i < SMC_ENG_IDS; i++)
        if (e->state[i] == SMC_REQ_LOST)
            lost++;
    if (e->consecutive_timeouts >= SMC_ENG_DEAD_TIMEOUTS || lost == SMC_ENG_IDS)
        e->dead = true;
}

static void time_out(struct smc_engine *e, u8 id)
{
    e->state[id] = SMC_REQ_LOST;
    e->ctr.timeouts++;
    if (e->consecutive_timeouts < 0xff)
        e->consecutive_timeouts++;
    check_dead(e);
}

void smc_eng_allow_op(struct smc_engine *e, u8 op)
{
    e->extra_op = op;
}

int smc_eng_submit(struct smc_engine *e, u64 cmd_without_id, u8 *id)
{
    if (e->dead)
        return SMC_ENG_EIO;
    if (!smc_op_allowed((u8)cmd_without_id) && !(e->extra_op && (u8)cmd_without_id == e->extra_op)) {
        e->ctr.perm++;
        return SMC_ENG_EPERM;
    }
    if (cmd_without_id & 0xf000ULL)
        return SMC_ENG_EINVAL;

    u8 pick = 0xff;
    for (u32 i = 0; i < SMC_ENG_IDS; i++) {
        u8 c = (u8)((e->next_id + i) & 0xf);
        if (e->state[c] == SMC_REQ_FREE) {
            pick = c;
            break;
        }
    }
    if (pick == 0xff)
        return SMC_ENG_EBUSY;

    /* Stamped before the send, so the timeout never runs later than timeout_us after the send. */
    u64 now = e->x->now_us(e->x->ctx);
    if (!e->x->try_send(e->x->ctx, smc_with_id(cmd_without_id, pick))) {
        e->ctr.full++;
        return SMC_ENG_EBUSY;
    }
    e->state[pick] = SMC_REQ_SENT;
    e->sent_us[pick] = now;
    e->reply[pick] = 0;
    e->next_id = (u8)((pick + 1) & 0xf);
    e->ctr.sent++;
    *id = pick;
    return 0;
}

void smc_eng_pump(struct smc_engine *e)
{
    if (e->dead)
        return;

    for (u32 n = 0; n < SMC_ENG_PUMP_MAX; n++) {
        u64 m = 0;
        int rc = e->x->try_recv(e->x->ctx, &m);
        if (rc < 0) {
            e->ctr.crashed++;
            e->dead = true;
            return;
        }
        if (rc == 0)
            break;

        struct smc_reply r;
        smc_dec_reply(m, &r);
        if (smc_reply_is_notification(&r)) {
            e->ctr.notif++;
            continue;
        }
        switch (e->state[r.id]) {
        case SMC_REQ_SENT:
            e->reply[r.id] = m;
            e->state[r.id] = SMC_REQ_DONE;
            e->ctr.done++;
            if (r.result != 0)
                e->ctr.err++;
            e->consecutive_timeouts = 0;
            break;
        case SMC_REQ_LOST:
            e->ctr.late++;
            e->state[r.id] = SMC_REQ_FREE;
            break;
        default: /* FREE or DONE: nobody waits for this reply */
            e->ctr.stray++;
            break;
        }
    }

    u64 now = e->x->now_us(e->x->ctx);
    for (u32 i = 0; i < SMC_ENG_IDS; i++)
        if (e->state[i] == SMC_REQ_SENT && expired(e, (u8)i, now))
            time_out(e, (u8)i);
}

int smc_eng_poll(struct smc_engine *e, u8 id, u64 *reply)
{
    if (id >= SMC_ENG_IDS)
        return SMC_ENG_EINVAL;

    switch (e->state[id]) {
    case SMC_REQ_DONE:
        *reply = e->reply[id];
        e->state[id] = SMC_REQ_FREE;
        return (u8)e->reply[id] == 0 ? 1 : SMC_ENG_EIO;
    case SMC_REQ_LOST:
        return SMC_ENG_ETIMEDOUT;
    case SMC_REQ_SENT:
        if (e->dead) {
            e->state[id] = SMC_REQ_LOST;
            return SMC_ENG_EIO;
        }
        if (expired(e, id, e->x->now_us(e->x->ctx))) {
            time_out(e, id);
            return SMC_ENG_ETIMEDOUT;
        }
        return 0;
    default:
        return SMC_ENG_EINVAL;
    }
}

int smc_eng_run(struct smc_engine *e, u64 cmd_without_id, u64 *reply)
{
    u64 start = e->x->now_us(e->x->ctx);
    u8 id = 0;
    int rc;

    for (;;) {
        rc = smc_eng_submit(e, cmd_without_id, &id);
        if (rc != SMC_ENG_EBUSY)
            break;
        smc_eng_pump(e);
        if (e->x->now_us(e->x->ctx) - start > e->timeout_us)
            return SMC_ENG_EBUSY;
    }
    if (rc != 0)
        return rc;

    /* Terminates: poll times the ID out once the transport clock passes sent_us + timeout_us. */
    for (;;) {
        smc_eng_pump(e);
        rc = smc_eng_poll(e, id, reply);
        if (rc == 1)
            return 0;
        if (rc != 0)
            return rc;
    }
}
