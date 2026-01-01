// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* devtopo.c: the CPU topology accumulator that edk2_handoff.c (vector and cluster count) and dl_cpu_topology share. */
#include <string.h>
#include "dbg_test.h"
#include "devtopo.h"

TEST(m5_pro_regs_give_18_cpus_in_3_clusters) {
    struct dl_topology t;
    u32 cl, co;

    dl_topo_init(&t);
    for (cl = 0; cl < 3; cl++)
        for (co = 0; co < 6; co++)
            CHECK_EQ(dl_topo_add(&t, cl << 8 | co), DL_OK);
    CHECK_EQ(dl_topo_finish(&t), DL_OK);
    CHECK_EQ(t.cpu_count, 18);
    CHECK_EQ(t.cluster_count, 3); /* the old produce_aic constant */
    CHECK_EQ(t.max_cores_per_cluster, 6);
}

TEST(a_smaller_and_a_bigger_topology_are_derived) {
    struct dl_topology t;

    dl_topo_init(&t);
    CHECK_EQ(dl_topo_add(&t, 0x000), DL_OK);
    CHECK_EQ(dl_topo_add(&t, 0x001), DL_OK);
    CHECK_EQ(dl_topo_add(&t, 0x100), DL_OK);
    CHECK_EQ(dl_topo_finish(&t), DL_OK);
    CHECK_EQ(t.cpu_count, 3);
    CHECK_EQ(t.cluster_count, 2);
}

TEST(bad_input_is_refused) {
    struct dl_topology t;

    CHECK_EQ(dl_topo_add(NULL, 0), DL_E_ARG);
    CHECK_EQ(dl_topo_finish(NULL), DL_E_ARG);
    dl_topo_init(&t);
    CHECK_EQ(dl_topo_finish(&t), DL_E_RANGE);          /* no cpu */
    CHECK_EQ(dl_topo_add(&t, DL_MAX_CLUSTERS << 8), DL_E_RANGE);
    CHECK_EQ(dl_topo_add(&t, DL_MAX_CORES), DL_E_RANGE);
    CHECK_EQ(dl_topo_add(&t, 0x100), DL_OK);
    CHECK_EQ(dl_topo_add(&t, 0x100), DL_E_FORMAT);     /* the same cpu twice */
    CHECK_EQ(dl_topo_finish(&t), DL_E_FORMAT);         /* cluster 1 without cluster 0 */
}
