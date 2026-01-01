/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* EL2 fan controller (fanctl.h). Compiled only with CPUPERF_FANS=1: a default image has no object of this file, and no other file
 * names the SMC write opcode. */
#include "dbg/dbg_config.h" /* CPUPERF_FANS comes from build/dbg_cfg.h */
#ifdef CPUPERF_FANS
#include "fanctl.h"
#include "smc_proto.h"
#include "smc_value.h"
#include <stdio.h> /* snprintf for the deferred console notes (no printf here) */

enum { OP_NONE = 0, OP_RD_MN, OP_RD_MX, OP_RD_AC, OP_RD_TG, OP_WR_MD, OP_WR_TG, OP_RD_MD };
#define INIT_STEPS 6u          /* Mn0 Mx0 Mn1 Mx1 Ac0 Ac1 */
#define CYCLE_STEPS (FAN_N * 5u) /* per fan: md write (on a change), Ac, Tg read, md read, Tg write */

u32 fan_flt_enc(s32 milli)
{
    if (milli <= 0)
        return 0;
    u32 r = ((u32)milli + 500u) / 1000u;
    if (r == 0)
        return 0;
    if (r > 0xffffffu)
        r = 0xffffffu;
    u32 e = 31u - (u32)__builtin_clz(r);
    return ((127u + e) << 23) | ((r << (23u - e)) & 0x7fffffu);
}

bool fan_flt_dec(u32 bits, s32 *milli)
{
    s32 m = 0;

    if (!milli || (bits >> 31) || smc_flt_bits_to_milli(bits, &m) != SMC_VAL_OK)
        return false;
    *milli = m;
    return true;
}

static const struct { s32 t_mc, f0_m; } CURVE[] = {{90000, 1350000}, {95000, 2200000}, {100000, 3455000}, {105000, 5349000}};

s32 fan_curve_m(s32 t_mc)
{
    const u32 n = sizeof CURVE / sizeof CURVE[0];

    if (t_mc <= CURVE[0].t_mc)
        return CURVE[0].f0_m;
    for (u32 i = 1; i < n; i++) {
        if (t_mc < CURVE[i].t_mc)
            return CURVE[i - 1].f0_m + (s32)(((s64)(CURVE[i].f0_m - CURVE[i - 1].f0_m) * (t_mc - CURVE[i - 1].t_mc)) /
                                             (CURVE[i].t_mc - CURVE[i - 1].t_mc));
    }
    return CURVE[n - 1].f0_m;
}

s32 fan_early_m(s32 t_mc)
{
    if (t_mc <= FAN_EARLY_MC)
        return FAN_F0_MIN_M;
    if (t_mc >= FAN_EARLY_FULL_MC || t_mc == INT32_MAX)
        return FAN_F0_MAX_M;
    return FAN_F0_MIN_M + (s32)(((s64)(FAN_F0_MAX_M - FAN_F0_MIN_M) * (t_mc - FAN_EARLY_MC)) / (FAN_EARLY_FULL_MC - FAN_EARLY_MC));
}

s32 fan_unit_m(s32 f0_m, u32 fan, s32 mn_m, s32 mx_m)
{
    s32 w = f0_m;

    if (mx_m < mn_m)
        mn_m = mx_m;
    if (fan == 1)
        w = (s32)(((s64)f0_m * FAN_F1_PERMILLE + 500) / 1000);
    if (w < mn_m)
        w = mn_m;
    if (w > mx_m)
        w = mx_m;
    return w;
}

s32 fan_slew_m(s32 cur_m, s32 want_m, u32 dt_ms)
{
    if (dt_ms > FAN_SLEW_DT_MAX_MS)
        dt_ms = FAN_SLEW_DT_MAX_MS;
    if (want_m > cur_m) {
        s32 step = (s32)(FAN_SLEW_UP_M * dt_ms);

        return want_m - cur_m > step ? cur_m + step : want_m;
    }
    s32 step = (s32)(FAN_SLEW_DOWN_M * dt_ms);

    return cur_m - want_m > step ? cur_m - step : want_m;
}

s32 fan_eslew_m(s32 cur_m, s32 want_m, u32 dt_ms)
{
    if (dt_ms > FAN_SLEW_DT_MAX_MS)
        dt_ms = FAN_SLEW_DT_MAX_MS;
    if (want_m > cur_m) {
        s32 step = (s32)(FAN_EARLY_UP_M * dt_ms);

        return want_m - cur_m > step ? cur_m + step : want_m;
    }
    s32 step = (s32)(FAN_EARLY_DOWN_M * dt_ms);

    return cur_m - want_m > step ? cur_m - step : want_m;
}

bool fan_rate_ok(bool have_last, u64 last_ms, s32 last_m, u64 now_ms, s32 want_m)
{
    if (!have_last)
        return true;
    if (now_ms >= last_ms && now_ms - last_ms < FAN_PERIOD_MS)
        return false;
    return want_m != last_m;
}

static u64 since(u64 now_ms, u64 start_ms)
{
    return now_ms >= start_ms ? now_ms - start_ms : 0; /* a clock that went back restarts the timer */
}

bool fan_hyb_step(struct fan_hyb *h, u64 now_ms, s32 t_mc, bool safety)
{
    if (safety) {
        if (!h->manual)
            h->why = FAN_SW_SAFETY;
        h->manual = true;
        h->hot = h->cool = false;
        return true;
    }
    if (t_mc == INT32_MAX) { /* blind: hold the state; a running timer restarts (owner review 2026-11-15:
                              * engage and hand-back need valid samples, invalid ones must not count) */
        h->hot = h->cool = false;
        return h->manual;
    }
    if (!h->manual) {
        h->cool = false;
        if (t_mc >= FAN_TAKE_NOW_MC) {
            h->manual = true;
            h->why = FAN_SW_TAKE_NOW;
            h->hot = false;
        } else if (t_mc > FAN_TAKE_MC) {
            if (!h->hot || now_ms < h->hot_ms) {
                h->hot = true;
                h->hot_ms = now_ms;
            }
            if (since(now_ms, h->hot_ms) >= FAN_TAKE_MS) {
                h->manual = true;
                h->why = FAN_SW_TAKE;
                h->hot = false;
            }
        } else {
            h->hot = false;
        }
        return h->manual;
    }
    h->hot = false;
    if (t_mc < FAN_GIVE_MC) {
        if (!h->cool || now_ms < h->cool_ms) {
            h->cool = true;
            h->cool_ms = now_ms;
        }
        if (since(now_ms, h->cool_ms) >= FAN_GIVE_MS) {
            h->manual = false;
            h->why = FAN_SW_GIVE;
            h->cool = false;
        }
    } else {
        h->cool = false;
    }
    return h->manual;
}

bool fan_early_step(struct fan_early *e, u64 now_ms, s32 t_mc)
{
    if (!e->on) {
        e->cool = false;
        if (t_mc == INT32_MAX || t_mc < FAN_EARLY_MC)
            return false; /* no temperature or not hot enough: the SMC keeps the fans */
        e->on = true;
        e->why = FAN_SW_EARLY_HOT;
        return true;
    }
    if (t_mc == INT32_MAX) { /* blind: hold the state, restart the give-back timer: 60 s of valid <80 C samples */
        e->cool = false;
        return e->on;
    }
    if (t_mc < FAN_EARLY_GIVE_MC) {
        if (!e->cool || now_ms < e->cool_ms) {
            e->cool = true;
            e->cool_ms = now_ms;
        }
        if (since(now_ms, e->cool_ms) >= FAN_EARLY_GIVE_MS) {
            e->on = false;
            e->cool = false;
            e->why = FAN_SW_EARLY_GIVE;
        }
    } else {
        e->cool = false;
    }
    return e->on;
}

/* The t_eff (milli-C) that produces m on the early curve: the curve-inverse, so the anchor can follow the
 * target down during an admitted descent and the 5 C admission stays open for a genuine sustained cooldown. */
static s32 fan_early_inv_m(s32 m)
{
    if (m <= FAN_F0_MIN_M)
        return FAN_EARLY_MC;
    if (m >= FAN_F0_MAX_M)
        return FAN_EARLY_FULL_MC;
    return FAN_EARLY_MC + (s32)(((s64)(m - FAN_F0_MIN_M) * (FAN_EARLY_FULL_MC - FAN_EARLY_MC)) / (FAN_F0_MAX_M - FAN_F0_MIN_M));
}

s32 fan_ehys_m(struct fan_early *e, s32 cur_m, u64 now_ms, s32 t_mc, u32 dt_ms)
{
    if (dt_ms > FAN_SLEW_DT_MAX_MS)
        dt_ms = FAN_SLEW_DT_MAX_MS;
    if (t_mc == INT32_MAX) /* blind: freeze the target; no timer advances, no synthesized movement */
        return cur_m;
    if (!e->anchor_have) { /* the first valid sample anchors the target it produced */
        e->anchor_mc = t_mc;
        e->hold_ms = now_ms;
        e->anchor_have = true;
    }
    s32 want = fan_early_m(t_mc);

    if (want >= cur_m) {
        if (want > cur_m) { /* up: fast as ever, and this temperature produced the new target */
            e->anchor_mc = t_mc;
            e->hold_ms = now_ms;
        }
        return fan_eslew_m(cur_m, want, dt_ms); /* FAN_EARLY_UP_M: a recovery re-raises at once */
    }
    /* down: admitted only after the 30 s hold and a real 5 C cooldown below the anchor */
    if (since(now_ms, e->hold_ms) < FAN_EARLY_HOLD_MS || t_mc > e->anchor_mc - FAN_EARLY_DROP_MC)
        return cur_m;
    s32 step = (s32)(FAN_EARLY_DROP_M * dt_ms);
    s32 next = cur_m - want > step ? cur_m - step : want; /* at most 50 RPM/s toward the curve */

    e->anchor_mc = fan_early_inv_m(next); /* the anchor walks down with the target: a sustained cooldown
                                           * keeps stepping every second, never one step per 30 s hold */
    return next;
}

u32 fanctl_notes(struct fanctl *f, u32 *sw_said, u32 *tg_said, fan_note_say say, void *ctx)
{
    char line[160];
    u32 left = 8, n = 0;
    u32 m = __atomic_load_n(&f->ev_mask, __ATOMIC_ACQUIRE) & ~f->ev_said;

    for (u32 i = 0; i < FAN_N && left; i++) {
        if (m & (1u << i)) {
            f->ev_said |= 1u << i;
            snprintf(line, sizeof line, "fanctl: f%u md=1 tg=%d ok\n", i, f->ev_tg[i] / 1000);
            say(ctx, line);
            left--;
            n++;
        }
    }
    u32 sw = __atomic_load_n(&f->sw_n, __ATOMIC_ACQUIRE);
    if (sw - *sw_said > 8u)
        *sw_said = sw - 8u; /* older ones are overwritten */
    while (*sw_said != sw && left) {
        static const char *const why[] = {"?", "t_eff > 90 C for 30 s", "t_eff >= 100 C", "safety (t_eff >= 105 C or guard EMERG)", "mode command", "t_eff < 80 C for 60 s",
                                          "t_eff >= 88 C (the early override)", "t_eff < 80 C for 60 s (the early override)"};
        u32 i = (*sw_said)++ % 8u, w = f->sw[i].why;
        int t = f->sw[i].t_mc == INT32_MAX ? -1 : f->sw[i].t_mc / 1000;

        if (w == 6 || w == 7)
            snprintf(line, sizeof line, "fanctl: EARLY OVERRIDE %s (md=%u, F0 follows t_eff min->Mx by 100 C, 800 RPM/s up / <=50 RPM/s down after 5 C + 30 s, F1 = 1.08 x F0): %s (t=%d C)\n",
                     f->sw[i].manual ? "engaged" : "released", f->sw[i].manual, why[w], t);
        else
            snprintf(line, sizeof line, "fanctl: fans %s -> %s: %s (t=%d C)\n", f->sw[i].manual ? "auto" : "manual", f->sw[i].manual ? "manual" : "auto",
                     w < 6 ? why[w] : why[0], t);
        say(ctx, line);
        left--;
        n++;
    }
    u32 tg = __atomic_load_n(&f->tg_n, __ATOMIC_ACQUIRE);
    if (tg - *tg_said > 16u)
        *tg_said = tg - 16u; /* older ones are overwritten */
    while (*tg_said != tg && left) {
        u32 i = (*tg_said)++ % 16u;
        snprintf(line, sizeof line, "fanctl: f%u tg=%d\n", f->tg[i].fan, f->tg[i].m / 1000);
        say(ctx, line);
        left--;
        n++;
    }
    return n;
}

void fanctl_init(struct fanctl *f, void (*put)(u64 win, const u8 *b, u32 n))
{
    *f = (struct fanctl){0};
    f->put = put;
    f->state = FAN_ST_IDLE;
    f->why = FAN_WHY_NO_ENGINE;
    f->mode = FAN_MODE_AUTO; /* the SMC owns the fans; only the early override can write */
    f->req_mode = FAN_MODE_AUTO;
    f->t_mc = INT32_MAX;
    f->inflight = -1;
    for (u32 i = 0; i < FAN_N; i++)
        f->u[i].ac_m = f->u[i].tg_m = f->u[i].want_m = f->u[i].wr_m = f->u[i].md_rd = FAN_UNKNOWN;
}

void fanctl_set_window(struct fanctl *f, u64 win)
{
    f->win = win;
}

void fanctl_set_mode(struct fanctl *f, u32 mode)
{
    if (mode > FAN_MODE_HYBRID)
        return;
    __atomic_store_n(&f->req_mode, mode, __ATOMIC_RELAXED);
    __atomic_add_fetch(&f->req_seq, 1u, __ATOMIC_RELEASE);
}

void fanctl_release(struct fanctl *f)
{
    if (!__atomic_exchange_n(&f->rel_req, 1u, __ATOMIC_RELAXED)) /* the park hooks repeat: ask once */
        fanctl_set_mode(f, FAN_MODE_AUTO);
}

bool fanctl_manual(const struct fanctl *f)
{
    bool m = f->want_man;

    for (u32 i = 0; i < FAN_N; i++)
        m |= f->u[i].manual;
    return m;
}

static u32 key_of(u32 fan, u8 op)
{
    static const char suffix[][2] = {{0, 0}, {'M', 'n'}, {'M', 'x'}, {'A', 'c'}, {'T', 'g'}, {'m', 'd'}, {'T', 'g'}, {'m', 'd'}};
    const char k[4] = {'F', (char)('0' + fan), suffix[op][0], suffix[op][1]};

    return smc_fourcc(k);
}

static bool unit_ok(const struct fan_unit *u)
{
    return u->mn_m > 0 && u->mx_m >= u->mn_m && u->mx_m <= FAN_RPM_LIMIT_M;
}

/* The next operation, or false when the open sequence has nothing more to send. May advance f->step past skipped steps. */
static bool pick(struct fanctl *f, u64 now_ms, u8 *op, u32 *fan)
{
    if (f->state == FAN_ST_INIT) {
        while (f->step < INIT_STEPS) {
            u32 s = f->step;

            if (s == 4) { /* the limits are in: which fans are usable */
                for (u32 i = 0; i < FAN_N; i++)
                    f->u[i].present = unit_ok(&f->u[i]);
            }
            if (s < 4) {
                *fan = s / 2;
                *op = (s & 1) ? OP_RD_MX : OP_RD_MN;
                return true;
            }
            *fan = s - 4;
            if (f->u[*fan].present) {
                *op = OP_RD_AC;
                return true;
            }
            f->step++;
        }
        return false;
    }
    while (f->step < CYCLE_STEPS) {
        u32 i = f->step / 5, sub = f->step % 5;
        struct fan_unit *u = &f->u[i];

        *fan = i;
        if (!u->present) {
            f->step++;
            continue;
        }
        bool want_man = f->want_man;

        if (sub == 0 && u->manual != want_man) {
            *op = OP_WR_MD;
            return true;
        }
        if (sub == 1) {
            *op = OP_RD_AC;
            return true;
        }
        if (sub == 2) {
            *op = OP_RD_TG;
            return true;
        }
        if (sub == 3) {
            *op = OP_RD_MD;
            return true;
        }
        if (sub == 4 && want_man && u->manual) {
            s32 w = u->want_m; /* set by decide() at the cycle's start */

            if (w != FAN_UNKNOWN && fan_rate_ok(u->wr_have, u->wr_ms, u->wr_m, f->cycle_ms, w)) {
                f->op_want_m = w;
                *op = OP_WR_TG;
                return true;
            }
        }
        f->step++;
    }
    return false;
}

static void fail_op(struct fanctl *f, int rc)
{
    if (f->errs == 0) {
        f->err_op = f->op;
        f->err_fan = f->op_fan;
        f->err_rc = rc;
    }
    f->errs++;
    if (++f->fails >= FAN_MAX_FAILS)
        f->state = FAN_ST_FAIL;
}

static u32 le32(const u8 *b)
{
    return (u32)b[0] | (u32)b[1] << 8 | (u32)b[2] << 16 | (u32)b[3] << 24;
}

/* The op in flight is finished: rc 1 with reply, or a failure. */
static void complete(struct fanctl *f, u64 now_ms, int rc, u64 reply)
{
    struct fan_unit *u = &f->u[f->op_fan];
    struct smc_reply d;
    u8 b[4] = {0};
    bool wr = f->op == OP_WR_MD || f->op == OP_WR_TG;
    u8 size = f->op == OP_RD_AC || f->op == OP_RD_MN || f->op == OP_RD_MX || f->op == OP_RD_TG ? 4 : f->op == OP_RD_MD ? 1 : 0;
    s32 m = 0;
    bool ok = rc == 1;

    smc_dec_reply(reply, &d);
    if (ok && !wr) {
        smc_small_data(d.value, size, b);
        if (f->op == OP_RD_MD) {
            ok = smc_reply_len(&d) == size;
            m = b[0];
        } else {
            ok = smc_reply_len(&d) == size && fan_flt_dec(le32(b), &m);
        }
    }
    f->inflight = -1;
    if (!ok) {
        if (f->op == OP_RD_AC)
            u->ac_m = FAN_UNKNOWN;
        if (f->op == OP_RD_TG)
            u->tg_m = FAN_UNKNOWN;
        if (f->op == OP_RD_MD)
            u->md_rd = FAN_UNKNOWN;
        fail_op(f, rc);
        return;
    }
    f->fails = 0;
    switch (f->op) {
    case OP_RD_MN:
        u->mn_m = m;
        f->reads++;
        break;
    case OP_RD_MX:
        u->mx_m = m;
        f->reads++;
        break;
    case OP_RD_AC:
        u->ac_m = m;
        f->reads++;
        break;
    case OP_RD_MD:
        u->md_rd = m;
        f->reads++;
        break;
    case OP_RD_TG:
        u->tg_m = m;
        f->reads++;
        if (u->wr_have && (m > u->wr_m ? m - u->wr_m : u->wr_m - m) > 1000)
            f->rb_bad++;
        break;
    case OP_WR_MD: /* the value written is the mode in force; a change of md restarts the target */
        u->manual = f->want_man;
        u->wr_have = false;
        f->writes++;
        break;
    case OP_WR_TG:
        u->wr_m = f->op_want_m;
        u->wr_have = true;
        u->wr_ms = f->cycle_ms; /* the cycle start: cycles are >= 1 s apart, so a fan is written at most once a second */
        f->writes++;
        { /* every accepted target change is a deferred console event, bounded by the >= 1 s write rate */
            u32 k = f->tg_n % 16u;
            f->tg[k].fan = f->op_fan;
            f->tg[k].m = f->op_want_m;
            __atomic_add_fetch(&f->tg_n, 1u, __ATOMIC_RELEASE);
        }
        if (!(f->ev_mask & (1u << f->op_fan))) {
            f->ev_tg[f->op_fan] = f->op_want_m;
            __atomic_or_fetch(&f->ev_mask, 1u << f->op_fan, __ATOMIC_RELEASE);
        }
        break;
    default:
        break;
    }
}

static bool submit(struct fanctl *f, struct smc_engine *e, u8 op, u32 fan, u64 now_ms)
{
    u64 cmd = 0;
    u8 id = 0;
    u32 key = key_of(fan, op);

    if (op == OP_WR_MD || op == OP_WR_TG) {
        u8 b[4];
        u32 n = op == OP_WR_MD ? 1u : 4u;

        if (op == OP_WR_MD) {
            b[0] = f->want_man ? 1 : 0;
        } else {
            u32 bits = fan_flt_enc(f->op_want_m);

            b[0] = (u8)bits;
            b[1] = (u8)(bits >> 8);
            b[2] = (u8)(bits >> 16);
            b[3] = (u8)(bits >> 24);
        }
        if (!f->put)
            return false;
        f->put(f->win, b, n);
        cmd = (u64)FAN_OP_WRITE | (u64)n << 16 | (u64)key << 32;
    } else if (smc_enc_read_key(key, op == OP_RD_MD ? 1 : 4, &cmd) != 0) {
        return false;
    }
    int rc = smc_eng_submit(e, cmd, &id);

    if (rc == SMC_ENG_EBUSY)
        return true; /* nothing sent, same op next poll */
    f->op = op;
    f->op_fan = (u8)fan;
    if (rc != 0) {
        fail_op(f, rc);
        f->step++;
        return true;
    }
    f->inflight = (s8)id;
    f->step++;
    (void)now_ms;
    return true;
}

/* The cycle's decision: manual or auto, and the slewed target of each fan. Runs when a cycle opens (once per FAN_PERIOD_MS or on a command). */
static void decide(struct fanctl *f, u64 now_ms, s32 t_mc, bool emerg)
{
    bool man = false, jump = false;
    bool was = f->want_man, early_was = f->early.on;
    u32 why = FAN_SW_CMD;

    if (t_mc != INT32_MAX)
        f->t_seen = true;
    /* The safety jump is Mx at once - on valid grounds only (owner review 2026-11-15): the guard EMERG
     * or a valid t_eff >= FAN_SAFE_MC. Stale/missing data is NOT a safety event: it must not take the
     * fans over, force Mx, or release an override by itself (INT32_MAX is a sentinel, never a heat). */
    bool safety = emerg || (t_mc != INT32_MAX && t_mc >= FAN_SAFE_MC);

    f->t_mc = t_mc;
    switch (f->mode) {
    case FAN_MODE_MAX:
        man = jump = true;
        break;
    case FAN_MODE_CURVE:
        man = f->t_seen || safety;
        jump = safety;
        why = safety ? FAN_SW_SAFETY : FAN_SW_CMD;
        break;
    case FAN_MODE_HYBRID:
        man = fan_hyb_step(&f->hyb, now_ms, t_mc, safety);
        jump = safety;
        why = f->hyb.why;
        break;
    default: /* AUTO: the SMC owns the fans, the early override takes them at once at FAN_EARLY_MC (never after the park hook) */
        if (__atomic_load_n(&f->rel_req, __ATOMIC_RELAXED)) {
            f->early = (struct fan_early){0};
        } else {
            man = fan_early_step(&f->early, now_ms, t_mc);
            if (safety && !man) { /* stale data with the override off: the safety jump takes the fans anyway */
                man = true;
                why = FAN_SW_SAFETY;
            } else {
                why = f->early.why;
            }
        }
        jump = safety; /* the early override still obeys the safety jump: Mx at once */
        break;
    }
    if (man != was) {
        u32 i = f->sw_n % 8u;

        f->sw[i].why = man ? why : f->mode == FAN_MODE_HYBRID ? f->hyb.why : f->mode == FAN_MODE_AUTO && early_was ? FAN_SW_EARLY_GIVE : FAN_SW_CMD;
        f->sw[i].t_mc = t_mc;
        f->sw[i].manual = man;
        __atomic_add_fetch(&f->sw_n, 1u, __ATOMIC_RELEASE);
        f->slew_have = false;
    }
    f->want_man = man;
    f->max_now = man && jump;
    if (!man) {
        f->slew_have = false;
        for (u32 i = 0; i < FAN_N; i++)
            f->u[i].want_m = FAN_UNKNOWN;
        return;
    }
    s32 want;
    if (jump)
        want = FAN_F0_MAX_M; /* the safety jump: Mx without slew */
    else if (f->mode == FAN_MODE_AUTO)
        /* the early override: the target follows t_eff through the downward hysteresis (fan_ehys_m); a blind
         * round freezes it where it is (bad data must not manufacture a ramp or a max, owner review 2026-11-15) */
        want = t_mc == INT32_MAX ? f->slew_m : fan_early_m(t_mc);
    else
        want = fan_curve_m(t_mc);

    if (jump) {
        f->slew_m = want;
        if (f->mode == FAN_MODE_AUTO) { /* the jump re-anchors the hysteresis at the forced target */
            f->early.anchor_mc = fan_early_inv_m(want);
            f->early.hold_ms = now_ms;
            f->early.anchor_have = true;
        }
    } else {
        u32 dt = FAN_PERIOD_MS;

        if (!f->slew_have) { /* taken over: start where the fan is, never below Mn */
            s32 ac = f->u[0].ac_m;

            f->slew_m = ac > FAN_F0_MIN_M ? (ac < FAN_F0_MAX_M ? ac : FAN_F0_MAX_M) : FAN_F0_MIN_M;
            f->early.anchor_have = false; /* AUTO: the anchor re-learns from the first valid sample */
        } else if (now_ms >= f->slew_ms) {
            dt = (u32)(now_ms - f->slew_ms > 0xffffffffu ? 0xffffffffu : now_ms - f->slew_ms);
        }
        f->slew_m = f->mode == FAN_MODE_AUTO ? fan_ehys_m(&f->early, f->slew_m, now_ms, t_mc, dt) : fan_slew_m(f->slew_m, want, dt);
    }
    f->slew_have = true;
    f->slew_ms = now_ms;
    for (u32 i = 0; i < FAN_N; i++) {
        struct fan_unit *u = &f->u[i];

        u->want_m = u->present ? fan_unit_m(f->slew_m, i, u->mn_m, u->mx_m) : FAN_UNKNOWN;
    }
}

void fanctl_poll(struct fanctl *f, struct smc_engine *e, u64 now_ms, s32 t_mc, bool emerg, bool idle)
{
    f->polls++;
    f->t_mc = t_mc;
    if (!e || e->dead || !f->win) {
        f->why = !e ? FAN_WHY_NO_ENGINE : e->dead ? FAN_WHY_DEAD : FAN_WHY_NO_WINDOW;
        if (f->state != FAN_ST_FAIL)
            f->state = FAN_ST_IDLE;
        f->inflight = -1;
        return;
    }
    smc_eng_allow_op(e, (u8)FAN_OP_WRITE);
    if (f->state == FAN_ST_IDLE) {
        f->state = FAN_ST_INIT;
        f->step = 0;
        f->cycle_open = false;
        f->cycle_ms = 0;
    }
    if (f->inflight >= 0) {
        u64 reply = 0;
        int rc = smc_eng_poll(e, (u8)f->inflight, &reply);

        if (rc != 0)
            complete(f, now_ms, rc, reply); /* one engine action this poll */
        return;
    }
    u32 seq = __atomic_load_n(&f->req_seq, __ATOMIC_ACQUIRE);
    bool changed = seq != f->seen_seq;

    if (changed) {
        f->seen_seq = seq;
        if (f->state == FAN_ST_FAIL) { /* a monitor command clears a FAIL and restarts from the limit reads */
            f->state = FAN_ST_INIT;
            f->step = 0;
            f->fails = 0;
            f->cycle_open = false;
        }
    }
    f->why = f->state == FAN_ST_FAIL ? FAN_WHY_FAILED : !idle ? FAN_WHY_BUSY : FAN_WHY_NONE;
    if (f->state == FAN_ST_FAIL || !idle)
        return;
    if (f->state == FAN_ST_RUN && !f->cycle_open) {
        if (!changed && now_ms >= f->cycle_ms && now_ms - f->cycle_ms < FAN_PERIOD_MS)
            return;
        u32 m = __atomic_load_n(&f->req_mode, __ATOMIC_RELAXED);

        if (m != f->mode) {
            f->mode = m;
            f->hyb = (struct fan_hyb){.manual = f->want_man}; /* hybrid continues from whatever the fans are in */
            f->early = (struct fan_early){0};
            if (m == FAN_MODE_AUTO || m == FAN_MODE_MAX)
                f->slew_have = false;
            for (u32 i = 0; i < FAN_N; i++)
                f->u[i].wr_have = false;
        }
        f->cycle_open = true;
        f->cycle_ms = now_ms;
        decide(f, now_ms, t_mc, emerg);
        f->step = 0;
    }
    u8 op = OP_NONE;
    u32 fan = 0;

    if (pick(f, now_ms, &op, &fan)) {
        if (!submit(f, e, op, fan, now_ms)) { /* not encodable or no window store: counted, never retried forever */
            fail_op(f, SMC_ENG_EINVAL);
            f->step++;
        }
        return;
    }
    if (f->state == FAN_ST_INIT) { /* the limit reads are done */
        bool any = false;

        for (u32 i = 0; i < FAN_N; i++)
            any |= f->u[i].present;
        f->state = any ? FAN_ST_RUN : FAN_ST_FAIL;
        f->cycle_open = false;
        f->cycle_ms = now_ms;
    } else {
        f->cycle_open = false;
    }
}
#else
typedef int fanctl_not_built; /* a default image has no fan controller */
#endif
