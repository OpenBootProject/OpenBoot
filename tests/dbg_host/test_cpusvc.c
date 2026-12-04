// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* test_cpusvc.c: service-core scheduler and seqlocked status page. The real SMC engine runs over the
 * scripted fake SMC (an on_send responder answers READ_KEY of the configured keys), the real policy over the fake PSC
 * words, and the clock is a test variable: one poll every 0.5 ms, the engine's microsecond clock set to the same
 * instant. No hardware. The fake PSC starts at [4:0] = 6, 2, 2 (cluster 0 at idx 4, clusters 1 and 2 at idx 0). */
#include "dbg_test.h"
#include "cpuperf_guard.h"
#include "cpuperf_policy.h"
#include "cpuperf_raise.h"
#include "cpuperf_greq.h"
#include "cpuperf_status.h"
#include "cpuperf_svc.h"
#include "soc/t6050/cpuperf_t6050.h"
#include "fake_psc.h"
#include "fake_smc.h"
#include "smc_engine.h"
#include "smc_proto.h"
#include "smc_value.h"
#include "tsens_gts.h"
#include <string.h>

#define PA0 0x210e20020ULL
#define PA1 0x211e20020ULL
#define PA2 0x212e20020ULL

#define MAXK 4

struct key {
    u32 key;
    u32 value; /* reply VALUE: the 4 data bytes, byte 0 in bits [7:0] */
    bool mute; /* never answers */
    u64 delay_us; /* reply delay; 0 means 100 us */
    s16 rlen;     /* reply length byte (bits 23:16); -1 means 4 */
};

struct rig {
    struct fake_smc fs;
    struct smc_engine eng;
    struct fake_psc fp;
    struct cpuperf_policy pol;
    struct guard_cfg gc;
    struct guard_state gs;
    struct cpuperf_sensor sens[2];
    struct cpuperf_sensor slow[1];
    struct key keys[MAXK];
    u32 nkeys;
    struct cpuperf_svc s;
    struct cpuperf_status page;
};

static struct rig R;

static u32 flt_bits(float f)
{
    union {
        float f;
        u32 u;
    } c = {.f = f};
    return c.u;
}

static u8 low5(u64 v) { return (u8)(v & 0x1f); }

/* Answers every READ_KEY of a configured, not muted key delay_us (default 100 us) later with RESULT 0 and the key's
 * value. */
static void responder(struct fake_smc *f, u64 msg, void *ctx)
{
    struct rig *r = ctx;
    if ((msg & 0xff) != SMC_OP_READ_KEY)
        return;
    u32 key = (u32)(msg >> 32);
    for (u32 i = 0; i < r->nkeys; i++) {
        if (r->keys[i].key != key || r->keys[i].mute)
            continue;
        u64 id = (msg >> 12) & 0xf;
        u64 d = r->keys[i].delay_us ? r->keys[i].delay_us : 100;
        fake_smc_inject(f, f->now + d, id << 12 | (u64)(r->keys[i].rlen < 0 ? 4 : r->keys[i].rlen) << 16 | (u64)r->keys[i].value << 32);
        return;
    }
}

static struct key *key_of(const char *k)
{
    for (u32 i = 0; i < R.nkeys; i++)
        if (R.keys[i].key == smc_fourcc(k))
            return &R.keys[i];
    return NULL;
}

static u64 clk_us;
static u64 fclk_now(void *ctx)
{
    (void)ctx;
    return clk_us++;
}

static void arm(struct guard_state *g, const struct guard_cfg *c)
{
    struct guard_sample in[2] = {{true, 45000, 0}, {true, 45000, 0}};
    guard_init(g, c);
    for (u32 i = 0; i < 3; i++) {
        in[0].t_ms = in[1].t_ms = i;
        guard_step(g, c, in, 2, i, true);
    }
    CHECK_EQ(g->mode, GUARD_NORMAL);
}

/* Two fast sensors TC0P 45.5 C and TC1P 41.0 C, one slow key F0Ac 1200.0 rpm, all 'flt ' of 4 bytes. armed: the
 * guard is NORMAL before the service core starts; launched: launch step L1 raised cluster 1 to idx 4. The owner
 * stays BOOT. */
static void rig(bool armed, bool launched)
{
    memset(&R, 0, sizeof(R));
    fake_smc_init(&R.fs, 0);
    fake_smc_set_time(&R.fs, 0);
    R.fs.on_send = responder;
    R.fs.on_send_ctx = &R;
    smc_eng_init(&R.eng, fake_smc_xport(&R.fs), 0, 1);

    fake_psc_init(&R.fp);
    fake_psc_word_at(&R.fp, PA1)->val = 2;
    fake_psc_word_at(&R.fp, PA2)->val = 2;
    cpuperf_policy_init(&R.pol, cpuperf_t6050, CPUPERF_NCLUSTERS, fake_psc_io(&R.fp));
    R.pol.write_build = true;
    R.pol.convention_ok = true;
    R.pol.svc_present = true;
    R.pol.p_raise_allowed = true;
    R.pol.launch_step = 1;

    cpuperf_guard_cfg_t6050(&R.gc);
    if (armed)
        arm(&R.gs, &R.gc);
    else
        guard_init(&R.gs, &R.gc);
    if (launched) {
        clk_us = 0;
        CHECK_EQ(cpuperf_launch_apply(&R.pol, &R.gs, fclk_now, NULL), CPF_OK);
        CHECK_EQ(cpuperf_raised_mask(&R.pol), 0x2);
        CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 6);
    }

    R.sens[0] = (struct cpuperf_sensor){smc_fourcc("TC0P"), SMC_T_FLT, 4, false};
    R.sens[1] = (struct cpuperf_sensor){smc_fourcc("TC1P"), SMC_T_FLT, 4, false};
    R.slow[0] = (struct cpuperf_sensor){smc_fourcc("F0Ac"), SMC_T_FLT, 4, false};
    R.keys[0] = (struct key){smc_fourcc("TC0P"), flt_bits(45.5f), false, 0, -1};
    R.keys[1] = (struct key){smc_fourcc("TC1P"), flt_bits(41.0f), false, 0, -1};
    R.keys[2] = (struct key){smc_fourcc("F0Ac"), flt_bits(1200.0f), false, 0, -1};
    R.nkeys = 3;

    cpuperf_svc_init(&R.s, &R.eng, &R.pol, &R.gs, &R.gc, R.sens, 2, R.slow, 1, &R.page);
}

/* One poll at half-millisecond tick k: engine clock k * 500 us, service clock k / 2 ms. */
static void poll_at(u64 k)
{
    fake_smc_set_time(&R.fs, k * 500);
    cpuperf_svc_poll(&R.s, k / 2);
}

static void run(u64 from_k, u64 to_k)
{
    for (u64 k = from_k; k < to_k; k++)
        poll_at(k);
}

static u32 sends_of(const char *k)
{
    u32 n = 0;
    for (u32 i = 0; i < R.fs.nlog; i++)
        n += (u32)(R.fs.log[i] >> 32) == smc_fourcc(k);
    return n;
}

static u64 last_write_of(u64 pa)
{
    u64 v = 0;
    for (u32 i = 0; i < R.fp.nw && i < FAKE_PSC_WLOG_MAX; i++)
        if (R.fp.wlog[i].pa == pa)
            v = R.fp.wlog[i].v;
    return v;
}

TEST(svc_not_owner_does_nothing)
{
    rig(true, true);
    u32 nr = R.fp.nr, nw = R.fp.nw, calls = R.fs.now_calls;
    CHECK_EQ(R.s.owner, CPUPERF_OWNER_BOOT);
    run(0, 6000);
    CHECK_EQ(R.fs.nlog, 0);         /* no word sent */
    CHECK_EQ(R.fs.now_calls, calls); /* the engine was not even pumped */
    CHECK_EQ(R.fp.nr, nr);           /* no PSC read */
    CHECK_EQ(R.fp.nw, nw);           /* no PSC write */
    CHECK_EQ(R.s.rounds, 0);
    CHECK_EQ(R.page.seq, 0);         /* the page belongs to the boot owner */
    CHECK_EQ(R.page.svc_hb_ms, 0);
}

TEST(svc_handover_only_with_service_core)
{
    rig(true, true);
    CHECK_EQ(cpuperf_svc_handover_if(&R.s, false, 0), false); /* no running service core: owner stays boot */
    CHECK_EQ(R.s.owner, CPUPERF_OWNER_BOOT);
    CHECK_EQ(cpuperf_svc_handover_if(&R.s, true, 0), true);
    CHECK_EQ(R.s.owner, CPUPERF_OWNER_SVC);
}

TEST(svc_one_action_per_poll)
{
    rig(true, true);
    key_of("TC0P")->value = flt_bits(109.0f); /* PASSIVE (3 C above the 106 C target): the stepped cap lowers the raised clusters one idx per round */
    cpuperf_svc_handover(&R.s, 0);
    u32 max_s = 0, max_r = 0, max_w = 0, max_g = 0;
    for (u64 k = 0; k < 6000; k++) {
        u32 s0 = R.fs.nlog, r0 = R.fp.nr, w0 = R.fp.nw, g0 = R.s.rounds;
        poll_at(k);
        if (R.fs.nlog - s0 > max_s)
            max_s = R.fs.nlog - s0;
        if (R.fp.nr - r0 > max_r)
            max_r = R.fp.nr - r0;
        if (R.fp.nw - w0 > max_w)
            max_w = R.fp.nw - w0;
        if (R.s.rounds - g0 > max_g)
            max_g = R.s.rounds - g0;
    }
    CHECK_EQ(max_s, 1); /* at most one send, and something was sent */
    CHECK_EQ(max_r, 1); /* at most one PSC read (psc_begin or psc_check) */
    CHECK_EQ(max_w, 1); /* at most one PSC write */
    CHECK_EQ(max_g, 1); /* at most one guard_step */
    CHECK_EQ(R.s.gs.mode, GUARD_CTRL);
    CHECK(R.s.gs.cap[0] < 4 && R.s.gs.cap[1] < 4); /* the stepped PASSIVE cap came down from the raised idx 4, one idx per round */
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA0)->val), R.s.gs.cap[0] + 2u); /* the applier follows the cap */
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), R.s.gs.cap[1] + 2u);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA2)->val), 2);
}

TEST(svc_round_every_1000ms)
{
    rig(false, false);
    cpuperf_svc_handover(&R.s, 0);
    run(0, 10000); /* 5000 ms of polls every 0.5 ms */
    CHECK_EQ(R.s.rounds, 5);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL); /* the service core armed the guard after three good rounds */
    CHECK_EQ(sends_of("TC0P"), 5);
    CHECK_EQ(sends_of("TC1P"), 5);
    CHECK_EQ(sends_of("F0Ac"), 1); /* round 0 only */
    CHECK_EQ(R.fs.nlog, 11);
    CHECK_EQ(R.s.last_round_ms, 4000);
}

TEST(svc_slow_every_10_rounds)
{
    rig(false, false);
    cpuperf_svc_handover(&R.s, 0);
    run(0, 40010); /* rounds start at 0, 1000, ..., 20000 ms */
    CHECK_EQ(R.s.rounds, 21);
    CHECK_EQ(sends_of("F0Ac"), 3); /* rounds 0, 10 and 20 */
    CHECK_EQ(sends_of("TC0P"), 21);
}

TEST(svc_missing_reply_is_blind_and_holds)
{
    rig(true, false);
    key_of("TC1P")->mute = true; /* the second sensor never answers: the engine times it out (20 ms) */
    cpuperf_svc_handover(&R.s, 0);
    run(0, 100); /* 50 ms: the first round is complete */
    CHECK_EQ(R.s.rounds, 1);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL); /* a blind round holds: no manufactured emergency */
    CHECK_EQ(R.s.gs.bad_mask, 0x2);
    CHECK(!R.s.samples[1].present);
    CHECK(R.s.samples[0].present);
    CHECK_EQ(R.s.samples[0].mc, 45500);
    CHECK_EQ(R.eng.ctr.timeouts, 1);
}

TEST(svc_slow_reply_still_counts)
{
    rig(true, false);
    key_of("TC1P")->delay_us = 3000; /* six polls pending, well inside the 20 ms engine timeout */
    cpuperf_svc_handover(&R.s, 0);
    run(0, 4);
    CHECK_EQ(R.s.round_i, 1); /* TC1P in flight */
    CHECK(R.s.inflight_id >= 0);
    run(4, 100);
    CHECK_EQ(R.s.rounds, 1);
    CHECK(R.s.samples[1].present);
    CHECK_EQ(R.s.samples[1].mc, 41000);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL);
    CHECK_EQ(R.s.gs.bad_mask, 0);
}

TEST(svc_dead_engine_drops_raised)
{
    rig(true, true);
    cpuperf_svc_handover(&R.s, 0);
    R.fs.crash = true; /* try_recv < 0: the engine is dead at the first pump */
    run(0, 40);
    CHECK(R.eng.dead);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL); /* a blind guard holds (no emergency from INT32_MAX) */
    CHECK(!R.s.samples[0].present);
    CHECK(!R.s.samples[1].present);
    CHECK(cpuperf_deadman(&R.pol, CPUPERF_DEADMAN_MS + 1, 0)); /* the vCPU judgement is the blind fail-safe */
    run(40, 80);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 2); /* the raised cluster is back at idx 0 */
    CHECK_EQ(low5(last_write_of(PA1)), 2);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA0)->val), 6); /* cluster 0 was never raised: a blind guard holds it where it is */
    CHECK_EQ(R.page.smc_state, CPUPERF_SMC_DEAD);
}

TEST(svc_stalled_round_is_hot)
{
    rig(true, false);
    R.fs.full = true; /* the mailbox never takes a word: every submit is EBUSY */
    cpuperf_svc_handover(&R.s, 0);
    run(0, 1998);
    CHECK_EQ(R.s.rounds, 0); /* still inside the first round at 998.5 ms */
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL);
    run(1998, 2004);
    CHECK_EQ(R.s.rounds, 1); /* the round is closed at 1000 ms with every key missing */
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL); /* blind: holds */
    CHECK_EQ(R.s.gs.bad_mask, 0x3);
    CHECK_EQ(R.fs.nlog, 0);
}

TEST(svc_bad_sensor_size_is_missing)
{
    rig(true, false);
    R.sens[1].size = 8; /* would need shmem: the service core never reads it */
    cpuperf_svc_init(&R.s, &R.eng, &R.pol, &R.gs, &R.gc, R.sens, 2, R.slow, 1, &R.page);
    cpuperf_svc_handover(&R.s, 0);
    run(0, 20);
    CHECK_EQ(R.s.rounds, 1);
    CHECK_EQ(sends_of("TC1P"), 0);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL); /* blind: holds */
    CHECK_EQ(R.s.gs.bad_mask, 0x2);
}

static void round_with_rlen(s16 rlen)
{
    rig(true, false);
    key_of("TC0P")->rlen = rlen;
    cpuperf_svc_handover(&R.s, 0);
    run(0, 100);
    CHECK_EQ(R.s.rounds, 1);
}

TEST(sensor_decode_rules)
{
    struct cpuperf_sensor k = {smc_fourcc("TC0P"), SMC_T_FLT, 4, false};
    u64 ok = 4ull << 16 | (u64)flt_bits(45.5f) << 32;
    s32 mc = 0;
    CHECK(cpuperf_sensor_decode(&k, ok, &mc));
    CHECK_EQ(mc, 45500);
    CHECK(!cpuperf_sensor_decode(&k, 0ull << 16 | (u64)flt_bits(45.5f) << 32, &mc));
    CHECK(!cpuperf_sensor_decode(&k, 2ull << 16 | (u64)flt_bits(45.5f) << 32, &mc));
    CHECK(!cpuperf_sensor_decode(&k, ok | 0x84, &mc));
    k.size = 0;
    CHECK(!cpuperf_sensor_decode(&k, ok, &mc));
    k.size = 8;
    CHECK(!cpuperf_sensor_decode(&k, ok, &mc));
    k.size = 4;
    CHECK(!cpuperf_sensor_decode(NULL, ok, &mc));
    CHECK(!cpuperf_sensor_decode(&k, ok, NULL));
}

TEST(svc_reply_len_zero_is_missing)
{
    round_with_rlen(0);
    CHECK(!R.s.samples[0].present);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL); /* blind: holds */
}

TEST(svc_reply_len_mismatch_is_missing)
{
    round_with_rlen(2);
    CHECK(!R.s.samples[0].present);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL); /* blind: holds */
}

TEST(svc_reply_len_match_decodes)
{
    round_with_rlen(4);
    CHECK(R.s.samples[0].present);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL);
    CHECK_EQ(R.s.gs.t_eff_mc, 45500);
}

TEST(svc_bad_table_is_hot)
{
    rig(true, false);
    cpuperf_svc_init(&R.s, &R.eng, &R.pol, &R.gs, &R.gc, R.sens, GUARD_MAX_SENSORS + 1, R.slow, 1, &R.page);
    cpuperf_svc_handover(&R.s, 0);
    run(0, 20);
    CHECK_EQ(R.s.rounds, 1);
    CHECK_EQ(sends_of("TC0P"), 0);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL); /* blind: holds */
}

TEST(svc_slow_keys_never_feed_guard)
{
    rig(true, false);
    key_of("F0Ac")->value = flt_bits(200.0f); /* 200000 milli: hotter than hard_mc if it were a temperature */
    cpuperf_svc_handover(&R.s, 0);
    run(0, 100);
    CHECK_EQ(R.s.rounds, 1);
    CHECK_EQ(sends_of("F0Ac"), 1);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL);
    CHECK_EQ(R.s.gs.t_eff_mc, 45500);
    CHECK_EQ(R.s.gs.bad_mask, 0);
    CHECK_EQ((u32)R.page.fan_rpm_m[0], (u32)200000);
    CHECK_EQ((u32)R.page.fan_rpm_m[1], (u32)CPUPERF_ST_MC_UNKNOWN);
}

TEST(svc_status_seq_even_and_consistent)
{
    rig(true, true);
    R.s.other_ep = &R.fs.nrecv; /* any u32 counter of the transport */
    cpuperf_svc_handover(&R.s, 0);
    run(0, 100);
    const struct cpuperf_status *p = &R.page;
    CHECK(p->seq != 0);
    CHECK_EQ(p->seq & 1, 0);
    CHECK_EQ(p->version, CPUPERF_STATUS_VERSION);
    CHECK_EQ(p->owner, CPUPERF_OWNER_SVC);
    CHECK_EQ(p->guard_mode, R.s.gs.mode);
    CHECK_EQ(p->guard_mode, GUARD_NORMAL);
    CHECK_EQ((u32)p->t_eff_mc, (u32)R.s.gs.t_eff_mc);
    CHECK_EQ(p->t_eff_mc, 45500);
    CHECK_EQ(p->guard_bad_mask, R.s.gs.bad_mask);
    CHECK_EQ(p->guard_hard_entries, R.s.gs.hard_entries);
    CHECK_EQ(p->guard_latched, R.s.gs.latched);
    for (u32 i = 0; i < 4; i++)
        CHECK_EQ(p->cap[i], R.s.gs.cap[i]);
    CHECK_EQ(p->target[0], 4);
    CHECK_EQ(p->target[1], 4);
    CHECK_EQ(p->target[2], 0);
    CHECK_EQ(p->target[3], CPUPERF_IDX_UNKNOWN);
    CHECK_EQ(p->sensor_mc[0], 45500);
    CHECK_EQ(p->sensor_mc[1], 41000);
    CHECK_EQ((u32)p->sensor_mc[2], (u32)CPUPERF_ST_MC_UNKNOWN);
    CHECK_EQ(p->sensor_age_ms[2], CPUPERF_ST_AGE_UNKNOWN);
    CHECK(p->sensor_age_ms[0] <= 50);
    CHECK_EQ(p->fan_rpm_m[0], 1200000);
    CHECK_EQ(low5(p->psc_last[1]), 6); /* the runtime applier read cluster 1 at idx 4 */
    CHECK_EQ(p->psc_writes[1], R.pol.st[1].writes);
    CHECK_EQ(p->deadman, 0);
    CHECK_EQ(p->smc.sent, R.eng.ctr.sent);
    CHECK_EQ(p->smc.done, R.eng.ctr.done);
    CHECK_EQ(p->smc_other_ep, R.fs.nrecv);
    u32 seq = p->seq;
    poll_at(100);
    CHECK_EQ(p->seq, seq + 2); /* one odd-even window per publish */
}

TEST(svc_publish_keeps_boot_fields)
{
    rig(true, true);
    R.page.build_flags = 0x5;
    R.page.smc_state = CPUPERF_SMC_INIT_OK;
    R.page.smc_fail_step = 0;
    R.page.smc_shmem = 0x1234000;
    R.page.convention_ok = 1;
    R.page.convention_mhz = 2652;
    R.page.policy_why = CPF_OK;
    cpuperf_svc_handover(&R.s, 0);
    run(0, 10);
    CHECK_EQ(R.page.build_flags, 0x5);
    CHECK_EQ(R.page.smc_state, CPUPERF_SMC_INIT_OK);
    CHECK_EQ(R.page.smc_shmem, 0x1234000);
    CHECK_EQ(R.page.convention_ok, 1);
    CHECK_EQ(R.page.convention_mhz, 2652);
    CHECK_EQ(R.page.policy_why, CPF_OK);
}

TEST(svc_heartbeat)
{
    rig(true, true);
    cpuperf_svc_handover(&R.s, 0);
    fake_smc_set_time(&R.fs, 1234000);
    cpuperf_svc_poll(&R.s, 1234);
    CHECK_EQ(R.page.svc_hb_ms, 1234);
    fake_smc_set_time(&R.fs, 1240000);
    cpuperf_svc_poll(&R.s, 1240);
    CHECK_EQ(R.page.svc_hb_ms, 1240);
    /* the dead-man reads that heartbeat: fresh, so nothing is dropped */
    CHECK(!cpuperf_deadman(&R.pol, 1240 + CPUPERF_DEADMAN_MS, R.page.svc_hb_ms));
    CHECK(cpuperf_deadman(&R.pol, 1241 + CPUPERF_DEADMAN_MS, R.page.svc_hb_ms));
}

TEST(svc_double_init_keeps_psc_io)
{
    rig(true, true);
    cpuperf_svc_init(&R.s, &R.eng, &R.pol, &R.gs, &R.gc, R.sens, 2, R.slow, 1, &R.page); /* second init */
    cpuperf_svc_handover(&R.s, 0);
    R.fs.crash = true;
    run(0, 40);
    CHECK(R.eng.dead);
    CHECK(cpuperf_deadman(&R.pol, CPUPERF_DEADMAN_MS + 1, 0)); /* the blind fail-safe is the vCPU judgement, not the guard */
    run(40, 80);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 2); /* the dead-man drop reached the fake */
    u32 nr = R.fp.nr;
    CHECK(cpuperf_deadman(&R.pol, 100000, 0));
    CHECK(R.fp.nr > nr);
}

TEST(svc_stalled_clock_inflight_round_deadline)
{
    rig(true, true);
    key_of("TC1P")->mute = true;
    cpuperf_svc_handover(&R.s, 0);
    for (u64 k = 0; k < 2100; k++) { /* engine time held at 0: its own timeout never fires */
        fake_smc_set_time(&R.fs, 0);
        cpuperf_svc_poll(&R.s, k / 2);
    }
    CHECK(R.s.rounds >= 1);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL); /* blind: holds */
    CHECK(R.s.gs.bad_mask & 2);
    for (u64 k = 2100; k < 2200; k++) {
        fake_smc_set_time(&R.fs, 0);
        cpuperf_svc_poll(&R.s, k / 2);
    }
    CHECK(cpuperf_deadman(&R.pol, 100000, 0)); /* the blind fail-safe: the vCPU judgement drops the raised cluster */
    for (u64 k = 2200; k < 2250; k++)
        poll_at(k);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 2);
    /* the abandoned ID must not be taken for key 0 of the next round: unmute and the next rounds read TC0P */
    key_of("TC1P")->mute = false;
    u32 r0 = R.s.rounds;
    u64 k = 2250;
    while (R.s.rounds < r0 + 1 && k < 20000) /* the open round still has the muted TC1P in flight: abandoned again */
        poll_at(k++);
    CHECK_EQ(R.s.rounds, r0 + 1);
    u32 tc0 = sends_of("TC0P");
    while (R.s.rounds < r0 + 2 && k < 20000) /* the next whole round must read TC0P itself */
        poll_at(k++);
    CHECK_EQ(R.s.rounds, r0 + 2);
    CHECK_EQ(sends_of("TC0P"), tc0 + 1);
    CHECK(R.s.samples[0].present);
    for (; k < 8000; k++)
        poll_at(k);
    CHECK(R.s.samples[0].present);
    CHECK_EQ(R.s.samples[0].mc, 45500);
}

/* The SMC answers after the round deadline but before the engine's own timeout: the given-up ID goes DONE and must
 * still be freed. Engine timeout 5 s, TC1P answers 1.5 s after the send. */
TEST(svc_late_reply_after_round_deadline_frees_id)
{
    rig(true, false);
    R.eng.timeout_us = 5000000;
    key_of("TC1P")->delay_us = 1500000;
    cpuperf_svc_handover(&R.s, 0);
    u32 tc0_prev = 0, rounds_prev = 0, rounds_with_tc0 = 0;
    for (u64 k = 0; k < 80000; k++) { /* 40 s */
        poll_at(k);
        if (R.s.rounds != rounds_prev) {
            rounds_prev = R.s.rounds;
            u32 n = sends_of("TC0P");
            rounds_with_tc0 += n > tc0_prev;
            tc0_prev = n;
        }
    }
    u32 done = 0, sent = 0;
    for (u32 i = 0; i < SMC_ENG_IDS; i++) {
        done += R.eng.state[i] == SMC_REQ_DONE;
        sent += R.eng.state[i] == SMC_REQ_SENT;
    }
    CHECK(R.s.rounds >= 35);
    CHECK_EQ(rounds_with_tc0, R.s.rounds); /* every round sent TC0P: the engine was never starved */
    CHECK(done <= 1);                      /* nothing piles up; at most the reply of the latest round */
    CHECK(sent <= 2);
    CHECK(R.s.samples[0].present);
    CHECK_EQ(R.s.samples[0].mc, 45500);
}

/* ---- plan BU4-3 (task B8-GUARD): G-TS rounds as the guard input ---- */

static struct tsens_gts_pub GP;
static struct tsens_gts GG; /* the writer's state: only state, why, dead_pa, fresh_mask are published from it */

/* the reading core publishes one round at ms with every cluster at mc (present) or missing */
static void gts_pub(u64 ms, s32 mc, bool present)
{
    struct guard_sample out[GTS_NCLUSTER];
    for (u32 c = 0; c < GTS_NCLUSTER; c++) {
        out[c].present = present;
        out[c].mc = mc;
        out[c].t_ms = ms;
    }
    GG.fresh_mask = present ? 0x7u : 0u;
    tsens_gts_publish(&GP, &GG, out);
}

static void gts_rig(bool armed, bool launched)
{
    rig(armed, launched);
    memset(&GP, 0, sizeof GP);
    tsens_gts_init(&GG);
    R.s.gts = &GP;
}

/* four fresh 58 C rounds 1000 ms apart: DISARMED -> NORMAL after the third consumed round; the SMC key round still runs, but its
 * 99 C replies never reach the guard */
TEST(svc_gts_arms_on_published_rounds)
{
    gts_rig(false, false);
    key_of("TC0P")->value = flt_bits(99.0f);
    key_of("TC1P")->value = flt_bits(99.0f);
    cpuperf_svc_handover(&R.s, 0);
    for (u32 r = 0; r < 4; r++) {
        gts_pub(1000u * r, 58000, true);
        run(2000u * r, 2000u * r + 2000u);
        CHECK_EQ(R.s.rounds, r + 1); /* one guard_step per consumed round, none from the key rounds */
        CHECK_EQ(R.s.gs.mode, r < 2 ? GUARD_DISARMED : GUARD_NORMAL);
        CHECK_EQ(R.s.gs.t_eff_mc, 58000);
    }
    CHECK(sends_of("TC0P") >= 4); /* the key round still reads its keys */
    CHECK_EQ(R.s.gts_round, 4);
    CHECK_EQ(R.page.version, CPUPERF_STATUS_VERSION);
    for (u32 c = 0; c < 3; c++)
        CHECK_EQ(R.page.sensor_mc[c], 58000);
    CHECK_EQ(R.page.sensor_mc[3], 99000); /* the SMC keys follow on the page (slots 3..), not in the guard */
    CHECK_EQ(R.page.sensor_mc[4], 99000);
    CHECK_EQ(R.page.gts_rounds, 4);
    CHECK_EQ(R.page.gts_fresh_mask, 0x7);
    CHECK_EQ(R.page.gts_state, GTS_IDLE);
}

/* Finding 2 (owner review 2026-11-15): the guard evaluates on the <=200 ms service cadence with the last
 * samples, decoupled from the 1 Hz G-TS rounds: the 500 ms down-rate is real time between rounds, a cached round
 * ages out and blindness holds, and re-evaluations never duplicate round side effects. */
TEST(svc_ctrl_rates_are_real_time_between_rounds)
{
    gts_rig(true, true);
    R.s.gc.cl[1].floor_idx = 0; /* cluster 1 is the raised one: headroom for the walk */
    cpuperf_svc_handover(&R.s, 0);
    gts_pub(0, 58000, true);
    run(0, 2000);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL);
    gts_pub(1000, 107000, true); /* one hot round: CTRL engages */
    run(2000, 2400);             /* now 1000..1200: the entry evaluation only */
    CHECK_EQ(R.s.gs.mode, GUARD_CTRL);
    u8 entry = R.s.gs.cap[1];
    CHECK(entry >= 3); /* the launched, raised cluster */
    CHECK(R.s.trans_n >= 1u); /* the entry reached the console transition ring */
    /* one second of the cached round: the cap walks at the real 500 ms down-rate */
    u32 evals0 = R.s.evals, rounds0 = R.s.rounds;
    run(2400, 4400); /* now 1200..2200 */
    CHECK_EQ(R.s.rounds, rounds0); /* re-evaluations are not rounds */
    CHECK(R.s.evals - evals0 >= 3); /* the cadence ran */
    u32 steps = entry - R.s.gs.cap[1];
    CHECK(steps >= 1 && steps <= 3); /* ~1 idx per 500 ms, not 1 Hz, never a jump */
    /* the cached round ages out after max_age_ms (3000): blindness walks the caps down to the floor (review 2026-11-18), never an EMERG */
    run(4400, 8800); /* now 2200..4400: the sample (t_ms 1000) ages out at 4000 */
    CHECK_EQ(R.s.gs.t_eff_mc, INT32_MAX);
    u8 held = R.s.gs.cap[1];
    u32 rounds_now = R.s.rounds;
    run(8800, 24000); /* now 4400..12000: blind */
    CHECK(R.s.gs.cap[1] <= held); /* the blind fallback only lowers */
    CHECK(R.s.gs.cap[1] >= R.s.gc.cl[1].floor_idx);
    CHECK_EQ(R.s.gs.mode, GUARD_CTRL);
    CHECK(R.s.rounds <= rounds_now + 4); /* the silent-round accounting only, ~1 per 3 s */
}

TEST(svc_gts_latched_stays_disarmed)
{
    gts_rig(false, false);
    cpuperf_svc_handover(&R.s, 0);
    for (u32 r = 0; r < 20; r++) {
        gts_pub(1000u * r, 58000, false);
        run(2000u * r, 2000u * r + 2000u);
    }
    CHECK_EQ(R.s.rounds, 20);
    CHECK_EQ(R.s.gs.mode, GUARD_DISARMED);
    for (u32 c = 0; c < 3; c++) {
        CHECK_EQ(R.page.sensor_mc[c], CPUPERF_ST_MC_UNKNOWN);
        CHECK_EQ(R.page.sensor_age_ms[c], CPUPERF_ST_AGE_UNKNOWN);
        CHECK_EQ(R.page.cap[c], GUARD_CAP_NONE);
    }
    CHECK_EQ(R.page.gts_fresh_mask, 0);
}

/* armed, cluster 1 raised at launch; then the reading core goes DEAD (fault): HARD, and the policy drops every owned cluster */
TEST(svc_gts_dead_goes_hard)
{
    gts_rig(true, true);
    cpuperf_svc_handover(&R.s, 0);
    gts_pub(0, 58000, true);
    run(0, 2000);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL);
    GG.state = GTS_DEAD;
    GG.why = GTS_WHY_FAULT;
    GG.dead_pa = 0x212ee4000ULL;
    gts_pub(1000, 0, false);
    run(2000, 2100);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL); /* blind: holds */
    CHECK_EQ(R.s.gs.bad_mask, 0x7);
    CHECK(cpuperf_deadman(&R.pol, CPUPERF_DEADMAN_MS + 2100, __atomic_load_n(&R.s.round_ok_ms, __ATOMIC_RELAXED)));
    run(2100, 2200);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 2); /* the raised cluster is back at idx 0 */
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA0)->val), 6); /* cluster 0 was never raised: a blind guard holds it */
    CHECK_EQ(R.page.gts_state, GTS_DEAD);
    CHECK_EQ(R.page.gts_why, GTS_WHY_FAULT);
    CHECK_EQ(R.page.gts_dead_pa, 0x212ee4000ULL);
    for (u32 c = 0; c < 3; c++)
        CHECK_EQ(R.page.sensor_mc[c], CPUPERF_ST_MC_UNKNOWN);
}

/* a reading core that publishes nothing for more than 3 * GTS_ROUND_MS: one all-missing guard_step: the guard holds (blind) */
TEST(svc_gts_silent_reader)
{
    gts_rig(false, false);
    cpuperf_svc_handover(&R.s, 0);
    for (u32 r = 0; r < 3; r++) {
        gts_pub(1000u * r, 58000, true);
        run(2000u * r, 2000u * r + 2000u);
    }
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL);
    CHECK_EQ(R.s.rounds, 3);
    /* the last consumed round was at 2000 ms (k = 4000); nothing more is published */
    run(6000, 10002); /* up to 5000.5 ms: 3000 ms after 2000 is not yet more than 3000 */
    CHECK_EQ(R.s.rounds, 3);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL);
    run(10002, 10003); /* 5001 ms */
    CHECK_EQ(R.s.rounds, 4);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL); /* blind: no manufactured emergency */
    CHECK_EQ(R.s.gs.bad_mask, 0x7);
    CHECK_EQ(__atomic_load_n(&R.s.round_ok_ms, __ATOMIC_RELAXED), 2000); /* a silent round is NO heartbeat (review 2026-11-18): the last live round's */
    run(10003, 16005); /* the next silent round 3000+ ms later, at 8002 ms */
    CHECK_EQ(R.s.rounds, 5);
}

/* a dead sweep (G4) publishes an all-missing round every second: consumed and counted, but no heartbeat; a live round is one again */
TEST(svc_gts_all_missing_rounds_are_no_heartbeat)
{
    gts_rig(false, false);
    cpuperf_svc_handover(&R.s, 0);
    gts_pub(0, 58000, true);
    run(0, 2000);
    u64 ok = __atomic_load_n(&R.s.round_ok_ms, __ATOMIC_RELAXED);
    u32 rounds = R.s.rounds;
    for (u32 r = 1; r <= 4; r++) {
        gts_pub(1000u * r, 0, false);
        run(2000u * r, 2000u * r + 2000u);
    }
    CHECK_EQ(R.s.rounds, rounds + 4); /* the rounds were consumed ... */
    CHECK_EQ(__atomic_load_n(&R.s.round_ok_ms, __ATOMIC_RELAXED), ok); /* ... without a heartbeat */
    gts_pub(5000, 58000, true);
    run(10000, 12000);
    CHECK(__atomic_load_n(&R.s.round_ok_ms, __ATOMIC_RELAXED) > ok); /* a live round refreshes it */
}

/* a partly live round (one cluster missing) is alive */
TEST(svc_gts_partial_round_is_a_heartbeat)
{
    struct guard_sample out[GTS_NCLUSTER] = {{true, 58000, 0}, {false, 0, 0}, {false, 0, 0}};
    gts_rig(false, false);
    cpuperf_svc_handover(&R.s, 0);
    GG.fresh_mask = 1u;
    tsens_gts_publish(&GP, &GG, out);
    run(4000, 6000); /* ~2000 ms after the hand-over at 0 */
    CHECK_EQ(R.s.rounds, 1);
    CHECK(__atomic_load_n(&R.s.round_ok_ms, __ATOMIC_RELAXED) > 0);
}

/* the reading core stamped a round 1 ms after the host read its clock (the publish crossed a millisecond while the step held
 * its own earlier clock): the sample counts at the host's now, not as a sample from the future */
TEST(svc_gts_round_stamped_after_host_clock)
{
    gts_rig(false, false);
    cpuperf_svc_handover(&R.s, 0);
    for (u32 r = 0; r < 3; r++) {
        gts_pub(1000u * r + 1u, 58000, true);
        poll_at(2000u * r); /* host clock 1000 * r ms, one ms before the round's stamp */
    }
    CHECK_EQ(R.s.rounds, 3);
    CHECK_EQ(R.s.gs.bad_mask, 0);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL);
}

/* the heartbeat in gts mode: only guard steps (consumed or silent rounds) stamp it, the SMC key rounds do not */
TEST(svc_gts_heartbeat_only_from_guard_rounds)
{
    gts_rig(false, false);
    cpuperf_svc_handover(&R.s, 7);
    run(0, 1990); /* two key rounds complete in 995 ms, nothing published, not yet silent */
    CHECK_EQ(R.s.rounds, 0);
    CHECK_EQ(__atomic_load_n(&R.s.round_ok_ms, __ATOMIC_RELAXED), 7);
    gts_pub(990, 58000, true);
    poll_at(1990);
    CHECK_EQ(R.s.rounds, 1);
    CHECK_EQ(__atomic_load_n(&R.s.round_ok_ms, __ATOMIC_RELAXED), 995);
}

/* without gts the page keeps the key layout and the gts fields are zero (svc_gts_none_unchanged: every test above this section
 * runs with gts NULL, unchanged) */
TEST(svc_gts_none_page_fields)
{
    rig(false, false);
    cpuperf_svc_handover(&R.s, 0);
    run(0, 200);
    CHECK(R.s.gts == NULL);
    CHECK_EQ(R.page.version, CPUPERF_STATUS_VERSION);
    CHECK_EQ(R.page.sensor_mc[0], 45500);
    CHECK_EQ(R.page.sensor_mc[1], 41000);
    CHECK_EQ(R.page.sensor_mc[2], CPUPERF_ST_MC_UNKNOWN);
    CHECK_EQ(R.page.gts_state, 0);
    CHECK_EQ(R.page.gts_rounds, 0);
    CHECK_EQ(R.page.gts_fresh_mask, 0);
    CHECK_EQ(R.page.gts_why, 0);
    CHECK_EQ(R.page.gts_dead_pa, 0);
}

/* one guard_step per poll at most, also when a round is published on every poll */
TEST(svc_gts_one_guard_step_per_poll)
{
    gts_rig(false, false);
    cpuperf_svc_handover(&R.s, 0);
    for (u64 k = 0; k < 4000; k++) {
        u32 g0 = R.s.rounds;
        gts_pub(k / 2, 58000, true);
        poll_at(k);
        CHECK(R.s.rounds - g0 <= 1);
    }
    CHECK_EQ(R.s.rounds, 4000);
}

/* ---- `cpuperf raise` (cpuperf_raise.h): the command over the real policy, guard and svc, the fake PSC ---- */

static char RL[16][200];
static u32 nRL;

static void rl_say(void *ctx, const char *line)
{
    (void)ctx;
    if (nRL < 16) {
        strncpy(RL[nRL], line, sizeof RL[0] - 1);
        RL[nRL][sizeof RL[0] - 1] = 0;
    }
    nRL++;
}

static u64 rl_now(void *ctx)
{
    (void)ctx;
    return clk_us += 100;
}

static const struct cpuperf_raise_io RIO = {rl_say, rl_now, NULL};

/* an armed guard (NORMAL, fresh G-TS rounds 58 C on all three clusters), clusters at their boot indices 4, 0, 0, owned, handed over */
static void raise_rig(void)
{
    gts_rig(true, false);
    R.pol.launch_step = 0; /* the launch only reads the boot indices (CPF_STEP0); the armed guard makes the policy own the clusters */
    clk_us = 0;
    CHECK_EQ(cpuperf_launch_apply(&R.pol, &R.gs, fclk_now, NULL), CPF_STEP0);
    CHECK(R.pol.owned);
    CHECK_EQ(R.pol.st[1].boot_idx, 0);
    R.s.gs = R.gs;
    R.s.gc = R.gc;
    cpuperf_svc_handover(&R.s, 0);
    gts_pub(0, 58000, true);
    run(0, 4);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL);
    CHECK_EQ(R.s.gs.t_eff_mc, 58000);
    CHECK_EQ(R.s.gts_info.fresh_mask, 7);
    memset(RL, 0, sizeof RL);
    nRL = 0;
}

static u32 psc_writes_total(void)
{
    return R.fp.nw;
}

TEST(raise_happy_path_one_store_c1)
{
    raise_rig();
    u32 nw0 = psc_writes_total(), crc = R.s.gc.cl[1].ceil_idx;
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 1, 1, &RIO), 0);
    CHECK_EQ(psc_writes_total() - nw0, 1);          /* exactly one store */
    CHECK_EQ(fake_psc_writes_of(&R.fp, PA1), 1);
    CHECK_EQ(low5(last_write_of(PA1)), 3);          /* idx 1 + 2 */
    CHECK(last_write_of(PA1) & PSC_SET);
    CHECK_EQ(R.pol.st[1].cur_idx, 1);
    CHECK_EQ(R.pol.st[1].target, 1);
    CHECK_EQ(R.pol.st[1].at_idx, 1);
    CHECK_EQ(R.pol.st[1].pending, 0);
    CHECK_EQ(cpuperf_deadman_mask(&R.pol), 0x2);    /* above the boot index: the dead-man covers it */
    CHECK_EQ(R.s.gc.cl[1].ceil_idx, crc);           /* 1644 MHz is below the default ceiling: unchanged */
    CHECK_EQ(nRL, 2);
    CHECK(strstr(RL[0], "cpuperf: raise c1 psc 0x2 -> 0x2000003 (idx 0 -> 1, 1644 MHz)") != NULL);
    CHECK(strstr(RL[1], "readback psc 0x2000003 idx 1 (1644 MHz) busy=0 done") != NULL);
    /* the applier agrees: many steps write nothing more */
    for (u64 k = 10; k < 4000; k++)
        poll_at(k);
    CHECK_EQ(fake_psc_writes_of(&R.fp, PA1), 1);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL);
}

TEST(raise_above_ceiling_raises_ceiling_and_trip_lowers_then_restores)
{
    raise_rig();
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 8, 1, &RIO), 0);
    CHECK_EQ(low5(last_write_of(PA1)), 10);
    CHECK_EQ(R.s.gc.cl[1].ceil_idx, 8);
    CHECK_EQ(R.s.gs.cap[1], 8);            /* the NORMAL cap lets it stand at once, not at the next round */
    CHECK_EQ(R.s.gc.cl[1].floor_idx, 2); /* the floor of the smooth CTRL cap */
    for (u64 k = 10; k < 4000; k++)
        poll_at(k);
    CHECK_EQ(fake_psc_writes_of(&R.fp, PA1), 1); /* the guard did not lower it back */
    /* a CTRL trip: the smooth controller steps it down, one idx per round */
    u64 ms = 2000;
    for (u32 r = 0; r < 4; r++) {
        gts_pub(ms + 1000u * r, 107000, true);
        run((ms + 1000u * r) * 2, (ms + 1000u * r) * 2 + 2000);
    }
    CHECK_EQ(R.s.gs.mode, GUARD_CTRL);
    CHECK_EQ(R.s.trip_mode, GUARD_CTRL);
    CHECK_EQ(R.s.trip_t_mc, 107000);
    CHECK(low5(fake_psc_word_at(&R.fp, PA1)->val) < 10); /* stepped down from the raised idx 8 (word 10), not dropped to idx 2 */
    /* clears: rounds below 100 C step the cap back up, then NORMAL: the cluster goes back to its raised target */
    for (u32 r = 1; r <= 16; r++) { /* one idx per 2 s */
        gts_pub(ms + 1000u * r, 58000, true);
        run((ms + 1000u * r) * 2, (ms + 1000u * r) * 2 + 2000);
    }
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 10);
    /* EMERG: one idx per round below the floor until idx 0 (never a jump) */
    ms = 9000;
    for (u32 r = 0; r < 12; r++) {
        gts_pub(ms + 1000u * r, 111000, true);
        run((ms + 1000u * r) * 2, (ms + 1000u * r) * 2 + 2000);
    }
    CHECK_EQ(R.s.gs.mode, GUARD_EMERG);
    CHECK_EQ(R.s.trip_mode, GUARD_EMERG);
    CHECK_EQ(low5(fake_psc_word_at(&R.fp, PA1)->val), 2);
}

TEST(raise_refusals_store_nothing)
{
    struct {
        const char *what;
        u32 cl, idx;
        int adt;
    } bad[] = {{"cluster 3", 3, 1, 1}, {"idx at nstates", 1, 15, 1}, {"idx far above", 1, 200, 1}, {"adt mismatch", 1, 1, -1}};
    for (u32 i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        raise_rig();
        CHECK_EQ(cpuperf_raise_exec(&R.s, bad[i].cl, bad[i].idx, bad[i].adt, &RIO), -1);
        CHECK_EQ(psc_writes_total(), 0);
        CHECK_EQ(nRL, 1);
        CHECK(strstr(RL[0], "(no store)") != NULL);
    }
    /* the guard is not NORMAL */
    raise_rig();
    R.s.gs.mode = GUARD_CTRL;
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 1, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused not-normal") != NULL);
    R.s.gs.mode = GUARD_DISARMED;
    nRL = 0;
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 1, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused not-armed") != NULL);
    /* not owned: the applier could not lower it again */
    raise_rig();
    R.pol.owned = false;
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 1, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused not-armed") != NULL);
    /* no fresh data: a cluster not fresh, a bad round, a dead reader */
    raise_rig();
    R.s.gts_info.fresh_mask = 5;
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 1, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused no-fresh-data") != NULL);
    raise_rig();
    R.s.gs.bad_mask = 1;
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 1, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused no-fresh-data") != NULL);
    raise_rig();
    R.s.gs.t_eff_mc = INT32_MAX;
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 1, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused no-fresh-data") != NULL);
    /* hardware-trip states */
    raise_rig();
    R.s.gts_info.state = GTS_DEAD;
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 1, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused trip-state") != NULL);
    raise_rig();
    R.s.gs.latched = true;
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 1, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused trip-state") != NULL);
    raise_rig();
    R.pol.deadman = true;
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 1, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused trip-state") != NULL);
    raise_rig();
    R.pol.st[1].fault = 1;
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 1, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused trip-state") != NULL);
    /* a negative bias, the P cluster without the A2 rule, no convention */
    raise_rig();
    R.s.bias_mc = -1000;
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 1, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused bias-negative") != NULL);
    raise_rig();
    R.pol.p_raise_allowed = false;
    CHECK_EQ(cpuperf_raise_exec(&R.s, 2, 1, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused p-cluster") != NULL);
    raise_rig();
    R.pol.convention_ok = false;
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 1, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused convention") != NULL);
    /* the dry-run build */
    raise_rig();
    R.pol.write_build = false;
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 1, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused no-write-build") != NULL);
    /* the word is BUSY, or does not hold an index of the table */
    raise_rig();
    fake_psc_word_at(&R.fp, PA1)->val = 2 | PSC_BUSY;
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 1, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused psc-busy") != NULL);
    raise_rig();
    fake_psc_word_at(&R.fp, PA1)->val = 0x1f;
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 1, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused psc-convention") != NULL);
    /* the applier has a check outstanding on the cluster */
    raise_rig();
    R.pol.st[1].pending = 1;
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 1, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused pending") != NULL);
    CHECK_EQ(psc_writes_total(), 0);
}

TEST(raise_revert_is_never_refused_for_guard_reasons)
{
    raise_rig();
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 8, 1, &RIO), 0);
    CHECK_EQ(cpuperf_deadman_mask(&R.pol), 0x2);
    CHECK_EQ(R.s.gc.cl[1].ceil_idx, 8);
    /* hot, latched, reader dead, bias negative: the revert still goes through */
    R.s.gs.mode = GUARD_EMERG;
    R.s.gs.latched = true;
    R.s.gts_info.state = GTS_DEAD;
    R.s.bias_mc = -5000;
    R.pol.st[1].pending = 0;
    nRL = 0;
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 0, 1, &RIO), 0);
    CHECK_EQ(low5(last_write_of(PA1)), 2);
    CHECK_EQ(R.pol.st[1].cur_idx, 0);
    CHECK_EQ(R.pol.st[1].target, 0);
    CHECK_EQ(cpuperf_deadman_mask(&R.pol), 0);      /* at the boot index again: no dead-man claim */
    CHECK_EQ(R.s.gc.cl[1].ceil_idx, 4);             /* the ceiling is back at its default */
    /* a request equal to the current index stores nothing */
    u32 nw = psc_writes_total();
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 0, 1, &RIO), 0);
    CHECK_EQ(psc_writes_total(), nw);
    CHECK(strstr(RL[nRL - 1], "already at idx 0") != NULL);
}

TEST(raise_waits_for_busy_and_leaves_a_stuck_busy_to_the_applier)
{
    raise_rig();
    fake_psc_word_at(&R.fp, PA1)->busy_reads = 3; /* reads BUSY three times after the store */
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 1, 1, &RIO), 0);
    CHECK_EQ(R.pol.st[1].pending, 0);
    CHECK_EQ(R.pol.st[1].at_idx, 1);
    CHECK(strstr(RL[nRL - 1], "done") != NULL);
    raise_rig();
    fake_psc_word_at(&R.fp, PA1)->busy_reads = 100000; /* never settles inside the bound */
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 1, 1, &RIO), 0);
    CHECK_EQ(R.pol.st[1].pending, 1);
    CHECK_EQ(R.pol.st[1].pend_idx, 1);
    CHECK(strstr(RL[nRL - 1], "busy=1 pending") != NULL);
    CHECK_EQ(fake_psc_writes_of(&R.fp, PA1), 1);
}

TEST(raise_a_word_that_does_not_show_the_index_is_a_mismatch_for_the_applier)
{
    raise_rig();
    fake_psc_word_at(&R.fp, PA1)->mismatch = true; /* the store does not change [4:0] */
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 1, 1, &RIO), 0);
    CHECK(strstr(RL[nRL - 1], "mismatch") != NULL);
    CHECK_EQ(R.pol.st[1].pending, 1);
    run(100, 200);                                 /* the applier's psc_check reads MISMATCH and faults the cluster */
    CHECK_EQ(R.pol.st[1].fault, 1);
}

/* `cpuperf bias`: added to every guard reading; cleared by init and by the hand-over */
TEST(bias_trips_the_guard_at_idle_and_clears)
{
    gts_rig(true, false);
    cpuperf_svc_handover(&R.s, 0);
    gts_pub(0, 58000, true);
    run(0, 4);
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL);
    R.s.bias_mc = 48000; /* 58 C + 48 C = 106 C: PASSIVE */
    gts_pub(1000, 58000, true);
    run(2000, 2004);
    CHECK_EQ(R.s.gs.mode, GUARD_CTRL);
    CHECK_EQ(R.s.gs.t_eff_mc, 106000);
    CHECK_EQ(R.page.t_eff_mc, 106000);
    CHECK_EQ(R.page.bias_mc, 48000);
    CHECK_EQ(R.page.trip_mode, GUARD_CTRL);
    CHECK_EQ(R.page.sensor_mc[0], 58000); /* the page keeps the raw reading */
    R.s.bias_mc = 52000; /* 110 C: HARD */
    gts_pub(2000, 58000, true);
    run(4000, 4004);
    CHECK_EQ(R.s.gs.mode, GUARD_EMERG);
    CHECK_EQ(R.page.trip_mode, GUARD_EMERG);
    R.s.bias_mc = 0;
    for (u32 r = 3; r < 30; r++) { /* 3 clear rounds, then one idx per 2 s from the HARD cap 0 */
        gts_pub(1000u * r, 58000, true);
        run(2000u * r, 2000u * r + 4);
    }
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL);
    CHECK_EQ(R.s.gs.t_eff_mc, 58000);
    /* a bias is RAM state of the svc: a hand-over or an init leaves none */
    R.s.bias_mc = 12345;
    cpuperf_svc_handover(&R.s, 5);
    CHECK_EQ(R.s.bias_mc, 0);
    R.s.bias_mc = 12345;
    cpuperf_svc_init(&R.s, &R.eng, &R.pol, &R.gs, &R.gc, R.sens, 2, R.slow, 1, &R.page);
    CHECK_EQ(R.s.bias_mc, 0);
    CHECK_EQ(R.s.trip_mode, 0);
}

/* all-cores plan T5: bias_ms is stamped by the first guard round that sees a bias and not again until the bias changes; trip_ms by the entry into PASSIVE / HARD */
TEST(bias_ms_set_once_per_bias)
{
    u64 first, second;

    gts_rig(true, false);
    cpuperf_svc_handover(&R.s, 0);
    gts_pub(0, 58000, true);
    run(0, 4);
    CHECK_EQ(R.s.bias_ms, 0); /* no bias, no clock */
    R.s.bias_mc = 48000;
    gts_pub(1000, 58000, true);
    run(2000, 2004);
    first = R.s.bias_ms;
    CHECK(first >= 1000 && first <= 1002); /* poll_at(k) runs the guard at k / 2 ms */
    CHECK_EQ(R.s.gs.mode, GUARD_CTRL);
    CHECK(R.s.trip_ms >= first && R.s.trip_ms <= 1002);
    CHECK_EQ(R.page.bias_ms, first);
    CHECK_EQ(R.page.trip_ms, R.s.trip_ms);
    gts_pub(2000, 58000, true);
    run(4000, 4004); /* the same bias, later rounds: not restamped */
    CHECK_EQ(R.s.bias_ms, first);
    R.s.bias_mc = 52000; /* a new bias restamps, and the HARD trip follows it */
    gts_pub(3000, 58000, true);
    run(6000, 6004);
    second = R.s.bias_ms;
    CHECK(second >= 3000 && second <= 3002);
    CHECK_EQ(R.s.gs.mode, GUARD_EMERG);
    CHECK(R.s.trip_ms >= second);
    R.s.bias_mc = 0; /* a cleared bias clears the clock; a hand-over clears both */
    gts_pub(4000, 58000, true);
    run(8000, 8004);
    CHECK_EQ(R.s.bias_ms, 0);
    R.s.bias_mc = 7;
    R.s.bias_ms = 5;
    R.s.trip_ms = 9;
    cpuperf_svc_handover(&R.s, 10);
    CHECK_EQ(R.s.bias_ms, 0);
    CHECK_EQ(R.s.trip_ms, 0);
}

/* ---- `cpuperf apsc off|on` (PSC bit 23) ---- */

TEST(apsc_off_sets_bit23_only_and_raise_keeps_it)
{
    raise_rig();
    fake_psc_word_at(&R.fp, PA1)->val = 0x400102; /* the boot word: bit 22 set, bit 23 clear = APSC on */
    CHECK_EQ(cpuperf_apsc_exec(&R.s, 1, true, 1, &RIO), 0);
    CHECK_EQ(fake_psc_writes_of(&R.fp, PA1), 1);
    CHECK_EQ(last_write_of(PA1), 0xc00102);        /* bit 23 added, bit 22, the index and everything else kept, no SET */
    CHECK(strstr(RL[0], "cpuperf: apsc c1 psc 0x400102 -> 0xc00102 (APSC off, bit 23 set)") != NULL);
    CHECK(strstr(RL[1], "readback psc 0xc00102 idx 0 apsc_off busy=0 apsc_pending=0") != NULL);
    /* already off: nothing more */
    nRL = 0;
    CHECK_EQ(cpuperf_apsc_exec(&R.s, 1, true, 1, &RIO), 0);
    CHECK_EQ(fake_psc_writes_of(&R.fp, PA1), 1);
    CHECK(strstr(RL[0], "already off") != NULL);
    /* a raise keeps bit 23 as the command left it, and so do the guard's own lowerings */
    CHECK_EQ(cpuperf_raise_exec(&R.s, 1, 3, 1, &RIO), 0);
    CHECK_EQ(last_write_of(PA1), 0xc00105 | PSC_SET);
    gts_pub(2000, 107000, true);                    /* PASSIVE: the applier lowers the cluster... */
    run(4000, 6000);
    CHECK_EQ(R.s.gs.mode, GUARD_CTRL);
    CHECK_EQ(fake_psc_word_at(&R.fp, PA1)->val & PSC_B23, PSC_B23); /* ...with bit 23 still set */
    /* ON clears it, in any guard state */
    R.s.gs.mode = GUARD_EMERG;
    nRL = 0;
    CHECK_EQ(cpuperf_apsc_exec(&R.s, 1, false, 1, &RIO), 0);
    CHECK_EQ(fake_psc_word_at(&R.fp, PA1)->val & PSC_B23, 0);
    CHECK(strstr(RL[0], "(APSC on, bit 23 clear)") != NULL);
}

TEST(apsc_off_is_refused_like_a_raise)
{
    raise_rig();
    fake_psc_word_at(&R.fp, PA1)->val = 0x400102;
    R.s.gs.mode = GUARD_CTRL;
    CHECK_EQ(cpuperf_apsc_exec(&R.s, 1, true, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused not-normal (no store)") != NULL);
    raise_rig();
    fake_psc_word_at(&R.fp, PA1)->val = 0x400102;
    R.s.gts_info.fresh_mask = 1;
    CHECK_EQ(cpuperf_apsc_exec(&R.s, 1, true, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused no-fresh-data") != NULL);
    raise_rig();
    fake_psc_word_at(&R.fp, PA1)->val = 0x400102;
    R.s.gs.latched = true;
    CHECK_EQ(cpuperf_apsc_exec(&R.s, 1, true, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused trip-state") != NULL);
    raise_rig();
    fake_psc_word_at(&R.fp, PA1)->val = 0x400102;
    R.pol.write_build = false;
    CHECK_EQ(cpuperf_apsc_exec(&R.s, 1, true, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused no-write-build") != NULL);
    raise_rig();
    CHECK_EQ(cpuperf_apsc_exec(&R.s, 3, true, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused bad-cluster") != NULL);
    raise_rig();
    fake_psc_word_at(&R.fp, PA1)->val = 0x400102 | PSC_APSC_PND; /* the APSC engine is busy */
    CHECK_EQ(cpuperf_apsc_exec(&R.s, 1, true, 1, &RIO), -1);
    CHECK(strstr(RL[0], "refused psc-busy") != NULL);
    CHECK_EQ(psc_writes_total(), 0);
}

TEST(apsc_waits_for_the_apsc_busy_bit)
{
    raise_rig();
    fake_psc_word_at(&R.fp, PA1)->val = 0x400102;
    fake_psc_word_at(&R.fp, PA1)->busy_reads = 3;
    CHECK_EQ(cpuperf_apsc_exec(&R.s, 1, true, 1, &RIO), 0);
    CHECK(strstr(RL[nRL - 1], "readback psc 0xc00102 idx 0 apsc_off busy=0") != NULL);
}

/* ---- `cpuperf unlatch` ---- */

static void latch_it(void)
{
    R.s.gs.latched = true;
    R.s.gs.hard_entries = 5;
    R.s.gs.mode = GUARD_CTRL; /* a latched guard sits in PASSIVE once the heat is gone */
}

TEST(unlatch_clears_the_latch_when_fresh_and_cool)
{
    raise_rig();
    latch_it();
    CHECK_EQ(cpuperf_unlatch_exec(&R.s, &RIO), 0);
    CHECK(!R.s.gs.latched);
    CHECK_EQ(R.s.gs.hard_entries, 0);
    CHECK_EQ(R.s.gs.mode, GUARD_CTRL);          /* the mode is not touched: it steps on its own */
    CHECK(strstr(RL[nRL - 1], "unlatch done") != NULL);
    CHECK_EQ(psc_writes_total(), 0);               /* a pure guard-state command: no PSC store of its own */
    /* and PASSIVE -> NORMAL works again after three clear rounds */
    for (u32 r = 1; r <= 4; r++) {
        gts_pub(1000u * r, 58000, true);
        run(2000u * r, 2000u * r + 4);
    }
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL);
}

TEST(unlatch_refuses_and_changes_nothing)
{
    raise_rig();
    CHECK_EQ(cpuperf_unlatch_exec(&R.s, &RIO), -1); /* not latched */
    CHECK(strstr(RL[0], "refused not-latched") != NULL);
    raise_rig();
    latch_it();
    R.s.gts_info.fresh_mask = 3;                    /* a cluster is not fresh */
    CHECK_EQ(cpuperf_unlatch_exec(&R.s, &RIO), -1);
    CHECK(strstr(RL[0], "refused no-fresh-data") != NULL);
    CHECK(R.s.gs.latched);
    raise_rig();
    latch_it();
    R.s.gs.t_eff_mc = INT32_MAX;                    /* a bad round */
    CHECK_EQ(cpuperf_unlatch_exec(&R.s, &RIO), -1);
    CHECK(strstr(RL[0], "refused no-fresh-data") != NULL);
    CHECK(strstr(RL[0], "t_eff=bad") != NULL);
    raise_rig();
    latch_it();
    R.s.gts_info.state = GTS_DEAD;
    CHECK_EQ(cpuperf_unlatch_exec(&R.s, &RIO), -1);
    CHECK(strstr(RL[0], "refused trip-state") != NULL);
    raise_rig();
    latch_it();
    R.pol.deadman = true;
    CHECK_EQ(cpuperf_unlatch_exec(&R.s, &RIO), -1);
    CHECK(strstr(RL[0], "refused trip-state") != NULL);
    raise_rig();
    latch_it();
    R.s.gs.t_eff_mc = 106000;                       /* at the PASSIVE threshold */
    CHECK_EQ(cpuperf_unlatch_exec(&R.s, &RIO), -1);
    CHECK(strstr(RL[0], "refused too-hot") != NULL);
    CHECK(R.s.gs.latched);
    CHECK_EQ(R.s.gs.hard_entries, 5);
    raise_rig();
    latch_it();
    R.s.gs.mode = GUARD_DISARMED;
    CHECK_EQ(cpuperf_unlatch_exec(&R.s, &RIO), -1);
    CHECK(strstr(RL[0], "refused not-armed") != NULL);
}

/* the steady-sensor rule through the whole stack: published rounds that keep 57-60 C with a quiet cluster never reach HARD */
TEST(steady_published_rounds_never_latch)
{
    gts_rig(true, false);
    cpuperf_svc_handover(&R.s, 0);
    for (u32 r = 0; r < 200; r++) {
        gts_pub(1000u * r, 57000 + (s32)(r % 3) * 300, true);
        run(2000u * r, 2000u * r + 4);
    }
    CHECK_EQ(R.s.gs.mode, GUARD_NORMAL);
    CHECK_EQ(R.s.gs.hard_entries, 0);
    CHECK(!R.s.gs.latched);
}

/* ---- guard test requests from the debug core (cpuperf_greq.h): `cpuperf bias` / `cpuperf unlatch` under a guest, through the mailbox words, served at the top of the poll ---- */

static u64 greq_req, greq_ack;
static struct cpuperf_greq greq_g;
static u32 greq_polls;

static void greq_hook(struct cpuperf_svc *s)
{
    greq_polls++;
    (void)cpuperf_greq_serve(s, &greq_g, &RIO);
}

static void greq_rig(void)
{
    raise_rig();
    greq_req = greq_ack = 0;
    greq_g = (struct cpuperf_greq){.req = &greq_req, .ack = &greq_ack};
    greq_polls = 0;
    R.s.pre_poll = greq_hook;
}

TEST(greq_bias_is_applied_by_the_hosts_next_poll_and_trips_the_guard)
{
    u32 seq;

    greq_rig();
    CHECK_EQ(cpuperf_greq_post(&greq_req, CPUPERF_GREQ_BIAS, 48000, &seq), 0);
    CHECK_EQ(R.s.bias_mc, 0);                       /* posting touches nothing of the guard: the host does */
    run(2000, 2004);
    CHECK_EQ(R.s.bias_mc, 48000);
    CHECK_EQ(cpuperf_greq_seq(greq_ack), seq);
    CHECK_EQ(cpuperf_greq_kind(greq_ack), CPUPERF_GREQ_BIAS);
    CHECK_EQ(cpuperf_greq_val(greq_ack), 0);
    CHECK(strstr(RL[nRL - 1], "bias 0 -> 48000 mC") != NULL);
    gts_pub(1000, 58000, true);                     /* 58 C + 48 C = 106 C: PASSIVE, as with the direct write of the bias test */
    run(2004, 2010);
    CHECK_EQ(R.s.gs.mode, GUARD_CTRL);
    CHECK_EQ(R.page.bias_mc, 48000);
    CHECK_EQ(cpuperf_greq_post(&greq_req, CPUPERF_GREQ_BIAS, 0, &seq), 0);
    run(2010, 2014);
    CHECK_EQ(R.s.bias_mc, 0);                       /* 0 clears it */
}

TEST(greq_bias_range_is_the_commands_range_and_is_checked_twice)
{
    u32 seq = 0;

    greq_rig();
    CHECK_EQ(cpuperf_greq_post(&greq_req, CPUPERF_GREQ_BIAS, 100001, &seq), -22);
    CHECK_EQ(cpuperf_greq_post(&greq_req, CPUPERF_GREQ_BIAS, -100001, &seq), -22);
    CHECK_EQ(cpuperf_greq_post(&greq_req, CPUPERF_GREQ_BIAS, (s64)1 << 40, &seq), -22);
    CHECK_EQ(cpuperf_greq_post(&greq_req, 7, 1, &seq), -22);
    CHECK_EQ(greq_req, 0);                          /* a refused post stores nothing */
    CHECK_EQ(cpuperf_greq_post(&greq_req, CPUPERF_GREQ_BIAS, 100000, &seq), 0);
    run(2000, 2002);
    CHECK_EQ(R.s.bias_mc, 100000);
    CHECK_EQ(cpuperf_greq_post(&greq_req, CPUPERF_GREQ_BIAS, -100000, &seq), 0);
    run(2002, 2004);
    CHECK_EQ(R.s.bias_mc, -100000);
    /* a word the debug core would never write (a forged or corrupted one) is refused by the host and changes nothing */
    greq_req = cpuperf_greq_pack(seq + 1, CPUPERF_GREQ_BIAS, 100001);
    run(2004, 2006);
    CHECK_EQ(R.s.bias_mc, -100000);
    CHECK_EQ(cpuperf_greq_seq(greq_ack), seq + 1);
    CHECK_EQ(cpuperf_greq_val(greq_ack), -22);
    CHECK(strstr(RL[nRL - 1], "bias refused") != NULL);
    greq_req = cpuperf_greq_pack(seq + 2, 9, 0);    /* an unknown kind */
    run(2006, 2008);
    CHECK_EQ(cpuperf_greq_val(greq_ack), -22);
    CHECK_EQ(R.s.bias_mc, -100000);
}

TEST(greq_a_request_is_served_once)
{
    u32 seq;

    greq_rig();
    CHECK_EQ(cpuperf_greq_post(&greq_req, CPUPERF_GREQ_BIAS, 5000, &seq), 0);
    run(2000, 2003);
    CHECK_EQ(R.s.bias_mc, 5000);
    u32 n = nRL;
    R.s.bias_mc = 0;                                /* a later change by another path is not undone by the old word */
    run(2003, 2010);
    CHECK_EQ(R.s.bias_mc, 0);
    CHECK_EQ(nRL, n);
    CHECK(greq_polls >= 10);                        /* the hook ran at every poll, and only the first served */
    /* the seq wraps past 0 */
    greq_req = cpuperf_greq_pack(0xffffff, CPUPERF_GREQ_BIAS, 1);
    CHECK_EQ(cpuperf_greq_post(&greq_req, CPUPERF_GREQ_BIAS, 2, &seq), 0);
    CHECK_EQ(seq, 1);
}

TEST(greq_unlatch_clears_the_latch_through_the_same_path_as_the_command)
{
    u32 seq;

    greq_rig();
    latch_it();
    CHECK_EQ(cpuperf_greq_post(&greq_req, CPUPERF_GREQ_UNLATCH, 12345, &seq), 0);   /* a value on unlatch is dropped */
    CHECK_EQ(cpuperf_greq_val(greq_req), 0);
    CHECK(R.s.gs.latched);
    run(2000, 2002);
    CHECK(!R.s.gs.latched);
    CHECK_EQ(R.s.gs.hard_entries, 0);
    CHECK_EQ(cpuperf_greq_seq(greq_ack), seq);
    CHECK_EQ(cpuperf_greq_val(greq_ack), 0);
    CHECK(strstr(RL[nRL - 1], "unlatch done") != NULL);
    CHECK_EQ(psc_writes_total(), 0);
    /* not latched: refused by the guard's own rules, acked as refused */
    CHECK_EQ(cpuperf_greq_post(&greq_req, CPUPERF_GREQ_UNLATCH, 0, &seq), 0);
    run(2002, 2004);
    CHECK_EQ(cpuperf_greq_val(greq_ack), -22);
    CHECK(strstr(RL[nRL - 1], "refused") != NULL || strstr(RL[nRL - 2], "refused") != NULL);
}

/* RESTART (the monitor's `reboot` in an SMC_RESTART image): the host stores the claim ack first and then runs the restart, which does not return on hardware */
static u32 greq_restarts;
static u64 greq_ack_seen_by_restart;

static void greq_restart_fake(void)
{
    greq_restarts++;
    greq_ack_seen_by_restart = __atomic_load_n(&greq_ack, __ATOMIC_ACQUIRE);
}

TEST(greq_restart_is_claimed_in_the_ack_before_the_restart_runs)
{
    u32 seq;

    greq_rig();
    greq_g.restart = greq_restart_fake;
    greq_restarts = 0;
    CHECK_EQ(cpuperf_greq_post(&greq_req, CPUPERF_GREQ_RESTART, 777, &seq), 0);
    CHECK_EQ(cpuperf_greq_val(greq_req), 0);        /* a value on restart is dropped */
    CHECK_EQ(cpuperf_greq_kind(greq_req), CPUPERF_GREQ_RESTART);
    CHECK_EQ(greq_restarts, 0);                     /* posting runs nothing: the host does */
    run(2000, 2002);
    CHECK_EQ(greq_restarts, 1);
    CHECK_EQ(cpuperf_greq_seq(greq_ack_seen_by_restart), seq);
    CHECK_EQ(cpuperf_greq_kind(greq_ack_seen_by_restart), CPUPERF_GREQ_RESTART);
    CHECK_EQ(cpuperf_greq_val(greq_ack_seen_by_restart), CPUPERF_GREQ_RC_RESTARTING); /* the debug core can see the host has it while it runs */
    CHECK(strstr(RL[nRL - 1], "restart requested by the debug core") != NULL);
    run(2002, 2010);
    CHECK_EQ(greq_restarts, 1);                     /* served once */
}

TEST(greq_restart_without_a_restart_function_is_refused_in_the_ack)
{
    u32 seq;

    greq_rig();                                     /* no restart: an image without SMC_RESTART */
    CHECK_EQ(cpuperf_greq_post(&greq_req, CPUPERF_GREQ_RESTART, 0, &seq), 0);
    run(2000, 2002);
    CHECK_EQ(cpuperf_greq_seq(greq_ack), seq);
    CHECK_EQ(cpuperf_greq_val(greq_ack), CPUPERF_GREQ_RC_NO_RESTART);
    CHECK_EQ(R.s.bias_mc, 0);
}

TEST(greq_nothing_is_served_without_a_hand_over_or_without_the_words)
{
    u32 seq;

    greq_rig();
    R.s.owner = CPUPERF_OWNER_BOOT;                 /* before the hand-over (or after a park): the host does not poll at all */
    CHECK_EQ(cpuperf_greq_post(&greq_req, CPUPERF_GREQ_BIAS, 9000, &seq), 0);
    run(2000, 2004);
    CHECK_EQ(R.s.bias_mc, 0);
    CHECK_EQ(greq_polls, 0);
    CHECK_EQ(greq_ack, 0);
    R.s.owner = CPUPERF_OWNER_SVC;
    greq_g.req = NULL;                              /* the DBG region is not accepted: no words */
    run(2004, 2008);
    CHECK_EQ(R.s.bias_mc, 0);
}
