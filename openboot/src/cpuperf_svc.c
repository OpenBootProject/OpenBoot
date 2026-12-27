/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Service-core scheduler and status page publisher (cpuperf_svc.h; design D§5.2, D§5.5, D§5.6; ).
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers),
 * later a native Windows driver. */
#include "cpuperf_svc.h"
#include "dbg/dbg_config.h" /* CPUPERF_FANS comes from build/dbg_cfg.h: without this include the fan code below was silently not compiled */
#include "smc_proto.h"
#ifdef CPUPERF_FANS
#include "fanctl.h"
#endif
#ifdef SMC_TELEM
#include "smc_telem.h"
#endif
#ifdef CPUPERF_SMC_POKE
#include "smcpoke.h"
#endif
#include "smc_value.h"
#include "cpuperf_raise.h"
#include <stdio.h> /* snprintf for the deferred console notes (no printf here) */

/* ---- PSC recorder: pass-through in front of the policy's io, keeps the last word read per cluster ---- */

static u64 rec_rd64(void *ctx, u64 pa)
{
    struct cpuperf_svc *s = ctx;
    u64 v = s->psc_inner->rd64(s->psc_inner->ctx, pa);
    for (u32 i = 0; i < s->pol->ncl && i < CPUPERF_POL_MAX_CLUSTERS; i++)
        if (s->pol->cl[i].psc_pa == pa)
            __atomic_store_n(&s->psc_last[i], v, __ATOMIC_RELAXED); /* the judging vCPU's dead-man reads through here too */
    return v;
}

static int rec_wr64(void *ctx, u64 pa, u64 v)
{
    struct cpuperf_svc *s = ctx;
    return s->psc_inner->wr64(s->psc_inner->ctx, pa, v);
}

/* ---- init and hand-over ---- */

void cpuperf_svc_init(struct cpuperf_svc *s, struct smc_engine *eng, struct cpuperf_policy *pol,
                      const struct guard_state *gs, const struct guard_cfg *gc, const struct cpuperf_sensor *sens,
                      u32 nsens, const struct cpuperf_sensor *slow, u32 nslow, struct cpuperf_status *page)
{
    /* a second init on the same svc and policy: unwrap our own recorder so it is never wrapped twice */
    const struct psc_io *inner = pol ? pol->io : NULL;
    if (inner && inner->rd64 == rec_rd64 && inner->ctx)
        inner = ((const struct cpuperf_svc *)inner->ctx)->psc_inner;
    *s = (struct cpuperf_svc){0};
    s->eng = eng;
    s->pol = pol;
    if (gc)
        s->gc = *gc;
    if (gs)
        s->gs = *gs;
    else
        guard_init(&s->gs, &s->gc);
    if (sens && nsens <= GUARD_MAX_SENSORS) {
        s->sens = sens;
        s->nsens = nsens;
    }
    if (slow && nslow <= CPUPERF_SVC_MAX_SLOW) {
        s->slow = slow;
        s->nslow = nslow;
    }
    for (u32 i = 0; i < CPUPERF_SVC_MAX_SLOW; i++)
        s->slow_mc[i] = CPUPERF_ST_MC_UNKNOWN;
    s->round_i = CPUPERF_SVC_IDLE;
    s->inflight_id = -1;
    s->owner = CPUPERF_OWNER_BOOT;
    s->page = page;
    if (pol && inner) {
        s->psc_inner = inner;
        s->psc_rec.rd64 = inner->rd64 ? rec_rd64 : NULL;
        s->psc_rec.wr64 = inner->wr64 ? rec_wr64 : NULL;
        s->psc_rec.ctx = s;
        pol->io = &s->psc_rec;
    }
}

void cpuperf_svc_handover(struct cpuperf_svc *s, u64 now_ms)
{
    /* design.md 26.3: the dead-man's first window starts at the hand-over (rule R3: relaxed, before the release below) */
    __atomic_store_n(&s->round_ok_ms, now_ms, __ATOMIC_RELAXED);
    s->bias_stamp_mc = 0;
    s->bias_ms = s->trip_ms = 0;
    s->bias_mc = 0; /* a test bias never survives a hand-over (the boot core's plain store, before the release below) */
    __atomic_store_n(&s->owner, (u32)CPUPERF_OWNER_SVC, __ATOMIC_RELEASE);
}

bool cpuperf_svc_handover_if(struct cpuperf_svc *s, bool host_present, u64 now_ms)
{
    if (!host_present)
        return false;
    cpuperf_svc_handover(s, now_ms);
    return true;
}

/* ---- rounds ---- */

static bool slow_round(const struct cpuperf_svc *s)
{
    return s->key_rounds % CPUPERF_SLOW_EVERY == 0;
}

static u32 round_total(const struct cpuperf_svc *s)
{
    return s->nsens + (slow_round(s) ? s->nslow : 0);
}

static const struct cpuperf_sensor *key_at(const struct cpuperf_svc *s, u32 i)
{
    return i < s->nsens ? &s->sens[i] : &s->slow[i - s->nsens];
}

/* Result of key i of the open round: ok with the decoded value, or missing. */
static void record(struct cpuperf_svc *s, u32 i, bool ok, s32 mc, u64 now_ms)
{
    if (i < s->nsens) {
        s->samples[i].present = ok;
        s->samples[i].mc = ok ? mc : 0;
        s->samples[i].t_ms = now_ms;
    } else if (i - s->nsens < CPUPERF_SVC_MAX_SLOW) {
        s->slow_mc[i - s->nsens] = ok ? mc : CPUPERF_ST_MC_UNKNOWN;
    }
}

/* One guard evaluation on the CPUPERF_EVAL_MS cadence (owner review 2026-11-15): the bias stamp, the applied refresh,
 * guard_step on the last samples (the SMC sensor samples, or with gts the last consumed or silent G-TS round), the step
 * and transition records for the console, the trip stamps, the CPPC registers. Decoupled from sensor round arrival:
 * the samples' own timestamps keep the freshness rules, so between rounds the controller rates are real time. */
static void evaluate(struct cpuperf_svc *s, u64 now_ms)
{
    struct guard_sample biased[GUARD_MAX_SENSORS];
    const struct guard_sample *in = s->gts ? s->gts_in : s->samples;
    u32 n = s->gts ? GTS_NCLUSTER : s->nsens;
    enum guard_mode before = s->gs.mode;

    if (s->bias_mc != 0 && n <= GUARD_MAX_SENSORS) { /* TEST ONLY: `cpuperf bias`; zero (the default) feeds the samples unchanged */
        guard_bias_samples(in, n, s->bias_mc, biased);
        in = biased;
    }
    if (s->bias_mc != s->bias_stamp_mc) { /* the first evaluation that sees a new bias starts the reaction clock; a cleared bias clears it */
        s->bias_stamp_mc = s->bias_mc;
        s->bias_ms = s->bias_mc ? now_ms : 0;
    }
    for (u32 i = 0; i < GUARD_MAX_CLUSTERS; i++) /* where a controller cap starts: the idx the applier holds the cluster at */
        s->gs.applied[i] = s->pol && i < CPUPERF_POL_MAX_CLUSTERS && s->pol->st[i].at_idx != CPUPERF_IDX_UNKNOWN ? s->pol->st[i].at_idx : GUARD_CAP_NONE;
    u8 pcap_before[3], cap_before[3];
    bool blind_before = guard_blind_active(&s->gs);
    for (u32 i = 0; i < 3; i++) {
        pcap_before[i] = s->gs.pcap[i];
        cap_before[i] = s->gs.cap[i];
    }
    guard_step(&s->gs, &s->gc, in, n, now_ms, s->gs.new_round);
    s->gs.new_round = false;
    if (s->gs.mode == GUARD_CTRL || s->gs.mode == GUARD_EMERG) { /* a controller step: record it for the console (the host core never prints) */
        bool moved = false;
        for (u32 i = 0; i < 3; i++)
            moved |= s->gs.pcap[i] != pcap_before[i];
        if (moved) {
            u32 k = s->pstep_n % 8u;
            s->pstep[k].t_mc = s->gs.t_eff_mc;
            s->pstep[k].round = s->evals;
            s->pstep[k].mode = (u8)s->gs.mode;
            for (u32 i = 0; i < 3; i++) {
                s->pstep[k].from[i] = pcap_before[i];
                s->pstep[k].to[i] = s->gs.pcap[i];
            }
            __atomic_add_fetch(&s->pstep_n, 1u, __ATOMIC_RELEASE);
        }
    }
    if (blind_before || guard_blind_active(&s->gs)) { /* the blind fallback walked a cap (down while blind, up on good rounds): one record, mode 4 (BLIND) */
        bool moved = false;
        for (u32 i = 0; i < 3; i++)
            moved |= s->gs.cap[i] != cap_before[i];
        if (moved) {
            u32 k = s->pstep_n % 8u;
            s->pstep[k].t_mc = s->gs.t_eff_mc;
            s->pstep[k].round = s->evals;
            s->pstep[k].mode = 4;
            for (u32 i = 0; i < 3; i++) {
                s->pstep[k].from[i] = cap_before[i];
                s->pstep[k].to[i] = s->gs.cap[i];
            }
            __atomic_add_fetch(&s->pstep_n, 1u, __ATOMIC_RELEASE);
        }
    }
    if (s->gs.mode != before) { /* every mode change, entries and exits: the console ring */
        u32 k = s->trans_n % 8u;
        s->trans[k].from = (u32)before;
        s->trans[k].to = (u32)s->gs.mode;
        s->trans[k].t_mc = s->gs.t_eff_mc;
        s->trans[k].eval = s->evals;
        __atomic_add_fetch(&s->trans_n, 1u, __ATOMIC_RELEASE);
    }
    if (s->gs.mode > before && s->gs.mode >= GUARD_CTRL) { /* a trip: NORMAL -> CTRL, any armed mode -> EMERG */
        s->trip_mode = (u32)s->gs.mode;
        s->trip_round = s->evals;
        s->trip_t_mc = s->gs.t_eff_mc;
        s->trip_ms = now_ms;
    }
    if (s->pol && s->pol->cppc && s->pol->cppc->guard) /* the CPPC registers follow the guard once per evaluation */
        s->pol->cppc->guard(s->pol->cppc->ctx, s->gs.mode, s->gs.cap, s->gs.t_eff_mc, now_ms);
}

/* A sensor round completed: the dead-man's heartbeat and the round count, nothing else (the guard evaluates on the
 * CPUPERF_EVAL_MS cadence, see evaluate; one round is no longer one guard evaluation). */
static void complete(struct cpuperf_svc *s, u64 now_ms, bool live)
{
    /* design.md 26.3: a round completed; the dead-man's heartbeat (rule R3) - only a LIVE round (at least one sample present; cpu-perf review
     * 2026-11-18, safety item 1): a sweep that went silent, or a dead one answering all-missing rounds, is exactly what the dead-man exists
     * for and must not refresh it. The round still counts and makes the next evaluation a new-round one (the arming/exit runs count rounds),
     * and wakes the evaluation at once so the guard state always reflects the freshest round. */
    if (live)
        __atomic_store_n(&s->round_ok_ms, now_ms, __ATOMIC_RELAXED);
    s->rounds++;
    s->gs.new_round = true;
}

/* The SMC key round ends: without gts its samples step the guard (complete); with gts (plan BU4-3) they only reach the page. */
static void end_key_round(struct cpuperf_svc *s, u64 now_ms)
{
    if (!s->gts) {
        bool live = false;
        for (u32 i = 0; i < s->nsens; i++)
            live |= s->samples[i].present;
        complete(s, now_ms, live);
    }
    s->key_rounds++;
    s->round_i = CPUPERF_SVC_IDLE;
}

/* Key round_i is finished (read, failed or skipped): the next key, or the end of the key round after the last one. */
static void advance(struct cpuperf_svc *s, u64 now_ms)
{
    s->round_i++;
    if (s->round_i >= round_total(s))
        end_key_round(s, now_ms);
}

/* D§16 V2: macOS stores a zero-length reply as 0; a length that differs from the sensor size is a missing sample
 * (hot), never a value. */
bool cpuperf_sensor_decode(const struct cpuperf_sensor *k, u64 reply, s32 *mc)
{
    struct smc_reply d;
    u8 b[4];
    if (!k || !mc || k->size == 0 || k->size > 4)
        return false;
    smc_dec_reply(reply, &d);
    if (d.result != 0 || smc_reply_len(&d) != k->size)
        return false;
    smc_small_data(d.value, k->size, b);
    return smc_val_decode_milli(k->type, b, k->size, k->swap, mc) == SMC_VAL_OK;
}

static bool round_due(const struct cpuperf_svc *s, u64 now_ms)
{
    if (s->key_rounds == 0)
        return true;
    /* a clock that went back starts a round at once rather than freezing the guard */
    return now_ms < s->last_round_ms || now_ms - s->last_round_ms >= CPUPERF_SAMPLE_MS;
}

/* At most one submit or one poll of the engine; the guard step when the round completes. */
static void round_action(struct cpuperf_svc *s, u64 now_ms)
{
    if (s->round_i == CPUPERF_SVC_IDLE) {
        if (!round_due(s, now_ms))
            return;
        s->round_i = 0;
        s->round_start_ms = now_ms;
        s->last_round_ms = now_ms;
    }

    if (!s->eng || s->eng->dead) { /* every sample missing, fans unknown: the guard sees a bad round */
        for (u32 i = 0; i < s->nsens; i++)
            record(s, i, false, 0, now_ms);
        for (u32 i = 0; i < CPUPERF_SVC_MAX_SLOW; i++)
            s->slow_mc[i] = CPUPERF_ST_MC_UNKNOWN;
        s->inflight_id = -1;
        end_key_round(s, now_ms);
        return;
    }

    if (s->inflight_id >= 0) {
        u64 reply = 0;
        int rc = smc_eng_poll(s->eng, (u8)s->inflight_id, &reply);
        if (rc == 0) {
            /* pending: smc_eng_pump times it out after the engine's timeout_us, but the round deadline holds
             * even if that clock stalls or the timeout is longer than the round */
            if (now_ms >= s->round_start_ms && now_ms - s->round_start_ms >= CPUPERF_SAMPLE_MS) {
                for (u32 i = s->round_i; i < round_total(s); i++)
                    record(s, i, false, 0, now_ms);
                /* remembered: a reply that lands before the engine's timeout leaves the ID DONE, and only a poll
                 * frees it (reaped below, one per poll, before the next submit) */
                s->orphan_mask |= (u16)(1u << (u8)s->inflight_id);
                s->inflight_id = -1;
                end_key_round(s, now_ms);
            }
            return;
        }
        s32 mc = 0;
        bool ok = rc == 1 && cpuperf_sensor_decode(key_at(s, s->round_i), reply, &mc);
        record(s, s->round_i, ok, mc, now_ms);
        s->inflight_id = -1;
        advance(s, now_ms);
        return;
    }

    u32 total = round_total(s);
    if (s->round_i >= total) { /* no key this round */
        end_key_round(s, now_ms);
        return;
    }
    if (now_ms >= s->round_start_ms && now_ms - s->round_start_ms >= CPUPERF_SAMPLE_MS) {
        for (u32 i = s->round_i; i < total; i++) /* stalled round: every key not read yet is missing */
            record(s, i, false, 0, now_ms);
        end_key_round(s, now_ms);
        return;
    }

    for (u8 o = 0; s->orphan_mask && o < SMC_ENG_IDS; o++) {
        if (!(s->orphan_mask & (1u << o)))
            continue;
        if (s->eng->state[o] == SMC_REQ_SENT) /* still pending: the engine's timeout ends it, it blocks nothing */
            continue;
        s->orphan_mask &= (u16)~(1u << o);
        if (s->eng->state[o] == SMC_REQ_DONE) { /* this poll's one engine action: frees the ID, the value is dropped */
            u64 dropped = 0;
            (void)smc_eng_poll(s->eng, o, &dropped);
            return;
        }
        /* LOST or FREE: the engine frees a LOST ID on its late reply, nothing is left to do here */
    }

    const struct cpuperf_sensor *k = key_at(s, s->round_i);
    u64 cmd = 0;
    if (k->size == 0 || k->size > 4 || smc_enc_read_key(k->key, k->size, &cmd) != 0) {
        record(s, s->round_i, false, 0, now_ms); /* would need the shmem, or not encodable: never sent */
        advance(s, now_ms);
        return;
    }
    u8 id = 0;
    int rc = smc_eng_submit(s->eng, cmd, &id);
    if (rc == 0) {
        s->orphan_mask &= (u16)~(1u << id); /* the engine re-handed it: it is this key's now */
        s->inflight_id = (s8)id;
        return;
    }
    if (rc == SMC_ENG_EBUSY)
        return; /* mailbox full or no free ID: retried next poll, bounded by the round deadline */
    record(s, s->round_i, false, 0, now_ms);
    advance(s, now_ms);
}

/* plan BU4-3: at most one consume per poll. A new round completes one sensor round (the heartbeat and the count,
 * see complete); the guard itself evaluates on the CPUPERF_EVAL_MS cadence with the last consumed round. No new round
 * for more than CPUPERF_GTS_SILENT_MS (or a clock that went back) is one all-missing round: the guard ages the last
 * samples out and holds (a blind evaluation controls nothing, cpuperf_guard.h). */
static void gts_action(struct cpuperf_svc *s, u64 now_ms)
{
    struct guard_sample in[GTS_NCLUSTER];
    struct tsens_gts_info inf;

    if (!s->gts_started) {
        s->gts_started = true;
        s->gts_ok_ms = now_ms;
    }
    if (tsens_gts_consume_info(s->gts, &s->gts_round, in, &inf)) {
        for (u32 c = 0; c < GTS_NCLUSTER; c++) {
            /* the reading core stamps a round with its own read of the same counter, possibly after this host read its clock:
             * such a sample is at most one step old, not from the future (task B8-GUARD ruling) */
            if (in[c].t_ms > now_ms)
                in[c].t_ms = now_ms;
            s->gts_in[c] = in[c];
        }
        s->gts_info = inf;
        s->gts_ok_ms = now_ms;
        bool live = false;
        for (u32 c = 0; c < GTS_NCLUSTER; c++)
            live |= in[c].present;
        complete(s, now_ms, live);
        return;
    }
    if (now_ms < s->gts_ok_ms || now_ms - s->gts_ok_ms > CPUPERF_GTS_SILENT_MS) {
        for (u32 c = 0; c < GTS_NCLUSTER; c++) {
            s->gts_in[c].present = false;
            s->gts_in[c].mc = 0;
            s->gts_in[c].t_ms = now_ms;
        }
        s->gts_ok_ms = now_ms;
        if (s->gts_silent != 0xffffffffu)
            s->gts_silent++;
        complete(s, now_ms, false); /* silent: the guard ages the samples out; the dead-man is not refreshed */
    }
}

void cpuperf_svc_poll(struct cpuperf_svc *s, u64 now_ms)
{
    if (__atomic_load_n(&s->owner, __ATOMIC_ACQUIRE) != CPUPERF_OWNER_SVC)
        return;
    if (s->pre_poll)
        s->pre_poll(s);
    if (s->gts)
        gts_action(s, now_ms);
    if (s->eng)
        smc_eng_pump(s->eng);
    round_action(s, now_ms);
    /* the guard evaluation, decoupled from sensor arrival: at most one per poll, gated at
     * CPUPERF_EVAL_MS so the controller/emergency rates are real time, and always right after a
     * round completed so the state reflects the freshest round (owner review 2026-11-15) */
    if (s->gs.new_round || s->evals == 0 || now_ms < s->eval_ms || now_ms - s->eval_ms >= CPUPERF_EVAL_MS) {
        s->eval_ms = now_ms;
        s->evals++;
        evaluate(s, now_ms);
    }
#ifdef CPUPERF_FANS
    /* the fan controller shares the engine with the key round but never while a key of the round is in flight (one engine action per poll) */
    if (s->fans)
        fanctl_poll(s->fans, s->eng, now_ms,
#ifdef CPUPERF_FANS_GPU
                    smct_fan_temp(s->telem, now_ms, s->gs.t_eff_mc),
#else
                    s->gs.t_eff_mc,
#endif
                    s->gs.mode == GUARD_EMERG || guard_blind_active(&s->gs), /* blind fallback: fans to maximum (review 2026-11-18) */
                    s->round_i == CPUPERF_SVC_IDLE && s->inflight_id < 0
#ifdef CPUPERF_SMC_POKE
                        && !(s->poke && s->poke->inflight >= 0)
#endif
        );
#endif
#ifdef CPUPERF_SMC_POKE
    /* the read-only SMC diagnostic shares the engine too, and never while a key of the round or a fan operation is in flight */
    if (s->poke) {
        bool busy = false;
#ifdef CPUPERF_FANS
        busy = s->fans && s->fans->inflight >= 0;
#endif
        smcpoke_poll(s->poke, s->eng, s->round_i == CPUPERF_SVC_IDLE && s->inflight_id < 0 && !busy);
    }
#endif
#ifdef SMC_TELEM
    /* the telemetry sampler is the lowest priority engine user: it asks the engine only when the key round, the fan controller and the SMC diagnostic have nothing in flight */
    if (s->telem) {
        bool busy = s->round_i != CPUPERF_SVC_IDLE || s->inflight_id >= 0;
#ifdef CPUPERF_FANS
        busy = busy || (s->fans && s->fans->inflight >= 0);
#endif
#ifdef CPUPERF_SMC_POKE
        busy = busy || (s->poke && s->poke->inflight >= 0);
#endif
        smct_poll(s->telem, s->eng, now_ms, !busy);
    }
#endif
    if (s->pol) {
        s->pol->now_ms = now_ms; /* the CPPC applier's clock (cpuperf_policy.h) */
        cpuperf_runtime_step(s->pol, &s->gs);
    }
    if (s->page)
        cpuperf_status_publish(s->page, s, now_ms);
}

/* ---- the deferred console notes (owner review 2026-11-15) ---- */

static const char *guard_mode_text(u32 m)
{
    static const char *const n[] = {"DISARMED", "NORMAL", "CTRL", "EMERG", "BLIND"}; /* 4: the blind fallback's cap steps */
    return m < 5 ? n[m] : "?";
}

u32 cpuperf_guard_notes(const struct cpuperf_svc *s, u32 *trans_said, u32 *step_said, guard_note_say say, void *ctx)
{
    char line[200];
    u32 left = 8, n = 0;
    u32 tn = __atomic_load_n(&s->trans_n, __ATOMIC_ACQUIRE);

    if (tn - *trans_said > 8u)
        *trans_said = tn - 8u; /* older ones are overwritten */
    while (*trans_said != tn && left) {
        u32 k = (*trans_said)++ % 8u;
        int t = s->trans[k].t_mc == INT32_MAX ? -1 : s->trans[k].t_mc / 1000;

        snprintf(line, sizeof line, "cpuperf: guard mode %s -> %s t_eff=%d C eval=%u\n", guard_mode_text(s->trans[k].from),
                 guard_mode_text(s->trans[k].to), t, s->trans[k].eval);
        say(ctx, line);
        left--;
        n++;
    }
    u32 pn = __atomic_load_n(&s->pstep_n, __ATOMIC_ACQUIRE);
    if (pn - *step_said > 8u)
        *step_said = pn - 8u; /* older ones are overwritten */
    while (*step_said != pn && left) {
        u32 k = (*step_said)++ % 8u;
        int t = s->pstep[k].t_mc == INT32_MAX ? -1 : s->pstep[k].t_mc / 1000;
        const u8 *f = s->pstep[k].from, *to = s->pstep[k].to;

        snprintf(line, sizeof line, "cpuperf: %s step t_eff=%d C eval=%u caps %d/%d/%d -> %u/%u/%u (floor %u/%u/%u)\n",
                 guard_mode_text(s->pstep[k].mode), t, s->pstep[k].round,
                 f[0] == GUARD_CAP_NONE ? -1 : f[0], f[1] == GUARD_CAP_NONE ? -1 : f[1], f[2] == GUARD_CAP_NONE ? -1 : f[2], to[0], to[1], to[2],
                 s->gc.cl[0].floor_idx, s->gc.cl[1].floor_idx, s->gc.cl[2].floor_idx);
        say(ctx, line);
        left--;
        n++;
    }
    return n;
}

/* ---- status page ---- */

/* The applier state of cluster i for the page: NULL without the CPPC applier or past the cluster count. */
static const struct cpuperf_ca_state *c_ca(const struct cpuperf_policy *p, u32 i)
{
    return p && p->cppc && i < p->ncl && i < CPUPERF_POL_MAX_CLUSTERS ? &p->ca[i] : NULL;
}

static u32 sat_add(u32 a, u32 b)
{
    return a + b < a ? 0xffffffffu : a + b;
}

#ifdef CPUPERF_FANS
/* The fan controller's fields (version 8); the page's fan_rpm_m slots become F0Ac and F1Ac. */
static void fan_publish(struct cpuperf_status *page, const struct cpuperf_svc *s)
{
    const struct fanctl *f = s->fans;

    page->fan_state = f ? f->state : FAN_ST_OFF;
    if (!f)
        return;
    page->fan_mode = f->mode;
    page->fan_t_mc = f->t_mc;
    page->fan_max_now = f->max_now;
    page->fan_manual_mask = page->fan_present_mask = 0;
    for (u32 i = 0; i < FAN_N; i++) {
        const struct fan_unit *u = &f->u[i];

        page->fan_manual_mask |= u->manual ? 1u << i : 0;
        page->fan_present_mask |= u->present ? 1u << i : 0;
        page->fan_ac_m[i] = u->ac_m;
        page->fan_tg_m[i] = u->tg_m;
        page->fan_want_m[i] = u->want_m;
        page->fan_mn_m[i] = u->present ? u->mn_m : FAN_UNKNOWN;
        page->fan_mx_m[i] = u->present ? u->mx_m : FAN_UNKNOWN;
        page->fan_rpm_m[i] = u->ac_m;
    }
    page->fan_writes = f->writes;
    page->fan_reads = f->reads;
    page->fan_errs = f->errs;
    page->fan_rb_bad = f->rb_bad;
    page->fan_why = f->why;
    page->fan_emg = f->early.on ? 1u : 0u; /* v13: the early override engaged flag (the field kept its name) */
    for (u32 i = 0; i < FAN_N; i++)
        page->fan_md[i] = f->u[i].md_rd;
    page->fan_polls = f->polls;
}
#endif

void cpuperf_status_publish(struct cpuperf_status *page, const struct cpuperf_svc *s, u64 now_ms)
{
    if (!page || !s)
        return;
    u32 odd = page->seq | 1u;
    __atomic_store_n(&page->seq, odd, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_RELEASE); /* the odd seq is visible before any field store */

    page->version = CPUPERF_STATUS_VERSION;
    page->owner = __atomic_load_n(&s->owner, __ATOMIC_ACQUIRE);
    if (s->eng) {
        page->smc = s->eng->ctr;
        if (s->eng->dead)
            page->smc_state = CPUPERF_SMC_DEAD;
    }
    page->smc_other_ep = s->other_ep ? *s->other_ep : 0;

    page->guard_mode = (u32)s->gs.mode;
    page->guard_bad_mask = s->gs.bad_mask;
    page->guard_hard_entries = s->gs.hard_entries;
    page->guard_latched = s->gs.latched;
    page->t_eff_mc = s->gs.t_eff_mc;
    page->bias_mc = s->bias_mc;
    page->trip_mode = s->trip_mode;
    page->trip_round = s->trip_round;
    page->trip_t_mc = s->trip_t_mc;
    page->bias_ms = s->bias_ms;
    page->trip_ms = s->trip_ms;
    /* v13: the smooth controller state (cpuperf_guard.h) */
    page->guard_target_mc = s->gc.ctrl_mc;
    page->guard_err_mc = s->gs.t_eff_mc == INT32_MAX ? CPUPERF_ST_MC_UNKNOWN : s->gs.t_eff_mc - s->gc.ctrl_mc;
    for (u32 i = 0; i < 4; i++) {
        page->guard_pcap[i] = s->gs.pcap[i];
        page->guard_pbase[i] = s->gs.pbase[i];
        page->guard_i_midx[i] = (s32)s->gs.i_midx[i];
    }
    if (s->gs.crit_have && now_ms >= s->gs.crit_ms && now_ms - s->gs.crit_ms >= s->gc.crit_ms)
        page->guard_crit_ms = 0xffffffffu; /* the documented saturation: the critical fired (the caps went to min) */
    else if (s->gs.crit_have && now_ms >= s->gs.crit_ms)
        page->guard_crit_ms = now_ms - s->gs.crit_ms > 0xfffffffeu ? 0xfffffffeu : (u32)(now_ms - s->gs.crit_ms);
    else
        page->guard_crit_ms = 0;
    page->pad_v13 = 0;
    /* without gts: slot i = SMC sensor key i. With gts (plan BU4-3): slots 0..2 = the consumed G-TS clusters (MACC0, MACC1, PACC),
     * slots 3..7 = SMC sensor keys 0..4 (page only, never the guard) */
    for (u32 i = 0; i < GUARD_MAX_SENSORS; i++) {
        u32 k = s->gts ? i - GTS_NCLUSTER : i; /* the key of slot i; wraps (no key) for the G-TS slots */
        const struct guard_sample *g = s->gts && i < GTS_NCLUSTER ? &s->gts_in[i] : k < s->nsens ? &s->samples[k] : NULL;
        bool v = g && g->present;
        u64 age = v && now_ms >= g->t_ms ? now_ms - g->t_ms : 0;
        page->sensor_mc[i] = v ? g->mc : CPUPERF_ST_MC_UNKNOWN;
        page->sensor_age_ms[i] = !v ? CPUPERF_ST_AGE_UNKNOWN : age > 0xfffffffeu ? 0xfffffffeu : (u32)age;
    }
    page->gts_state = s->gts ? s->gts_info.state : 0;
    page->gts_rounds = s->gts ? s->gts_info.round : 0;
    page->gts_fresh_mask = s->gts ? s->gts_info.fresh_mask : 0;
    page->gts_why = s->gts ? s->gts_info.why : 0;
    page->gts_dead_pa = s->gts ? s->gts_info.dead_pa : 0;
    for (u32 i = 0; i < 2; i++)
        page->fan_rpm_m[i] = i < s->nslow ? s->slow_mc[i] : CPUPERF_ST_MC_UNKNOWN;

#ifdef CPUPERF_FANS
    fan_publish(page, s);
#else
    page->fan_state = 0;
#endif

    const struct cpuperf_policy *p = s->pol;
    u32 ww = 0;
    for (u32 i = 0; i < 4; i++) {
        bool c = p && i < p->ncl;
        const struct cpuperf_cl_state *st = c ? &p->st[i] : NULL;
        page->cap[i] = s->gs.cap[i];
        page->target[i] = c ? st->target : CPUPERF_IDX_UNKNOWN;
        page->psc_last[i] = __atomic_load_n(&s->psc_last[i], __ATOMIC_RELAXED);
        page->psc_idx[i] = c ? cpuperf_psc_idx(&p->cl[i], page->psc_last[i]) : CPUPERF_IDX_UNKNOWN;
        page->psc_mhz[i] = c ? cpuperf_idx_mhz(&p->cl[i], page->psc_idx[i]) : 0;
        page->psc_writes[i] = c ? st->writes : 0;
        page->psc_busy[i] = c ? st->busy : 0;
        page->psc_reassert[i] = c ? st->reassert : 0;
        page->psc_fault[i] = c ? st->faults : 0;
        if (c)
            ww = sat_add(ww, st->would_write);
    }
    page->would_write = ww;
    for (u32 i = 0; i < 4; i++) { /* version 5: the CPPC applier */
        const struct cpuperf_ca_state *a = c_ca(p, i);
        bool c = a != NULL;

        page->ca_req[i] = c ? a->req : CPUPERF_IDX_UNKNOWN;
        page->ca_want[i] = c ? a->want : CPUPERF_IDX_UNKNOWN;
        page->ca_cap[i] = c ? a->cap : CPUPERF_IDX_UNKNOWN;
        page->ca_cur[i] = c ? a->cur : CPUPERF_IDX_UNKNOWN;
        page->ca_state[i] = c ? (u8)((a->verify ? 1u : 0u) | (a->resync ? 2u : 0u) | (a->dead ? 4u : 0u) | (a->limited ? 8u : 0u)) : 0;
        page->ca_hwlim[i] = c ? a->hw_limited : 0;
        page->ca_cur_mhz[i] = c ? cpuperf_idx_mhz(&p->cl[i], a->cur) : 0;
        page->ca_req_mhz[i] = c ? cpuperf_idx_mhz(&p->cl[i], a->req) : 0;
        page->ca_taken[i] = c ? a->taken : 0;
        page->ca_refused[i] = c ? a->not_taken : 0;
        page->ca_stores[i] = c ? a->stores : 0;
        page->ca_lowers[i] = c ? a->lowers : 0;
        page->ca_raises[i] = c ? a->raises : 0;
        page->ca_parks[i] = c ? a->parks : 0;
        page->ca_noop[i] = c ? a->noop : 0;
        page->ca_status[i] = c ? a->status : 0;
    }
    page->ev_lost = p ? p->ev_lost : 0;
    page->cppc_present = 0;
    if (p && p->cppc && p->cppc->snap)
        p->cppc->snap(p->cppc->ctx, page);
    page->deadman = p ? __atomic_load_n(&p->deadman, __ATOMIC_ACQUIRE) : 0; /* stored by the judging vCPU (final-review S-8) */
    __atomic_store_n(&page->svc_hb_ms, now_ms, __ATOMIC_RELAXED); /* the host's last publish (monitor; no longer the dead-man's input) */

    __atomic_store_n(&page->seq, odd + 1u, __ATOMIC_RELEASE);
}
