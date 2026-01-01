/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The CPU topology accumulator, split from devlayout.c so that the handoff producer (edk2_handoff.c, built into the host FD tests too) can use it
 * without the ADT API. Pure: no globals, no heap. */
#ifndef DEVTOPO_H
#define DEVTOPO_H

#include "types.h"

#define DL_OK        0
#define DL_E_ARG     (-1) /* NULL argument */
#define DL_E_NOPROP  (-2) /* a node or property that is needed is missing */
#define DL_E_FORMAT  (-3) /* present, but not in a layout this code understands */
#define DL_E_RANGE   (-4) /* a value that is zero, wraps or lies outside what it must */

#define DL_MAX_CLUSTERS 8
#define DL_MAX_CORES    16
#define DL_MAX_CPUS     64

struct dl_topology {
    u32 cpu_count;
    u32 cluster_count;            /* highest cluster number + 1; every number below it has a cpu */
    u32 max_cores_per_cluster;    /* highest core number + 1 */
    u32 cluster_cpus[DL_MAX_CLUSTERS];
    u32 seen[DL_MAX_CLUSTERS];    /* bit per core, used by dl_topo_add */
};
/* Start a topology (all zero). */
void dl_topo_init(struct dl_topology *t);
/* Add one cpu by its /cpus/cpuN "reg": cluster = reg >> 8, core = reg & 0xff.
 * DL_E_RANGE (cluster or core beyond the bounds, or too many cpus), DL_E_FORMAT (the same cluster/core twice), DL_E_ARG. */
int dl_topo_add(struct dl_topology *t, u32 reg);
/* After the last cpu: DL_E_RANGE (no cpu), DL_E_FORMAT (a cluster number below the highest without a cpu: cluster IDs must be dense from 0). */
int dl_topo_finish(const struct dl_topology *t);

#endif
