/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Thermal guard (cpuperf_guard.h, design D§5.3). Pure.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with
 * EL2-backed registers), later a native Windows driver. */

#include "cpuperf_guard.h"

#define GUARD_MAX_LOSS_MIDX ((s64)(GUARD_MAX_CLUSTERS * 32 * 1000)) /* far above any real table */

void guard_cfg_default(struct guard_cfg *c, u8 nclusters)
{
    c->ctrl_mc = 106000;
    c->emerg_mc = 110000;
    c->crit_mc = 115000;
    c->crit_ms = GUARD_CRIT_MS;
    c->hyst_mc = 5000;
    c->down_ms = GUARD_CTRL_DOWN_MS;
    c->up_ms = GUARD_CTRL_UP_MS;
    c->emg_down_ms = GUARD_EMERG_DOWN_MS;
    c->plaus_lo_mc = 5000;
    c->plaus_hi_mc = 130000;
    c->max_age_ms = 3000;
    c->arm_samples = 3;
    c->clear_samples = 3;
    c->hard_latch = 3;
    c->blind_ms = GUARD_BLIND_MS;
    c->lts_mc = GUARD_LTS_C * 1000;
    c->nclusters = nclusters;
    for (u32 i = 0; i < GUARD_MAX_CLUSTERS; i++) {
        c->cl[i].min_idx = 0;
        c->cl[i].floor_idx = 2;
        c->cl[i].ceil_idx = 4;
        c->cl[i].lts_idx = GUARD_CAP_NONE;
    }
}

bool guard_cfg_valid(const struct guard_cfg *c)
{
    if (!c)
        return false;
    if (c->hyst_mc <= 0)
        return false;
    /* s64: ctrl - hyst never wraps */
    if ((s64)c->ctrl_mc - (s64)c->hyst_mc <= (s64)c->plaus_lo_mc)
        return false;
    if (!(c->ctrl_mc < c->emerg_mc && c->emerg_mc < c->crit_mc && c->crit_mc <= c->plaus_hi_mc))
        return false;
    if (c->crit_ms < 1 || c->down_ms < 1 || c->up_ms < 1 || c->emg_down_ms < 1)
        return false;
    if (c->nclusters < 1 || c->nclusters > GUARD_MAX_CLUSTERS)
        return false;
    if (c->blind_ms < 1)
        return false;
    for (u32 i = 0; i < c->nclusters; i++) {
        if (c->cl[i].lts_idx != GUARD_CAP_NONE &&
            !((s64)c->lts_mc - GUARD_LTS_HYST_MC > (s64)c->plaus_lo_mc && c->lts_mc < c->emerg_mc))
            return false;
        if (c->cl[i].min_idx > c->cl[i].floor_idx || c->cl[i].floor_idx > c->cl[i].ceil_idx)
            return false;
        if (c->cl[i].ceil_idx >= GUARD_CAP_NONE)
            return false;
    }
    return c->arm_samples >= 1 && c->clear_samples >= 1 && c->hard_latch >= 1;
}

s64 guard_pi_loss_midx(s32 err_mc, s64 i_midx)
{
    s64 loss;

    if (err_mc <= 0) /* cooling: the proportional term cannot push the cap up, the integrator unwinds */
        loss = i_midx;
    else
        loss = (s64)err_mc * 1000 / GUARD_KP_MC + i_midx;
    if (loss < 0)
        loss = 0;
    if (loss > GUARD_MAX_LOSS_MIDX)
        loss = GUARD_MAX_LOSS_MIDX;
    return loss;
}

s64 guard_i_advance(s64 i_midx, s32 err_mc, u32 dt_ms, u32 span)
{
    s64 lim = (s64)span * 1000;
    s64 v;

    if (dt_ms > GUARD_I_DT_MAX_MS)
        dt_ms = GUARD_I_DT_MAX_MS;
    v = i_midx + (s64)err_mc * (s64)dt_ms / GUARD_KI_DIV;
    if (v > lim)
        v = lim;
    if (v < -lim)
        v = -lim;
    return v;
}

u8 guard_ctrl_want(const struct guard_cfg *c, u32 cl, u8 base, s64 loss_midx, bool emerg)
{
    u8 lo = c->cl[cl].min_idx, hi = c->cl[cl].ceil_idx, fl = c->cl[cl].floor_idx;
    s64 want = (s64)base * 1000 - loss_midx;

    if (base > hi)
        base = hi;
    if (base < lo)
        base = lo;
    if (fl > hi)
        fl = hi;
    if (fl < lo)
        fl = lo;
    if (want > (s64)base * 1000) /* loss < 0 (cooling past the reference): never above the base */
        want = (s64)base * 1000;
    if (want > (s64)hi * 1000)
        want = (s64)hi * 1000;
    if (want < (s64)lo * 1000)
        want = (s64)lo * 1000;
    if (!emerg && want < (s64)fl * 1000)
        want = (s64)fl * 1000;
    return (u8)(want / 1000);
}

static u8 lts_cap(const struct guard_cfg *c, u32 i)
{
    u8 l = c->cl[i].lts_idx;

    if (l == GUARD_CAP_NONE)
        return GUARD_CAP_NONE;
    return l < c->cl[i].floor_idx ? c->cl[i].floor_idx : l; /* the LTS cap never undercuts the controller floor */
}

static void set_caps(struct guard_state *s, const struct guard_cfg *c)
{
    for (u32 i = 0; i < GUARD_MAX_CLUSTERS; i++) {
        u8 cap = GUARD_CAP_NONE;
        if (s->mode != GUARD_DISARMED && i < c->nclusters) {
            u8 ceil = c->cl[i].ceil_idx;
            if (s->mode == GUARD_NORMAL)
                cap = ceil;
            else /* CTRL / EMERG: the walked controller cap, clamped to the cfg's range */
                cap = s->pcap[i] < ceil ? s->pcap[i] : ceil;
            if (s->bcap[i] != GUARD_CAP_NONE && s->bcap[i] < cap) /* blind fallback */
                cap = s->bcap[i];
            if (s->lts_on) {
                u8 l = lts_cap(c, i);
                if (l < cap)
                    cap = l;
            }
        }
        s->cap[i] = cap;
    }
}

/* The cap a cluster would hold without the blind fallback (the mode cap and the LTS cap). */
static u8 mode_cap(const struct guard_state *s, const struct guard_cfg *c, u32 i)
{
    u8 ceil = c->cl[i].ceil_idx;
    u8 cap = s->mode == GUARD_NORMAL ? ceil : (s->pcap[i] < ceil ? s->pcap[i] : ceil);

    if (s->lts_on) {
        u8 l = lts_cap(c, i);
        if (l < cap)
            cap = l;
    }
    return cap;
}

/* A blind evaluation of an armed guard: after blind_ms of continuous blindness the caps walk down one idx per down_ms to the floor. */
static void blind_step(struct guard_state *s, const struct guard_cfg *c, u64 now_ms)
{
    if (!s->blind_have || now_ms < s->blind_t0) { /* first blind evaluation (or a clock that went back) */
        s->blind_have = true;
        s->blind_t0 = now_ms;
    }
    if (now_ms - s->blind_t0 < c->blind_ms)
        return;
    u64 since = !s->bstep_have || now_ms < s->bstep_ms ? UINT64_MAX : now_ms - s->bstep_ms;
    bool moved = false;
    bool first = false;

    for (u32 i = 0; i < c->nclusters; i++) {
        u8 fl = c->cl[i].floor_idx;
        u8 cur;

        if (s->bcap[i] == GUARD_CAP_NONE) {
            s->bcap[i] = mode_cap(s, c, i); /* the walk starts where the cluster is capped now: no jump */
            first = true;
        }
        cur = s->bcap[i];
        if (cur > fl && since >= c->down_ms) {
            s->bcap[i] = cur - 1;
            moved = true;
        }
    }
    if (moved || first) {
        s->bstep_ms = now_ms;
        s->bstep_have = true;
    }
}

/* A good evaluation: the blind clock restarts and the blind cap lifts one idx per up_ms toward the mode cap, then clears. */
static void blind_lift(struct guard_state *s, const struct guard_cfg *c, u64 now_ms)
{
    u64 since = !s->bstep_have || now_ms < s->bstep_ms ? UINT64_MAX : now_ms - s->bstep_ms;
    bool moved = false;

    s->blind_have = false;
    for (u32 i = 0; i < GUARD_MAX_CLUSTERS; i++) {
        if (s->bcap[i] == GUARD_CAP_NONE)
            continue;
        if (i >= c->nclusters) {
            s->bcap[i] = GUARD_CAP_NONE;
            continue;
        }
        u8 want = mode_cap(s, c, i);
        if (s->bcap[i] >= want) {
            s->bcap[i] = GUARD_CAP_NONE;
            continue;
        }
        if (since >= c->up_ms) {
            s->bcap[i]++;
            moved = true;
            if (s->bcap[i] >= want)
                s->bcap[i] = GUARD_CAP_NONE;
        }
    }
    if (moved) {
        s->bstep_ms = now_ms;
        s->bstep_have = true;
    }
}

bool guard_blind_active(const struct guard_state *s)
{
    for (u32 i = 0; i < GUARD_MAX_CLUSTERS; i++)
        if (s->bcap[i] != GUARD_CAP_NONE)
            return true;
    return false;
}

void guard_init(struct guard_state *s, const struct guard_cfg *c)
{
    /* byte-wise, so padding is zero too and two guards fed the same inputs compare equal */
    u8 *p = (u8 *)s;
    for (u32 i = 0; i < sizeof(*s); i++)
        p[i] = 0;
    s->mode = GUARD_DISARMED;
    s->t_eff_mc = INT32_MAX;
    for (u32 i = 0; i < GUARD_MAX_CLUSTERS; i++)
        s->cap[i] = s->applied[i] = s->pcap[i] = s->pbase[i] = s->pre_emerg[i] = s->bcap[i] = GUARD_CAP_NONE;
    s->cfg_bad = !guard_cfg_valid(c);
}

static void go(struct guard_state *s, enum guard_mode m)
{
    if (s->mode != m) {
        s->mode = m;
        s->clear_run = 0;
        if (s->transitions != UINT32_MAX)
            s->transitions++;
    }
}

static void enter_emerg(struct guard_state *s, const struct guard_cfg *c)
{
    if (s->mode == GUARD_EMERG)
        return;
    go(s, GUARD_EMERG);
    if (s->hard_entries != UINT32_MAX)
        s->hard_entries++;
    if (s->hard_entries >= c->hard_latch)
        s->latched = true;
}

void guard_step(struct guard_state *s, const struct guard_cfg *c, const struct guard_sample *in,
                u32 n, u64 now_ms, bool new_round)
{
    /* Rule 1: classify the round. n == 0, too many sensors or no array is a bad round. */
    bool bad = n == 0 || n > GUARD_MAX_SENSORS || !in;
    u32 mask = n > GUARD_MAX_SENSORS ? (1u << GUARD_MAX_SENSORS) - 1u : 0;
    s32 teff = INT32_MIN;
    bool cfg_ok = !s->cfg_bad && guard_cfg_valid(c);

    if (!bad && cfg_ok) {
        for (u32 i = 0; i < n; i++) {
            const struct guard_sample *x = &in[i];
            bool good = x->present && x->t_ms <= now_ms && now_ms - x->t_ms <= c->max_age_ms &&
                        x->mc >= c->plaus_lo_mc && x->mc <= c->plaus_hi_mc;
            if (!good)
                mask |= 1u << i;
            else if (x->mc > teff)
                teff = x->mc;
        }
        if (mask)
            bad = true;
    }
    s->bad_mask = mask;
    s->t_eff_mc = bad || !cfg_ok ? INT32_MAX : teff;

    if (!cfg_ok) {
        /* A guard initialised with a bad cfg never arms. A cfg that turns invalid after arming
         * cannot be trusted for thresholds or indices: fail hot, every cluster to index 0. */
        s->cfg_bad = true;
        s->good_run = 0;
        if (s->mode != GUARD_DISARMED) {
            /* No read through c here: it may be NULL or garbage. */
            if (s->mode != GUARD_EMERG) {
                go(s, GUARD_EMERG);
                if (s->hard_entries != UINT32_MAX)
                    s->hard_entries++;
            }
            s->latched = true;
            for (u32 i = 0; i < GUARD_MAX_CLUSTERS; i++) {
                s->cap[i] = 0;
                s->pcap[i] = GUARD_CAP_NONE;
            }
            return;
        }
        set_caps(s, c);
        return;
    }

    /* The integrator clock stamps every evaluation, good or blind: a good round after a blind gap
     * never integrates the elapsed blind time (its dt is the time since the last evaluation). */
    u64 dt = !s->i_have || now_ms < s->i_ms ? 0 : now_ms - s->i_ms; /* the integrator step */
    s->i_ms = now_ms;
    s->i_have = true;

    if (bad) {
        /* A blind evaluation holds everything (owner review 2026-11-15): no EMERG entry, no cap
         * movement, no exit run, the critical clock and the integrator do not advance. INT32_MAX
         * is a sentinel, never a temperature; a dead sensor path with a live host holds the last
         * good controlled state, and a subsequent valid hot sample controls normally. The
         * protections for a dead path are the host dead-man (no rounds at all) and the G-TS
         * fault/silent accounting, never a manufactured emergency. */
        if (new_round) { /* the runs count new rounds; a blind new round resets them, a cached blind re-eval touches nothing */
            s->good_run = 0;
            s->clear_run = 0;
        }
        s->crit_have = false;
        if (s->mode != GUARD_DISARMED) /* ... except the blind fallback (cpu-perf review 2026-11-18): sustained blindness walks the caps to the floor */
            blind_step(s, c, now_ms);
        set_caps(s, c);
        return;
    }

    s64 t = s->t_eff_mc;
    enum guard_mode prev = s->mode;
    s64 arm_below = (s64)c->ctrl_mc - c->hyst_mc;
    s32 err = (s32)(t - c->ctrl_mc);

    switch (s->mode) {
    case GUARD_DISARMED:
        /* Rule 2: arm after arm_samples consecutive good new rounds below ctrl - hyst. */
        if (t < arm_below) {
            if (new_round && s->good_run < UINT32_MAX)
                s->good_run++;
            if (s->good_run >= c->arm_samples) {
                s->good_run = 0;
                go(s, GUARD_NORMAL);
            }
        } else if (new_round) {
            s->good_run = 0;
        }
        break;
    case GUARD_NORMAL:
        /* Rule 3: one-round entry. */
        if (t >= c->emerg_mc)
            enter_emerg(s, c);
        else if (t >= c->ctrl_mc)
            go(s, GUARD_CTRL);
        break;
    case GUARD_CTRL:
        if (t >= c->emerg_mc) {
            enter_emerg(s, c);
        } else if (!s->latched && t < arm_below) {
            /* Rule 4: CTRL -> NORMAL after clear_samples rounds, never once latched, and only once the controller cap is back at
             * the ceiling of every cluster (no jump up). */
            bool restored = true;
            for (u32 i = 0; i < c->nclusters; i++)
                if (s->pcap[i] < c->cl[i].ceil_idx)
                    restored = false;
            if (new_round && s->clear_run < UINT32_MAX)
                s->clear_run++;
            if (s->clear_run >= c->clear_samples && restored)
                go(s, GUARD_NORMAL);
        } else if (new_round) {
            s->clear_run = 0;
        }
        break;
    case GUARD_EMERG:
        if (t < (s64)c->emerg_mc - c->hyst_mc) {
            /* Rule 4: EMERG -> CTRL only, never straight to NORMAL. */
            if (new_round && s->clear_run < UINT32_MAX)
                s->clear_run++;
            if (s->clear_run >= c->clear_samples)
                go(s, GUARD_CTRL);
        } else if (new_round) {
            s->clear_run = 0;
        }
        break;
    }

    /* Rule 5: the controller cap. CTRL walks a PI target rate-limited (down per down_ms, up per
     * up_ms, one step clock for all clusters, never below the floor); EMERG steps down per
     * emg_down_ms below the floor toward min_idx, never a jump; a valid t_eff >= crit_mc for
     * crit_ms may go to min_idx at once. Entry from NORMAL starts at the applied idx (or the
     * ceiling): no cap jump on a mode change. A bad round never reaches this block. */
    u64 since = !s->pstep_have || now_ms < s->pstep_ms ? UINT64_MAX : now_ms - s->pstep_ms;
    bool ctrl = s->mode == GUARD_CTRL || s->mode == GUARD_EMERG;
    u8 was[GUARD_MAX_CLUSTERS];
    bool moved = false;

    if (!ctrl || prev == GUARD_DISARMED) {
        s->pstep_have = false;
        since = UINT64_MAX;
    }
    for (u32 i = 0; i < GUARD_MAX_CLUSTERS; i++)
        was[i] = s->pcap[i];
    /* The critical clock (EMERG only): a valid t_eff at/above crit_mc continuously for crit_ms may
     * take the clusters to min_idx. It runs from the EMERG entry round: that round's temperature
     * is a valid reading too. */
    bool crit_fire = false;
    if (s->mode == GUARD_EMERG) {
        if (t >= c->crit_mc) {
            if (!s->crit_have || now_ms < s->crit_ms) {
                s->crit_have = true;
                s->crit_ms = now_ms;
            }
            crit_fire = now_ms - s->crit_ms >= c->crit_ms;
        } else {
            s->crit_have = false;
        }
    }
    for (u32 i = 0; i < GUARD_MAX_CLUSTERS; i++) {
        if (!ctrl || i >= c->nclusters) {
            s->pcap[i] = GUARD_CAP_NONE;
            s->pre_emerg[i] = GUARD_CAP_NONE;
            continue;
        }
        u8 hi = c->cl[i].ceil_idx;
        if (prev != GUARD_CTRL && prev != GUARD_EMERG) {
            /* Controller entry: the cap starts at the applied idx (a lowering of the bound to what
             * the hardware already holds: no jump), the no-loss reference is the ceiling. No step
             * on the entry round itself. */
            s->pcap[i] = s->applied[i] != GUARD_CAP_NONE && s->applied[i] < hi ? s->applied[i] : hi;
            s->pbase[i] = hi;
            s->i_midx[i] = 0;
            s->pre_emerg[i] = s->mode == GUARD_EMERG ? s->pcap[i] : GUARD_CAP_NONE;
            continue;
        }
        if (s->mode == GUARD_EMERG && prev == GUARD_CTRL)
            s->pre_emerg[i] = s->pcap[i]; /* CTRL -> EMERG: the cap that was running hot */
        if (s->mode == GUARD_CTRL) {
            /* The PI: proportional + integral toward pbase - loss, anti-windup (the integrator is
             * clamped at the value that puts the wanted cap exactly on the floor: it can never
             * push below it, and it back-calculates once P alone saturates). */
            u32 span = (u32)c->cl[i].ceil_idx - c->cl[i].min_idx + 2;
            u8 fl = c->cl[i].floor_idx;
            s64 p_midx = err > 0 ? (s64)err * 1000 / GUARD_KP_MC : 0;
            s64 i_max = (s64)(s->pbase[i] - (fl > hi ? hi : fl < c->cl[i].min_idx ? c->cl[i].min_idx : fl)) * 1000 - p_midx;
            s64 lim = (s64)span * 1000;
            s64 i_new;

            if (i_max > lim)
                i_max = lim;
            if (i_max < -lim)
                i_max = -lim;
            i_new = guard_i_advance(s->i_midx[i], err, (u32)dt, span);
            if (i_new > i_max)
                i_new = i_max; /* no windup past the floor */
            if (i_new < -lim)
                i_new = -lim;
            s->i_midx[i] = i_new;
            u8 want = guard_ctrl_want(c, i, s->pbase[i], guard_pi_loss_midx(err, s->i_midx[i]), false);
            u8 before = s->pcap[i];
            u8 pre = s->pre_emerg[i];
            if (pre != GUARD_CAP_NONE && (pre > hi ? hi : pre) <= before + 1u)
                s->pre_emerg[i] = pre = GUARD_CAP_NONE; /* recovered to one below the pre-EMERG cap: the PI alone from here */
            if (pre != GUARD_CAP_NONE && err <= -GUARD_RECOVER_MARGIN_MC) {
                /* the fast recovery after an EMERG: well below the target, one idx per GUARD_RECOVER_UP_MS toward pre - 1; the
                 * integrator is set so the PI wants exactly the new cap (no step back down on the next round at this temperature) */
                if (since >= GUARD_RECOVER_UP_MS) {
                    s->pcap[i] = before + 1;
                    s->i_midx[i] = (s64)(s->pbase[i] - s->pcap[i]) * 1000;
                }
                continue;
            }
            if (want < before) {
                if (since >= c->down_ms && before > c->cl[i].min_idx)
                    s->pcap[i] = before - 1;
            } else if (want > before) {
                if (since >= c->up_ms && before < hi)
                    s->pcap[i] = before + 1;
            }
        } else { /* GUARD_EMERG */
            if (crit_fire) {
                s->pcap[i] = c->cl[i].min_idx; /* the one allowed jump */
                continue;
            }
            /* above the floor one idx per emg_down_ms; at/below it only on a new round still at/above emerg_mc (a re-read of
             * the same hot reading does not cut again) */
            if (t >= c->emerg_mc && since >= c->emg_down_ms && s->pcap[i] > c->cl[i].min_idx &&
                (s->pcap[i] > c->cl[i].floor_idx || new_round))
                s->pcap[i]--;
        }
    }
    for (u32 i = 0; i < GUARD_MAX_CLUSTERS; i++)
        if (s->pcap[i] != was[i])
            moved = true;
    if (moved) {
        s->pstep_ms = now_ms;
        s->pstep_have = true;
    }
    /* LTS: a good t_eff engages the voltage cap at lts_mc and releases it GUARD_LTS_HYST_MC below (armed modes only) */
    if (s->mode == GUARD_DISARMED)
        s->lts_on = false;
    else if (!s->lts_on && t >= c->lts_mc)
        s->lts_on = true;
    else if (s->lts_on && t < (s64)c->lts_mc - GUARD_LTS_HYST_MC)
        s->lts_on = false;
    blind_lift(s, c, now_ms); /* a good evaluation: the blind clock restarts, the blind cap lifts stepwise */
    set_caps(s, c);
}

void guard_bias_samples(const struct guard_sample *in, u32 n, s32 bias_mc, struct guard_sample *out)
{
    if (!in || !out || n > GUARD_MAX_SENSORS)
        return;
    for (u32 i = 0; i < n; i++) {
        s64 v;

        out[i] = in[i];
        if (!in[i].present)
            continue;
        v = (s64)in[i].mc + (s64)bias_mc;
        if (v > (s64)INT32_MAX - 1)
            v = (s64)INT32_MAX - 1;
        if (v < (s64)INT32_MIN + 1)
            v = (s64)INT32_MIN + 1;
        out[i].mc = (s32)v;
    }
}

void guard_apply_caps(struct guard_state *s, const struct guard_cfg *c)
{
    if (!s || !guard_cfg_valid(c))
        return;
    set_caps(s, c);
}
