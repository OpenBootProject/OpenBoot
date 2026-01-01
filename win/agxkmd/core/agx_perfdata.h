// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Task Manager / D3DKMT_QUERYSTATISTICS perf data of the adapter (WDDM 2.4+): the values dxgkrnl asks the KMD for with DxgkDdiQueryAdapterInfo types 24 (NODEPERFDATA), 25 (ADAPTERPERFDATA),
 * 26 (ADAPTERPERFDATA_CAPS). Pure logic, no OS, no DXGK types: the glue (wddm/agx_wddm.c) copies these records into DXGK_NODE_PERFDATA / DXGK_ADAPTER_PERFDATA / DXGK_ADAPTER_PERFDATACAPS.
 * Why it exists (TASKMGR.md): dxgkrnl 10.0.28000.3501 DxgkQueryStatisticsInternal appends the node perf data to EVERY node statistics query (type 0x12, and type 5) and the adapter perf data + caps +
 * GPU version to the physical-adapter query (type 10); when the KMD refuses type 24 / 25 the whole query returns the error and the caller (Task Manager's GPU engine counters, the PDH GPU Engine
 * set) gets nothing. Unknown values are 0 ("not reported"), never a made-up number. */
#ifndef AGX_PERFDATA_H
#define AGX_PERFDATA_H

#include <stdint.h>

/* what the glue knows at the moment of the query */
struct agx_perf_src {
    uint32_t state;         /* the firmware's current GPU perf state (power block PB+0x38): 0 = GPU off (idle power-off), 1..n = run state */
    uint32_t n;             /* entries of mhz[] (ADT perf-states), 0 = table unknown */
    const uint32_t *mhz;    /* MHz per ADT entry; the table is either state 1..13 at [0..12] or has state 0 at [0] (see agx_perf_state_mhz) */
    uint32_t temp_dc;       /* GPU temperature in deci-Celsius, 0 = no source (the SMC Tg* keys through the telemetry page, core/agx_smct.h, or the registry test value) */
    uint32_t power_pm;      /* adapter power in tenths of a percent of its limit, 0 = unknown */
    uint32_t power_mw;      /* the GPU rail power in mW from the SMC telemetry, 0 = not reported */
    uint32_t power_max_mw;  /* the limit power_pm is a percentage of (registry GpuPowerMaxMw), 0 = unknown: then the power stays 0 */
    uint32_t fan_rpm;       /* the SMC fan speed, 0 = not reported */
    uint32_t fan_max_rpm;   /* the SMC fan maximum, 0 = unknown */
    uint32_t state_valid;   /* 0 = `state` could not be read (device not started / power block not mapped): frequency is reported as 0 */
};

struct agx_perf_node {
    uint64_t freq_hz, max_freq_hz, max_freq_oc_hz;
    uint32_t mv, mv_max, mv_max_oc;
    uint64_t max_transition_latency; /* 100 ns units */
};

struct agx_perf_adapter {
    uint64_t mem_freq_hz, mem_max_freq_hz, mem_max_freq_oc_hz, mem_bandwidth_bytes, pcie_bandwidth_bytes;
    uint32_t fan_rpm, power, temperature_dc;
    uint8_t power_state_override;
};

struct agx_perf_caps {
    uint64_t max_mem_bandwidth, max_pcie_bandwidth;
    uint32_t max_fan_rpm, temperature_max_dc, temperature_warn_dc;
};

/* The M5 Pro memory peak: 307 GB/s ([P] macos-perf-report.md: "87 percent of the 307 GB/s of this DRAM"). Temperature limits: the OpenBoot guard thresholds (PASSIVE 105 C, HARD 110 C) [H: not a GPU-specific figure]. */
#define AGX_PERF_MAX_MEM_BANDWIDTH 307000000000ull
#define AGX_PERF_TEMP_WARN_DC 1050u
#define AGX_PERF_TEMP_MAX_DC 1100u
/* a reading outside 1 deci-C .. 150 C is treated as no reading */
#define AGX_PERF_TEMP_SANE_MAX_DC 1500u

/* MHz of firmware perf state `state` (1..13 on the M5 Pro: 338 .. 1620 MHz): the ADT table may list the run states at [0..] or state 0 first; a table whose first entry is 0 is read as "state 0 first". 0 for state 0, an unknown table or a state beyond it. */
uint32_t agx_perf_state_mhz(const struct agx_perf_src *s, uint32_t state);
/* the highest run frequency of the table, MHz, 0 if unknown */
uint32_t agx_perf_max_mhz(const struct agx_perf_src *s);

void agx_perf_node_fill(const struct agx_perf_src *s, struct agx_perf_node *o);
void agx_perf_adapter_fill(const struct agx_perf_src *s, struct agx_perf_adapter *o);
void agx_perf_caps_fill(const struct agx_perf_src *s, struct agx_perf_caps *o);

#endif
