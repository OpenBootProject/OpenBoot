// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Scripted fake SMC (fake_smc.h). Tests only. */
#include "fake_smc.h"
#include "dbg_test.h"
#include <string.h>

static void queue_msg(struct fake_smc *f, u64 due_us, u64 msg)
{
    for (u32 i = 0; i < FAKE_SMC_QUEUE_MAX; i++) {
        if (!f->queue[i].live) {
            f->queue[i] = (struct fake_smc_msg){.due_us = due_us, .msg = msg, .seq = f->seq++, .live = true};
            return;
        }
    }
    CHECK(!"fake_smc: queue full");
}

static bool fs_try_send(void *ctx, u64 msg)
{
    struct fake_smc *f = ctx;
    if (f->full || f->now < f->full_until_us)
        return false;
    if (f->nlog < FAKE_SMC_LOG_MAX)
        f->log[f->nlog++] = msg;
    else
        CHECK(!"fake_smc: send log full");

    u64 bare = msg & ~0xf000ULL;
    for (u32 i = 0; i < f->nscript; i++) {
        struct fake_smc_reply *s = &f->script[i];
        if (s->used || s->match_cmd_without_id != bare)
            continue;
        s->used = true;
        u8 id = s->force_id < 0 ? (u8)((msg >> 12) & 0xf) : (u8)(s->force_id & 0xf);
        u64 r = (u64)s->result | (u64)id << 12 | (u64)s->size_raw << 16 | (u64)s->value << 32;
        queue_msg(f, f->now + s->delay_us, r);
        break;
    }
    if (f->on_send)
        f->on_send(f, msg, f->on_send_ctx);
    return true;
}

static int fs_try_recv(void *ctx, u64 *msg)
{
    struct fake_smc *f = ctx;
    if (f->crash)
        return -1;
    s32 best = -1;
    for (u32 i = 0; i < FAKE_SMC_QUEUE_MAX; i++) {
        const struct fake_smc_msg *q = &f->queue[i];
        if (!q->live || q->due_us > f->now)
            continue;
        if (best < 0 || q->due_us < f->queue[best].due_us ||
            (q->due_us == f->queue[best].due_us && q->seq < f->queue[best].seq))
            best = (s32)i;
    }
    if (best < 0) {
        /* waiting for a reply that is queued but not yet due: the wait itself costs time */
        for (u32 i = 0; i < FAKE_SMC_QUEUE_MAX; i++)
            if (f->queue[i].live) {
                f->now += f->idle_recv_advance_us;
                break;
            }
        return 0;
    }
    f->queue[best].live = false;
    *msg = f->queue[best].msg;
    if (f->nrecv < FAKE_SMC_LOG_MAX)
        f->recv_log[f->nrecv++] = *msg;
    return 1;
}

static u64 fs_now_us(void *ctx)
{
    struct fake_smc *f = ctx;
    u64 t = f->now;
    f->now += f->step;
    f->now_calls++;
    return t;
}

void fake_smc_init(struct fake_smc *f, u64 step_us)
{
    memset(f, 0, sizeof(*f));
    f->now = 1000;
    f->step = step_us;
    f->x = (struct smc_xport){.try_send = fs_try_send, .try_recv = fs_try_recv, .now_us = fs_now_us, .ctx = f};
}

void fake_smc_script(struct fake_smc *f, u64 match_cmd_without_id, u8 result, u32 value, u16 size_raw,
                     u64 delay_us, s8 force_id)
{
    if (f->nscript >= FAKE_SMC_SCRIPT_MAX) {
        CHECK(!"fake_smc: script full");
        return;
    }
    f->script[f->nscript++] = (struct fake_smc_reply){
        .match_cmd_without_id = match_cmd_without_id,
        .result = result,
        .value = value,
        .size_raw = size_raw,
        .delay_us = delay_us,
        .force_id = force_id,
    };
}

void fake_smc_inject(struct fake_smc *f, u64 at_us, u64 msg)
{
    queue_msg(f, at_us, msg);
}

void fake_smc_advance(struct fake_smc *f, u64 us)
{
    f->now += us;
}

void fake_smc_set_time(struct fake_smc *f, u64 us)
{
    f->now = us;
}

u32 fake_smc_pending(const struct fake_smc *f)
{
    u32 n = 0;
    for (u32 i = 0; i < FAKE_SMC_QUEUE_MAX; i++)
        if (f->queue[i].live)
            n++;
    return n;
}

const struct smc_xport *fake_smc_xport(struct fake_smc *f)
{
    return &f->x;
}
