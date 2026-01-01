// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* core/agx_knob.c: the runtime knobs of FULLRESET.md Q5 (IOCTL_AGXSYS_KNOB): name lookup, ranges, and that a set produces exactly the copies
 * StartDevice computes from the same registry value (wddm/agx_wddm.c, the block after agx_params_read), and reads back as that value. */
#include <string.h>
#include "agx_test.h"
#include "agx_knob.h"

struct copies {
    uint32_t uma, spin, scope, refuse, inject, psnap, guard, rfattr, bank1, chain, chainp, chainr, chainrf, perfl, floor_rt, fa_tol, fa_tmr, fa_fix, uatc, rtmcap, gbh, flushx, burst_f, burst_h, clate;
    _Bool pb, keepq, once, inv_off, wait_last, skip, rtmz, no_cookie, rtmzp_off;
};

static struct agx_knob_targets targets(struct copies *c)
{
    struct agx_knob_targets t = {
        .uma_reserve_fixed = &c->uma, .rec_pb_release = &c->pb, .rec_keep_queues = &c->keepq, .kick_spin_us = &c->spin, .kick_once = &c->once,
        .icache_inv_off = &c->inv_off, .icache_wait_last = &c->wait_last, .icache_skip_same = &c->skip, .rtm_zero_need = &c->rtmz,
        .cache_scope = &c->scope, .devctl_no_pwr_cookie = &c->no_cookie, .refuse_submit = &c->refuse, .test_inject = &c->inject,
        .psnap = &c->psnap, .uma_guard = &c->guard, .rfault_attr = &c->rfattr, .bank1_dump = &c->bank1, .chain_dep_ta = &c->chain, .chain_passes = &c->chainp, .chain_replay = &c->chainr, .chain_rep_fault = &c->chainrf, .perf_ledger = &c->perfl, .perf_floor_rt = &c->floor_rt, .fa_idle_tol = &c->fa_tol, .fa_timer_us = &c->fa_tmr, .fa_fixed = &c->fa_fix, .uat_user_cached = &c->uatc, .chain_rtm_cap_kib = &c->rtmcap, .rtm_zero_pass_off = &c->rtmzp_off, .gpu_busy_hint = &c->gbh, .burst_floor = &c->burst_f, .burst_hold_ms = &c->burst_h, .flush_exact = &c->flushx, .chain_late = &c->clate,
    };
    return t;
}

TEST(find_is_case_blind_and_exact)
{
    CHECK_EQ(agx_knob_find("UmaReserveFixed", 32), AGX_KNOB_UMA_RESERVE_FIXED);
    CHECK_EQ(agx_knob_find("umareservefixed", 32), AGX_KNOB_UMA_RESERVE_FIXED);
    CHECK_EQ(agx_knob_find("ICACHEINV", 32), AGX_KNOB_ICACHE_INV);
    CHECK_EQ(agx_knob_find("IcacheInvX", 32), -1);  /* no prefix match */
    CHECK_EQ(agx_knob_find("Icache", 32), -1);
    CHECK_EQ(agx_knob_find("DisplayMode", 32), -1); /* StartDevice-only parameters are not runtime knobs */
    CHECK_EQ(agx_knob_find("", 32), -1);
    CHECK_EQ(agx_knob_find(NULL, 32), -1);
}

TEST(find_stops_at_cap_without_a_terminator)
{
    char b[12];

    memcpy(b, "RecPbRelease", 12); /* exactly 12 bytes, no NUL */
    CHECK_EQ(agx_knob_find(b, 12), AGX_KNOB_REC_PB_RELEASE);
    CHECK_EQ(agx_knob_find(b, 11), -1); /* "RecPbReleas" */
}

TEST(every_knob_has_a_name_and_a_sane_range)
{
    for (unsigned id = 0; id < AGX_KNOB_N; id++) {
        const struct agx_knob_def *d = agx_knob_def(id);

        CHECK(d != NULL && d->name != NULL && d->name[0] != 0);
        CHECK(d->min <= d->max);
        CHECK(strlen(d->name) < 32); /* fits struct agxsys_knob_io.name with its terminator */
        CHECK_EQ(agx_knob_find(d->name, 32), id);
    }
    CHECK(agx_knob_def(AGX_KNOB_N) == NULL);
}

TEST(check_ranges)
{
    CHECK_EQ(agx_knob_check(AGX_KNOB_UMA_RESERVE_FIXED, 0x200), AGX_KNOB_OK);
    CHECK_EQ(agx_knob_check(AGX_KNOB_UMA_RESERVE_FIXED, 0x201), AGX_KNOB_RANGE);
    CHECK_EQ(agx_knob_check(AGX_KNOB_ICACHE_INV, 2), AGX_KNOB_OK);
    CHECK_EQ(agx_knob_check(AGX_KNOB_ICACHE_INV, 3), AGX_KNOB_RANGE);
    CHECK_EQ(agx_knob_check(AGX_KNOB_REC_PB_RELEASE, 2), AGX_KNOB_RANGE);
    CHECK_EQ(agx_knob_check(AGX_KNOB_REFUSE_SUBMIT, 0xffffffffu), AGX_KNOB_OK);
    CHECK_EQ(agx_knob_check(AGX_KNOB_N, 0), AGX_KNOB_UNKNOWN);
}

/* the StartDevice forms, written out once more here so a change on either side shows */
static void startdevice_form(struct copies *c, unsigned id, uint32_t v)
{
    switch (id) {
    case AGX_KNOB_UMA_RESERVE_FIXED: c->uma = v; break;
    case AGX_KNOB_REC_PB_RELEASE: c->pb = v != 0; break;
    case AGX_KNOB_REC_KEEP_QUEUES: c->keepq = v != 0; break;
    case AGX_KNOB_KICK_SPIN_US: c->spin = v; break;
    case AGX_KNOB_KICK_ONCE: c->once = v != 0; break;
    case AGX_KNOB_ICACHE_INV: c->inv_off = v ? 0 : 1; c->wait_last = v == 2; break;
    case AGX_KNOB_ICACHE_SKIP: c->skip = v != 0; break;
    case AGX_KNOB_RTM_ZERO_NEED: c->rtmz = v != 0; break;
    case AGX_KNOB_CACHE_SCOPE: c->scope = v & 7u; break;
    case AGX_KNOB_DEVCTL_PWR_COOKIE: c->no_cookie = v ? 0 : 1; break;
    case AGX_KNOB_REFUSE_SUBMIT: c->refuse = v; break;
    case AGX_KNOB_TEST_INJECT: c->inject = v; break;
    case AGX_KNOB_PSNAP: c->psnap = v; break;
    case AGX_KNOB_UMA_GUARD: c->guard = v; break;
    case AGX_KNOB_RFAULT_ATTR: c->rfattr = v; break;
    case AGX_KNOB_BANK1_DUMP: c->bank1 = v; break;
    case AGX_KNOB_CHAIN_DEP_TA: c->chain = v; break;
    case AGX_KNOB_CHAIN_PASSES: c->chainp = v; break;
    case AGX_KNOB_CHAIN_REPLAY: c->chainr = v; break;
    case AGX_KNOB_CHAIN_REPLAY_FAULT: c->chainrf = v; break;
    case AGX_KNOB_PERF_LEDGER: c->perfl = v; break;
    case AGX_KNOB_PERF_FLOOR_RT: c->floor_rt = v; break;
    case AGX_KNOB_FA_IDLE_TOL: c->fa_tol = v; break;
    case AGX_KNOB_FA_TIMER_US: c->fa_tmr = v; break;
    case AGX_KNOB_FA_FIXED: c->fa_fix = v; break;
    case AGX_KNOB_UAT_USER_CACHED: c->uatc = v; break;
    case AGX_KNOB_CHAIN_RTM_CAP: c->rtmcap = v; break;
    case AGX_KNOB_RTM_ZERO_PASS: c->rtmzp_off = v == 0; break; /* RTMCAP: stored inverted, the registry default 1 = today */
    case AGX_KNOB_BURST_FLOOR: c->burst_f = v; break;
    case AGX_KNOB_BURST_HOLD_MS: c->burst_h = v; break;
    case AGX_KNOB_GPU_BUSY_HINT: c->gbh = v; break;
    case AGX_KNOB_FLUSH_EXACT: c->flushx = v; break;
    case AGX_KNOB_CHAIN_LATE: c->clate = v; break;
    }
}

TEST(apply_matches_startdevice_and_reads_back)
{
    for (unsigned id = 0; id < AGX_KNOB_N; id++) {
        const struct agx_knob_def *d = agx_knob_def(id);
        const uint32_t vals[] = {d->min, d->max, d->min + (d->max - d->min) / 2, d->max > 0 ? 1u : 0u};

        for (unsigned k = 0; k < sizeof vals / sizeof vals[0]; k++) {
            struct copies got, want;
            struct agx_knob_targets t;

            memset(&got, 0x5a, sizeof got);
            memcpy(&want, &got, sizeof got);
            t = targets(&got);
            agx_knob_apply(&t, id, vals[k]);
            startdevice_form(&want, id, vals[k]);
            CHECK_MEM(&got, &want, sizeof got); /* only this knob's copies changed, and to the StartDevice form */
            CHECK_EQ(agx_knob_read(&t, id), vals[k]);
        }
    }
}

TEST(null_members_are_skipped)
{
    struct agx_knob_targets t;
    uint32_t uma = 7;

    memset(&t, 0, sizeof t);
    t.uma_reserve_fixed = &uma;
    agx_knob_apply(&t, AGX_KNOB_ICACHE_INV, 2); /* no member: nothing happens */
    agx_knob_apply(&t, AGX_KNOB_UMA_RESERVE_FIXED, 0x60);
    CHECK_EQ(uma, 0x60);
    CHECK_EQ(agx_knob_read(&t, AGX_KNOB_ICACHE_INV), 0);
    agx_knob_apply(NULL, AGX_KNOB_UMA_RESERVE_FIXED, 1);
    CHECK_EQ(agx_knob_read(NULL, AGX_KNOB_UMA_RESERVE_FIXED), 0);
}

/* SECNEXT: Bank1Dump is a runtime trigger knob (agxlog -B) */
TEST(secnext_bank1_dump_knob)
{
    CHECK_EQ(agx_knob_find("Bank1Dump", 32), AGX_KNOB_BANK1_DUMP);
    CHECK_EQ(agx_knob_check(AGX_KNOB_BANK1_DUMP, 1), AGX_KNOB_OK);
    CHECK_EQ(agx_knob_check(AGX_KNOB_BANK1_DUMP, 2), AGX_KNOB_RANGE);
}

/* SECS6: the three knobs exist under their design names, default range, and are runtime-only */
TEST(secs6_knobs)
{
    CHECK_EQ(agx_knob_find("PSnap", 32), AGX_KNOB_PSNAP);
    CHECK_EQ(agx_knob_find("umaguard", 32), AGX_KNOB_UMA_GUARD);
    CHECK_EQ(agx_knob_find("RFaultAttr", 32), AGX_KNOB_RFAULT_ATTR);
    CHECK_EQ(agx_knob_check(AGX_KNOB_PSNAP, 2), AGX_KNOB_RANGE);
    CHECK_EQ(agx_knob_check(AGX_KNOB_UMA_GUARD, 2), AGX_KNOB_OK);
    CHECK_EQ(agx_knob_check(AGX_KNOB_UMA_GUARD, 3), AGX_KNOB_RANGE);
    CHECK_EQ(agx_knob_check(AGX_KNOB_RFAULT_ATTR, 2), AGX_KNOB_RANGE);
}

/* NATIVE-PERF S0: PerfLedger is a runtime knob, 0 / 1 / 2 */
TEST(nps0_perf_ledger_knob)
{
    CHECK_EQ(agx_knob_find("PerfLedger", 32), AGX_KNOB_PERF_LEDGER);
    CHECK_EQ(agx_knob_check(AGX_KNOB_PERF_LEDGER, 2), AGX_KNOB_OK);
    CHECK_EQ(agx_knob_check(AGX_KNOB_PERF_LEDGER, 3), AGX_KNOB_RANGE);
}

/* BYSTANDER: FlushExact is a runtime knob, 0 / 1, default 0 */
TEST(bystander_flush_exact_knob)
{
    CHECK_EQ(agx_knob_find("FlushExact", 32), AGX_KNOB_FLUSH_EXACT);
    CHECK_EQ(agx_knob_find("flushexact", 32), AGX_KNOB_FLUSH_EXACT);
    CHECK_EQ(agx_knob_check(AGX_KNOB_FLUSH_EXACT, 1), AGX_KNOB_OK);
    CHECK_EQ(agx_knob_check(AGX_KNOB_FLUSH_EXACT, 2), AGX_KNOB_RANGE);
    CHECK_EQ(agx_knob_def(AGX_KNOB_FLUSH_EXACT)->max, 1);
}

/* CACHEMAP: UatUserCached is a runtime knob, 0 / 1 (default 0 = the 0x308 class stays) */
TEST(cachemap_uat_user_cached_knob)
{
    struct copies c;
    struct agx_knob_targets t;

    memset(&c, 0, sizeof c);
    t = targets(&c);
    CHECK_EQ(agx_knob_find("uatusercached", 32), AGX_KNOB_UAT_USER_CACHED);
    CHECK_EQ(agx_knob_check(AGX_KNOB_UAT_USER_CACHED, 1), AGX_KNOB_OK);
    CHECK_EQ(agx_knob_check(AGX_KNOB_UAT_USER_CACHED, 2), AGX_KNOB_RANGE);
    CHECK_EQ(agx_knob_read(&t, AGX_KNOB_UAT_USER_CACHED), 0);
    agx_knob_apply(&t, AGX_KNOB_UAT_USER_CACHED, 1);
    CHECK_EQ(c.uatc, 1);
    CHECK_EQ(agx_knob_read(&t, AGX_KNOB_UAT_USER_CACHED), 1);
}

/* R29(b): GpuBusyHint is a runtime knob, 0 / 1 (default 0 = no hypercall is ever made) */
TEST(r29b_gpu_busy_hint_knob)
{
    struct copies c;
    struct agx_knob_targets t;

    memset(&c, 0, sizeof c);
    t = targets(&c);
    CHECK_EQ(agx_knob_find("gpubusyhint", 32), AGX_KNOB_GPU_BUSY_HINT);
    CHECK_EQ(agx_knob_check(AGX_KNOB_GPU_BUSY_HINT, 1), AGX_KNOB_OK);
    CHECK_EQ(agx_knob_check(AGX_KNOB_GPU_BUSY_HINT, 2), AGX_KNOB_RANGE);
    CHECK_EQ(agx_knob_read(&t, AGX_KNOB_GPU_BUSY_HINT), 0);
    agx_knob_apply(&t, AGX_KNOB_GPU_BUSY_HINT, 1);
    CHECK_EQ(c.gbh, 1);
    CHECK_EQ(agx_knob_read(&t, AGX_KNOB_GPU_BUSY_HINT), 1);
    agx_knob_apply(&t, AGX_KNOB_GPU_BUSY_HINT, 0);
    CHECK_EQ(c.gbh, 0);
}

/* BURSTFLOOR K3: BurstFloor 0..13 and BurstHoldMs 0..5000, both default 0 = no burst policy */
TEST(burstfloor_knobs)
{
    struct copies c;
    struct agx_knob_targets t;

    memset(&c, 0, sizeof c);
    t = targets(&c);
    CHECK_EQ(agx_knob_find("burstfloor", 32), AGX_KNOB_BURST_FLOOR);
    CHECK_EQ(agx_knob_find("BurstHoldMs", 32), AGX_KNOB_BURST_HOLD_MS);
    CHECK_EQ(agx_knob_check(AGX_KNOB_BURST_FLOOR, 13), AGX_KNOB_OK);
    CHECK_EQ(agx_knob_check(AGX_KNOB_BURST_FLOOR, 14), AGX_KNOB_RANGE);
    CHECK_EQ(agx_knob_check(AGX_KNOB_BURST_HOLD_MS, 5000), AGX_KNOB_OK);
    CHECK_EQ(agx_knob_check(AGX_KNOB_BURST_HOLD_MS, 5001), AGX_KNOB_RANGE);
    CHECK_EQ(agx_knob_read(&t, AGX_KNOB_BURST_FLOOR), 0);
    CHECK_EQ(agx_knob_read(&t, AGX_KNOB_BURST_HOLD_MS), 0);
    agx_knob_apply(&t, AGX_KNOB_BURST_FLOOR, 7);
    agx_knob_apply(&t, AGX_KNOB_BURST_HOLD_MS, 150);
    CHECK_EQ(c.burst_f, 7);
    CHECK_EQ(c.burst_h, 150);
    CHECK_EQ(agx_knob_read(&t, AGX_KNOB_BURST_FLOOR), 7);
    CHECK_EQ(agx_knob_read(&t, AGX_KNOB_BURST_HOLD_MS), 150);
}
