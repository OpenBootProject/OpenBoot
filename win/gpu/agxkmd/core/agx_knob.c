// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* See agx_knob.h. */
#include "agx_knob.h"

#include <stddef.h>

static const struct agx_knob_def defs[AGX_KNOB_N] = {
    [AGX_KNOB_UMA_RESERVE_FIXED] = {"UmaReserveFixed", 0, 0x200},
    [AGX_KNOB_REC_PB_RELEASE] = {"RecPbRelease", 0, 1},
    [AGX_KNOB_REC_KEEP_QUEUES] = {"RecKeepQueues", 0, 1},
    [AGX_KNOB_KICK_SPIN_US] = {"KickSpinUs", 0, 100000},
    [AGX_KNOB_KICK_ONCE] = {"KickOnce", 0, 1},
    [AGX_KNOB_ICACHE_INV] = {"IcacheInv", 0, 2},
    [AGX_KNOB_ICACHE_SKIP] = {"IcacheSkip", 0, 1},
    [AGX_KNOB_RTM_ZERO_NEED] = {"RtmZeroNeed", 0, 1},
    [AGX_KNOB_CACHE_SCOPE] = {"CacheScope", 0, 7},
    [AGX_KNOB_DEVCTL_PWR_COOKIE] = {"DevctlPwrCookie", 0, 1},
    [AGX_KNOB_REFUSE_SUBMIT] = {"RefuseSubmit", 0, 0xffffffffu},
    [AGX_KNOB_TEST_INJECT] = {"TestInject", 0, 5},
    [AGX_KNOB_PSNAP] = {"PSnap", 0, 1},
    [AGX_KNOB_UMA_GUARD] = {"UmaGuard", 0, 2},
    [AGX_KNOB_RFAULT_ATTR] = {"RFaultAttr", 0, 1},
    [AGX_KNOB_BANK1_DUMP] = {"Bank1Dump", 0, 1},
    [AGX_KNOB_FLUSH_EXACT] = {"FlushExact", 0, 1},
    [AGX_KNOB_CHAIN_DEP_TA] = {"ChainDepTa", 0, 2},
    [AGX_KNOB_CHAIN_PASSES] = {"ChainPasses", 0, 8},
    [AGX_KNOB_CHAIN_RTM_CAP] = {"ChainRtmCap", 0, 4096},
    [AGX_KNOB_RTM_ZERO_PASS] = {"RtmZeroPass", 0, 1},
    [AGX_KNOB_CHAIN_REPLAY] = {"ChainReplay", 0, 8},
    [AGX_KNOB_CHAIN_REPLAY_FAULT] = {"ChainReplayFault", 0, 8},
    [AGX_KNOB_PERF_LEDGER] = {"PerfLedger", 0, 2},
    [AGX_KNOB_PERF_FLOOR_RT] = {"PerfFloorRt", 0, 13},
    [AGX_KNOB_FA_IDLE_TOL] = {"FaIdleTol", 0, 90},
    [AGX_KNOB_FA_TIMER_US] = {"FaTimerUs", 0, 8000},
    [AGX_KNOB_FA_FIXED] = {"FaFixed", 0, 13},
    [AGX_KNOB_UAT_USER_CACHED] = {"UatUserCached", 0, 1},
    [AGX_KNOB_BURST_FLOOR] = {"BurstFloor", 0, 13},
    [AGX_KNOB_BURST_HOLD_MS] = {"BurstHoldMs", 0, 5000},
    [AGX_KNOB_GPU_BUSY_HINT] = {"GpuBusyHint", 0, 1},
    [AGX_KNOB_CHAIN_LATE] = {"ChainLate", 0, 1},
};

const struct agx_knob_def *agx_knob_def(unsigned id)
{
    return id < AGX_KNOB_N ? &defs[id] : NULL;
}

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

int agx_knob_find(const char *name, unsigned cap)
{
    if (name == NULL)
        return -1;
    for (unsigned id = 0; id < AGX_KNOB_N; id++) {
        const char *k = defs[id].name;
        unsigned i = 0;

        while (i < cap && k[i] != 0 && name[i] != 0 && lower(k[i]) == lower(name[i]))
            i++;
        if (k[i] == 0 && (i == cap || name[i] == 0))
            return (int)id;
    }
    return -1;
}

enum agx_knob_status agx_knob_check(unsigned id, uint32_t v)
{
    if (id >= AGX_KNOB_N)
        return AGX_KNOB_UNKNOWN;
    return v < defs[id].min || v > defs[id].max ? AGX_KNOB_RANGE : AGX_KNOB_OK;
}

#define PUT(m, x)              \
    do {                       \
        if (t->m != NULL)      \
            *t->m = (x);       \
    } while (0)
#define GET(m) (t->m != NULL ? (uint32_t)*t->m : 0u)

/* the forms of agx_wddm.c StartDevice (the block after agx_params_read) */
void agx_knob_apply(const struct agx_knob_targets *t, unsigned id, uint32_t v)
{
    if (t == NULL)
        return;
    switch (id) {
    case AGX_KNOB_UMA_RESERVE_FIXED: PUT(uma_reserve_fixed, v); break;
    case AGX_KNOB_REC_PB_RELEASE: PUT(rec_pb_release, v != 0); break;
    case AGX_KNOB_REC_KEEP_QUEUES: PUT(rec_keep_queues, v != 0); break;
    case AGX_KNOB_KICK_SPIN_US: PUT(kick_spin_us, v); break;
    case AGX_KNOB_KICK_ONCE: PUT(kick_once, v != 0); break;
    case AGX_KNOB_ICACHE_INV:
        PUT(icache_inv_off, v == 0);
        PUT(icache_wait_last, v == 2);
        break;
    case AGX_KNOB_ICACHE_SKIP: PUT(icache_skip_same, v != 0); break;
    case AGX_KNOB_RTM_ZERO_NEED: PUT(rtm_zero_need, v != 0); break;
    case AGX_KNOB_CACHE_SCOPE: PUT(cache_scope, v & 7u); break;
    case AGX_KNOB_DEVCTL_PWR_COOKIE: PUT(devctl_no_pwr_cookie, v == 0); break;
    case AGX_KNOB_REFUSE_SUBMIT: PUT(refuse_submit, v); break;
    case AGX_KNOB_TEST_INJECT: PUT(test_inject, v); break;
    case AGX_KNOB_PSNAP: PUT(psnap, v); break;
    case AGX_KNOB_UMA_GUARD: PUT(uma_guard, v); break;
    case AGX_KNOB_RFAULT_ATTR: PUT(rfault_attr, v); break;
    case AGX_KNOB_BANK1_DUMP: PUT(bank1_dump, v); break;
    case AGX_KNOB_FLUSH_EXACT: PUT(flush_exact, v); break;
    case AGX_KNOB_CHAIN_DEP_TA: PUT(chain_dep_ta, v); break;
    case AGX_KNOB_CHAIN_PASSES: PUT(chain_passes, v); break;
    case AGX_KNOB_CHAIN_RTM_CAP: PUT(chain_rtm_cap_kib, v); break;
    case AGX_KNOB_RTM_ZERO_PASS: PUT(rtm_zero_pass_off, v == 0); break;
    case AGX_KNOB_CHAIN_REPLAY: PUT(chain_replay, v); break;
    case AGX_KNOB_CHAIN_REPLAY_FAULT: PUT(chain_rep_fault, v); break;
    case AGX_KNOB_PERF_LEDGER: PUT(perf_ledger, v); break;
    case AGX_KNOB_PERF_FLOOR_RT: PUT(perf_floor_rt, v); break;
    case AGX_KNOB_FA_IDLE_TOL: PUT(fa_idle_tol, v); break;
    case AGX_KNOB_FA_TIMER_US: PUT(fa_timer_us, v); break;
    case AGX_KNOB_FA_FIXED: PUT(fa_fixed, v); break;
    case AGX_KNOB_UAT_USER_CACHED: PUT(uat_user_cached, v); break;
    case AGX_KNOB_BURST_FLOOR: PUT(burst_floor, v); break;
    case AGX_KNOB_BURST_HOLD_MS: PUT(burst_hold_ms, v); break;
    case AGX_KNOB_GPU_BUSY_HINT: PUT(gpu_busy_hint, v); break;
    case AGX_KNOB_CHAIN_LATE: PUT(chain_late, v); break;
    default: break;
    }
}

uint32_t agx_knob_read(const struct agx_knob_targets *t, unsigned id)
{
    if (t == NULL)
        return 0;
    switch (id) {
    case AGX_KNOB_UMA_RESERVE_FIXED: return GET(uma_reserve_fixed);
    case AGX_KNOB_REC_PB_RELEASE: return GET(rec_pb_release);
    case AGX_KNOB_REC_KEEP_QUEUES: return GET(rec_keep_queues);
    case AGX_KNOB_KICK_SPIN_US: return GET(kick_spin_us);
    case AGX_KNOB_KICK_ONCE: return GET(kick_once);
    case AGX_KNOB_ICACHE_INV:
        if (t->icache_inv_off == NULL)
            return 0;
        return *t->icache_inv_off ? 0u : (t->icache_wait_last != NULL && *t->icache_wait_last) ? 2u : 1u;
    case AGX_KNOB_ICACHE_SKIP: return GET(icache_skip_same);
    case AGX_KNOB_RTM_ZERO_NEED: return GET(rtm_zero_need);
    case AGX_KNOB_CACHE_SCOPE: return GET(cache_scope);
    case AGX_KNOB_DEVCTL_PWR_COOKIE: return t->devctl_no_pwr_cookie != NULL ? (*t->devctl_no_pwr_cookie ? 0u : 1u) : 0u;
    case AGX_KNOB_REFUSE_SUBMIT: return GET(refuse_submit);
    case AGX_KNOB_TEST_INJECT: return GET(test_inject);
    case AGX_KNOB_PSNAP: return GET(psnap);
    case AGX_KNOB_UMA_GUARD: return GET(uma_guard);
    case AGX_KNOB_RFAULT_ATTR: return GET(rfault_attr);
    case AGX_KNOB_BANK1_DUMP: return GET(bank1_dump);
    case AGX_KNOB_FLUSH_EXACT: return GET(flush_exact);
    case AGX_KNOB_CHAIN_DEP_TA: return GET(chain_dep_ta);
    case AGX_KNOB_CHAIN_PASSES: return GET(chain_passes);
    case AGX_KNOB_CHAIN_RTM_CAP: return GET(chain_rtm_cap_kib);
    case AGX_KNOB_RTM_ZERO_PASS: return t->rtm_zero_pass_off != NULL ? (*t->rtm_zero_pass_off ? 0u : 1u) : 0u;
    case AGX_KNOB_CHAIN_REPLAY: return GET(chain_replay);
    case AGX_KNOB_CHAIN_REPLAY_FAULT: return GET(chain_rep_fault);
    case AGX_KNOB_PERF_LEDGER: return GET(perf_ledger);
    case AGX_KNOB_PERF_FLOOR_RT: return GET(perf_floor_rt);
    case AGX_KNOB_FA_IDLE_TOL: return GET(fa_idle_tol);
    case AGX_KNOB_FA_TIMER_US: return GET(fa_timer_us);
    case AGX_KNOB_FA_FIXED: return GET(fa_fixed);
    case AGX_KNOB_UAT_USER_CACHED: return GET(uat_user_cached);
    case AGX_KNOB_BURST_FLOOR: return GET(burst_floor);
    case AGX_KNOB_BURST_HOLD_MS: return GET(burst_hold_ms);
    case AGX_KNOB_GPU_BUSY_HINT: return GET(gpu_busy_hint);
    case AGX_KNOB_CHAIN_LATE: return GET(chain_late);
    default: return 0;
    }
}
