/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See agx_adt_power.h. The body is the block that stood in agx_fwboot_hw.c (agxfw boot), moved here without a change of behaviour. */
#include "agx_adt_power.h"
#include "adt.h"
#include <string.h>

void agx_adt_power_read(const void *blob, struct agx_gpu_adt_power *apout)
{
    static const char *const pn[3] = {"gpu-idle-off-delay-ms", "gpu-fender-idle-off-delay-ms", "gpu-fw-early-wake-timeout-ms"};
    struct agx_gpu_adt_power ap;
    const int sgx = adt_path_offset(blob, "/arm-io/sgx");
    u32 l = 0, cl = 0, l1 = 0, l2 = 0, l3 = 0, l4 = 0;
    const u32 *pc, *ps, *ns, *bp, *ck, *ms;

    memset(&ap, 0, sizeof ap);
    pc = adt_getprop(blob, sgx, "perf-state-count", &cl); /* gate 9 (bit 256): perf-states = {Hz, mV} pairs, bin 0 then bin 1; count perf-state-count */
    ps = adt_getprop(blob, sgx, "perf-states", &l);
    {
        u32 n = pc && cl == 4 ? *pc : 0;

        if (ps && n && n <= 16 && l >= 16 * n) {
            ap.perf_valid = true;
            ap.perf_n = n;
            for (u32 i = 0; i < n; i++) {
                ap.perf_mhz[i] = ps[2 * i] / 1000000;
                ap.perf_mhz1[i] = ps[2 * n + 2 * i] / 1000000;
            }
        }
    }
    ns = adt_getprop(blob, sgx, "gpu-num-perf-states", &l1); /* gate 9b (bit 512) */
    bp = adt_getprop(blob, sgx, "gpu-perf-base-pstate", &l2);
    ck = adt_getprop(blob, sgx, "gpu-pwr-sample-period-aic-clks", &l3);
    ms = adt_getprop(blob, sgx, "gpu-power-sample-period", &l4); /* gate 9c (bit 1024) */
    if (ns && l1 == 4) {
        ap.num_states_valid = true;
        ap.num_states = *ns;
    }
    if (bp && l2 == 4) {
        ap.base_pstate_valid = true;
        ap.base_pstate = *bp;
    }
    if (ck && l3 == 4) {
        ap.aic_clks_valid = true;
        ap.aic_clks = *ck;
    }
    if (ms && l4 == 4) {
        ap.sample_ms_valid = true;
        ap.sample_ms = *ms;
    }
    for (unsigned i = 0; i < 3; i++) { /* bit 0x200000: idle power-off delays, ADT value or the kext default (the core applies the <= 1000 rule) */
        u32 li = 0;
        const u32 *p = adt_getprop(blob, sgx, pn[i], &li);

        if (p && li == 4) {
            ap.idle_valid[i] = true;
            ap.idle_ms[i] = *p;
        }
    }
    *apout = ap;
}
