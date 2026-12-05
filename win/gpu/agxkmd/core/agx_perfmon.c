/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* PERF.md section 10: pure helpers of the perf read-out and the thermal back-off (agx_perfmon.h). No OS include. */
#include "agx_perfmon.h"
#include "agx_dvfs.h"

uint32_t agx_perfmon_f32_c(uint32_t f)
{
    const uint32_t e = (f >> 23) & 0xffu;
    uint64_t m;
    int sh;

    if ((f >> 31) || e == 0 || e == 0xffu)
        return 0;
    if (e >= 127 + 24) /* >= 2^24: out of range for a percent */
        return 0;
    m = (uint64_t)((f & 0x7fffffu) | 0x800000u) * 100u; /* value * 100 = m * 2^(e - 127 - 23) */
    sh = (int)e - 127 - 23;
    return (uint32_t)(sh >= 0 ? m << sh : m >> -sh);
}

void agx_perfmon_read(const uint8_t *pb, const uint8_t *cfg, struct agx_perf_sample *s)
{
    s->cur = agx_dvfs_get32(pb, AGX_DVFS_PB_CUR);
    s->target = agx_dvfs_get32(pb, AGX_DVFS_PB_TARGET);
    s->limiter = agx_dvfs_get32(pb, AGX_DVFS_PB_LIMITER);
    s->util_in = agx_dvfs_get32(pb, AGX_DVFS_PB_UTIL_IN);
    s->util_filt_c = agx_perfmon_f32_c(agx_dvfs_get32(pb, AGX_DVFS_PB_UTIL_FILT));
    s->util_out_c = agx_perfmon_f32_c(agx_dvfs_get32(pb, AGX_DVFS_PB_UTIL_OUT));
    s->afr = agx_dvfs_get32(pb, AGX_DVFS_PB_AFR_CUR);
    s->floor = agx_dvfs_get32(pb, AGX_DVFS_PB_FLOOR);
    s->cap = cfg != 0 ? agx_dvfs_get32(cfg, AGX_DVFS_CFG_CAP) : AGX_PERFMON_NA;
    s->hw_state = s->hw_afr = AGX_PERFMON_NA;
}

int agx_perfmon_add(struct agx_perfmon *m, const struct agx_perf_sample *s)
{
    const uint32_t c = s->cur & 15u;
    int line;

    m->jobs[c]++;
    if (c > m->max_cur)
        m->max_cur = c;
    line = m->n == 0 || c != m->last_cur || (m->n % AGX_PERFMON_EVERY) == 0;
    m->n++;
    m->last_cur = c;
    if (!line || m->lines >= AGX_PERFMON_LINES)
        return 0;
    m->lines++;
    return 1;
}

uint32_t agx_perfmon_tcap_step(uint32_t cap, uint32_t top, uint32_t temp_dc, uint32_t limit_c)
{
    const uint32_t lo = AGX_PERFMON_TCAP_MIN < top ? AGX_PERFMON_TCAP_MIN : top;

    if (cap == 0 || cap > top)
        cap = top;
    if (temp_dc == 0 || limit_c == 0)
        return cap;
    if (temp_dc >= limit_c * 10u)
        return cap > lo ? cap - 1 : cap; /* hot never raises the cap */
    if (temp_dc <= (limit_c - AGX_PERFMON_HYST_C) * 10u && cap < top)
        return cap + 1;
    return cap;
}

/* PERF.md section 10.10: the PerfTrace words. PB: mode, duty-off flag, duty ticks, state pair 0/1, pair index, cur, limiter, target, AFR cur, +0x8c, target 2, on-state,
 * util in, util filt (f32), util out (f32), perf req; caps: avg power, avg power fixed, fast die, PPM, 4, c, f, floor; avg-power model: power in (cfg+0x88 copy, f32), filtered (f32),
 * power u32, error (f32), integrator (f32), output (f32); keep-alive mode, residency stamp. cfg: +0x88 power input, +0x90 power-interface target, +0x94 power override,
 * +0x98 avg-power fixed cap source (F1:0x193e0:124 copies it to PB+0x461c every window), +0x9c cap. HW: G+0xd4c000, G+0xd4c004 core state, G+0xd06160 AFR, G+0xd10080 dashboard. */
const uint32_t agx_ptr_pb_off[AGX_PTR_PB_N] = {0x00cu, 0x010u, 0x018u, 0x02cu, 0x030u, 0x034u, 0x038u, 0x04cu, 0x050u, 0x078u, 0x08cu, 0x090u, 0x0a4u,
                                               0x121ccu, 0x0b9cu, 0x0bccu, 0x0bd4u,
                                               0x4618u, 0x461cu, 0x23d4u, 0x0b04u, 0x4124u, 0x4864u, 0x49d0u, 0x22ccu,
                                               0x44acu, 0x44b4u, 0x45e4u, 0x4608u, 0x460cu, 0x4610u, 0x12318u};
const uint32_t agx_ptr_cfg_off[AGX_PTR_CFG_N] = {0x0a8u, 0x090u, 0x0b0u, 0x098u, 0x09cu}; /* 10.10 b: +0xa8 util target, +0xb0 fixed demand replace +0x88 / +0x94 (0 on every 054 trace) */
const uint32_t agx_ptr_hw_off[AGX_PTR_HW_N] = {0xd4c000u, 0xd4c004u, 0xd06160u, 0xd10080u};
const uint32_t agx_ptr_x_off[AGX_PTR_X_N] = {0x224u, 0xba0u, 0xbd8u}; /* residency stamp, live util target, live fixed demand */
