// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "agx_perfdata.h"

uint32_t agx_perf_state_mhz(const struct agx_perf_src *s, uint32_t state)
{
    uint32_t idx;

    if (s == 0 || s->mhz == 0 || s->n == 0 || state == 0)
        return 0;
    idx = s->mhz[0] == 0 ? state : state - 1u; /* [0] == 0: the table starts with state 0 (off) */
    return idx < s->n ? s->mhz[idx] : 0;
}

uint32_t agx_perf_max_mhz(const struct agx_perf_src *s)
{
    uint32_t i, m = 0;

    if (s == 0 || s->mhz == 0)
        return 0;
    for (i = 0; i < s->n && i < 16; i++)
        if (s->mhz[i] > m)
            m = s->mhz[i];
    return m;
}

void agx_perf_node_fill(const struct agx_perf_src *s, struct agx_perf_node *o)
{
    const uint64_t max = (uint64_t)agx_perf_max_mhz(s) * 1000000ull;

    o->freq_hz = s->state_valid ? (uint64_t)agx_perf_state_mhz(s, s->state) * 1000000ull : 0;
    o->max_freq_hz = max;
    o->max_freq_oc_hz = max; /* no overclock: the same as the maximum */
    o->mv = o->mv_max = o->mv_max_oc = 0; /* no voltage source: not reported */
    o->max_transition_latency = 0;
}

void agx_perf_adapter_fill(const struct agx_perf_src *s, struct agx_perf_adapter *o)
{
    o->mem_freq_hz = o->mem_max_freq_hz = o->mem_max_freq_oc_hz = 0; /* the memory clock is not read by the guest */
    o->mem_bandwidth_bytes = o->pcie_bandwidth_bytes = 0;
    o->fan_rpm = s->fan_rpm; /* the SMC's fans through the telemetry page; 0 without it */
    o->power = s->power_pm;
    if (o->power == 0 && s->power_mw != 0 && s->power_max_mw != 0) { /* tenths of a percent of the limit, clamped to 100.0 % */
        uint64_t pm = (uint64_t)s->power_mw * 1000ull / s->power_max_mw;

        o->power = pm > 1000ull ? 1000u : (uint32_t)pm;
    }
    o->temperature_dc = (s->temp_dc != 0 && s->temp_dc <= AGX_PERF_TEMP_SANE_MAX_DC) ? s->temp_dc : 0;
    o->power_state_override = 0;
}

void agx_perf_caps_fill(const struct agx_perf_src *s, struct agx_perf_caps *o)
{
    o->max_mem_bandwidth = AGX_PERF_MAX_MEM_BANDWIDTH;
    o->max_pcie_bandwidth = 0;
    o->max_fan_rpm = s ? s->fan_max_rpm : 0;
    o->temperature_max_dc = AGX_PERF_TEMP_MAX_DC;
    o->temperature_warn_dc = AGX_PERF_TEMP_WARN_DC;
}
