/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See floor_lease.h. The two stores are m->zero in end_lease (only from FL_ST_HELD) and in clear_stray (only a registered word that is not 0 and has no lease). */
#include "floor_lease.h"

void fl_init(struct floor_lease *l, u64 pool, u64 pool_len)
{
    *l = (struct floor_lease){.pool = pool, .pool_len = pool_len};
}

static bool addr_ok(const struct floor_lease *l, u64 a)
{
    return l->pool && l->pool_len >= 4 && !(a & 3) && a >= l->pool && a - l->pool <= l->pool_len - 4;
}

/* why a lease may not be held now */
static u32 refusal(const struct fl_env *e)
{
    if (!e->gpu_fresh)
        return FL_E_NOTEMP;
    if (e->gpu_mc > FL_GPU_MAX_MC)
        return FL_E_HOT;
    return e->guard_normal ? FL_OK : FL_E_GUARD;
}

static bool end_lease(struct floor_lease *l, const struct fl_mem *m, u32 why)
{
    if (l->state != FL_ST_HELD)
        return false;
    m->zero(l->addr);
    l->state = FL_ST_CLEARED;
    l->until_ms = 0;
    l->why = why;
    l->cleared++;
    return true;
}

static bool clear_stray(struct floor_lease *l, const struct fl_mem *m)
{
    if (!l->addr || l->state == FL_ST_HELD || !m->load(l->addr))
        return false;
    m->zero(l->addr);
    l->state = FL_ST_CLEARED;
    l->why = FL_E_STRAY;
    l->stray++;
    return true;
}

static void forget(struct floor_lease *l)
{
    l->addr = 0;
    l->state = FL_ST_NONE;
}

static u64 reg(struct floor_lease *l, const struct fl_mem *m, u64 a, u64 token)
{
    if (l->addr)
        return FL_E_AGAIN;
    if (token <= l->token)
        return FL_E_TOKEN;
    if (!addr_ok(l, a))
        return FL_E_ADDR;
    if (m->load(a))
        return FL_E_NOTZERO;
    l->addr = a;
    l->token = token;
    l->state = FL_ST_IDLE;
    l->why = FL_OK;
    return FL_OK;
}

static u64 renew(struct floor_lease *l, const struct fl_mem *m, const struct fl_env *e, u64 now_ms)
{
    u32 why;

    if (!l->addr)
        return FL_E_NOREG;
    why = refusal(e);
    if (why) {
        l->refused++;
        (void)end_lease(l, m, why);
        return why;
    }
    l->until_ms = now_ms + FL_LEASE_MS;
    l->state = FL_ST_HELD;
    l->renews++;
    return FL_OK;
}

u64 fl_call(struct floor_lease *l, const struct fl_mem *m, const struct fl_env *e, u64 now_ms, u64 op, u64 a, u64 b)
{
    switch (op) {
        case FL_OP_PROBE:
            return FL_VERSION;
        case FL_OP_REGISTER:
            return reg(l, m, a, b);
        case FL_OP_RENEW:
            return renew(l, m, e, now_ms);
        case FL_OP_RELEASE:
            if (!l->addr)
                return FL_E_NOREG;
            l->state = FL_ST_IDLE;
            l->until_ms = 0;
            return FL_OK;
        case FL_OP_UNREGISTER:
            if (!end_lease(l, m, FL_E_UNREG))
                (void)clear_stray(l, m);
            forget(l);
            return FL_OK;
    }
    return FL_E_OP;
}

bool fl_check(struct floor_lease *l, const struct fl_mem *m, const struct fl_env *e, u64 now_ms)
{
    u32 why;

    if (l->state != FL_ST_HELD)
        return clear_stray(l, m);
    if (now_ms >= l->until_ms || l->until_ms - now_ms > FL_LEASE_MS)
        return end_lease(l, m, FL_E_EXPIRED);
    why = refusal(e);
    return why ? end_lease(l, m, why) : false;
}

bool fl_park(struct floor_lease *l, const struct fl_mem *m)
{
    bool ended = end_lease(l, m, FL_E_PARK) || clear_stray(l, m);

    l->addr = 0; /* the guest is gone: nothing is registered any more; the state keeps saying what happened */
    if (l->state == FL_ST_IDLE)
        l->state = FL_ST_NONE;
    return ended;
}

const char *fl_why_name(u32 why)
{
    static const char *const n[FL_WHY_N] = {
        [FL_OK] = "ok",       [FL_E_NOREG] = "not-registered", [FL_E_ADDR] = "address",   [FL_E_AGAIN] = "registered-already", [FL_E_NOTEMP] = "no-gpu-reading",
        [FL_E_HOT] = "gpu-hot", [FL_E_GUARD] = "guard",        [FL_E_TOKEN] = "token",    [FL_E_NOTZERO] = "word-not-zero",    [FL_E_OP] = "op",
        [FL_E_EXPIRED] = "not-renewed", [FL_E_PARK] = "guest-stopped", [FL_E_UNREG] = "unregistered", [FL_E_STRAY] = "raised-without-lease",
    };

    return why < FL_WHY_N ? n[why] : "?";
}
