/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "devtopo.h"
#include <string.h>

void dl_topo_init(struct dl_topology *t)
{
    if (t)
        memset(t, 0, sizeof(*t));
}

int dl_topo_add(struct dl_topology *t, u32 reg)
{
    u32 cl = reg >> 8, co = reg & 0xff;

    if (!t)
        return DL_E_ARG;
    if (cl >= DL_MAX_CLUSTERS || co >= DL_MAX_CORES || t->cpu_count >= DL_MAX_CPUS)
        return DL_E_RANGE;
    if (t->seen[cl] & (1u << co))
        return DL_E_FORMAT;
    t->seen[cl] |= 1u << co;
    t->cpu_count++;
    t->cluster_cpus[cl]++;
    if (cl + 1 > t->cluster_count)
        t->cluster_count = cl + 1;
    if (co + 1 > t->max_cores_per_cluster)
        t->max_cores_per_cluster = co + 1;
    return DL_OK;
}

int dl_topo_finish(const struct dl_topology *t)
{
    u32 i;

    if (!t)
        return DL_E_ARG;
    if (!t->cpu_count)
        return DL_E_RANGE;
    for (i = 0; i < t->cluster_count; i++)
        if (!t->cluster_cpus[i])
            return DL_E_FORMAT;
    return DL_OK;
}
