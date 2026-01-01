/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The only hardware access of the CPU speed report: one 64-bit READ of each cluster's PSC word under the main core's exception guard,
 * before the guest starts. Read-only by construction: no write64, no p-state is changed here. A fault, a chip other than T6050, or an
 * ADT whose cpm-impl-reg does not sit 0x20000 above the PSC block leaves the cluster's valid bit clear and the speed unknown.
 * Shim reason: none (a read of what iBoot left). The reading is the speed at launch (SMBIOS Current Speed is defined as the speed
 * at boot); a frequency stream that changes p-states before the handoff is built changes it, and the same record follows. */
#include "cpuspeed_hw.h"
#include "adt.h"
#include "cpuspeed.h"
#include "exception.h"
#include "utils.h"

/* One guarded 64-bit load; false when it faulted (the guard skipped it and counted it in exc_count). */
static bool guarded_read64(u64 pa, u64 *val)
{
    enum exc_guard_t saved = exc_guard;
    int before = exc_count;
    u64 v;

    exc_guard = GUARD_SKIP | GUARD_SILENT;
    v = read64(pa);
    sysop("dsb sy");
    sysop("isb");
    exc_guard = saved;
    if (exc_count != before)
        return false;
    *val = v;
    return true;
}

/* The ADT cpm-impl-reg of the first core whose cluster-id is cluster, 0 when none. */
static u64 cluster_cpm_reg(u32 cluster)
{
    for (u32 cpu = 0; cpu < 18; cpu++) {
        char path[24];
        u32 len;
        int node, i = 0;
        const u32 *id;
        const u32 *cpm;

        path[i++] = '/'; path[i++] = 'c'; path[i++] = 'p'; path[i++] = 'u'; path[i++] = 's'; path[i++] = '/';
        path[i++] = 'c'; path[i++] = 'p'; path[i++] = 'u';
        if (cpu >= 10)
            path[i++] = '0' + cpu / 10;
        path[i++] = '0' + cpu % 10;
        path[i] = 0;
        node = adt_path_offset(adt, path);
        if (node < 0)
            return 0;
        id = adt_getprop(adt, node, "cluster-id", &len);
        if (!id || len != 4 || *id != cluster)
            continue;
        cpm = adt_getprop(adt, node, "cpm-impl-reg", &len);
        return (cpm && len >= 8) ? ((u64)cpm[0] | ((u64)cpm[1] << 32)) : 0;
    }
    return 0;
}

void cpuspeed_hw_read(u64 psc[CPUSPEED_HW_CLUSTERS], u32 *valid)
{
    *valid = 0;
    for (u32 c = 0; c < CPUSPEED_HW_CLUSTERS; c++) {
        u64 pa = cpuspeed_psc_pa(chip_id, c, cluster_cpm_reg(c));

        psc[c] = 0;
        if (pa && guarded_read64(pa, &psc[c]))
            *valid |= 1U << c;
    }
}
