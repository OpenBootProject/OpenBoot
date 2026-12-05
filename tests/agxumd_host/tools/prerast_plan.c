// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GG6G2: prints the prerast plan (agx_prerast_plan_make of win/gpu/agxumd/agxumd_prerast.c) of a draw as `key value` lines, for the interpreter's end-to-end test of a GS draw
 * (tools/agx3c/tests/test_gg6g2.py runs the kernels at the planner's offsets).  Usage: prerast_plan key=value ... with the fields of agx_prerast_in (shape, topology, count, instances,
 * vs_nout, gs_nout, gs_maxvert, gs_instances, gs_out_topo, gs_nrs, gs_dynamic, so; GG6T2: hs_ncp_out, ds_nout, hs_stride, ts_domain, ts_points) and, for a tessellation plan,
 * nidx= / npts= (the totals of chain 1: agx_prerast_tess_chain2 runs before the plan is printed). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agxumd_prerast.h"

int main(int argc, char **argv)
{
    agx_prerast_in in;
    agx_prerast_plan p;
    int i, chain2 = 0;
    uint32_t nidx = 0, npts = 0;

    memset(&in, 0, sizeof in);
    in.index_bytes = 4;
    for (i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        uint32_t v;

        if (!eq)
            return 2;
        *eq = 0;
        v = (uint32_t)strtoul(eq + 1, NULL, 0);
#define F(n) if (!strcmp(argv[i], #n)) { in.n = v; continue; }
        F(shape) F(topology) F(count) F(instances) F(vs_nout) F(gs_nout) F(gs_maxvert) F(gs_instances) F(gs_out_topo) F(gs_nrs) F(gs_dynamic) F(so)
        F(hs_ncp_out) F(ds_nout) F(hs_stride) F(ts_domain) F(ts_points)
#undef F
        if (!strcmp(argv[i], "nidx")) { nidx = v; chain2 = 1; continue; }
        if (!strcmp(argv[i], "npts")) { npts = v; chain2 = 1; continue; }
        return 2;
    }
    if (agx_prerast_plan_make(&in, &p)) {
        printf("why %s\n", p.why);
        return 1;
    }
    if (chain2 && agx_prerast_tess_chain2(&p, nidx, npts, in.ds_nout)) {
        printf("why %s\n", p.why);
        return 1;
    }
    for (i = 0; i < (int)p.nlaunch; i++)
        printf("launch %s %u %u %u %llu\n", agx_prerast_kernel_name(p.l[i].kernel), p.l[i].groups, p.l[i].base, p.l[i].threads, (unsigned long long)p.l[i].param_off);
    printf("vsout_off %llu\ngsout_off %llu\nib_off %llu\ncounts_off %llu\nresult_off %llu\nbytes %llu\n", (unsigned long long)p.vsout_off, (unsigned long long)p.gsout_off,
           (unsigned long long)p.ib_off, (unsigned long long)p.counts_off, (unsigned long long)p.result_off, (unsigned long long)p.bytes);
    printf("gs_threads %u\ngs_win %u\ngs_maxv %u\nfinal_topology %u\nfinal_indexed %u\nfinal_count %u\nfinal_nout %u\nfinal_stride %u\nfinal_vb_off %llu\n", p.gs_threads, p.gs_win, p.gs_maxv,
           p.final_topology, p.final_indexed, p.final_count, p.final_nout, p.final_stride, (unsigned long long)p.final_vb_off);
    printf("ts_patches %u\nts2_pts_off %llu\nts2_ib_off %llu\nts2_ds_off %llu\nts2_gscnt_off %llu\nts2_result_off %llu\nts2_gsout_off %llu\nts2_gsib_off %llu\nts2_bytes %llu\n", p.ts_patches,
           (unsigned long long)p.ts2_pts_off, (unsigned long long)p.ts2_ib_off, (unsigned long long)p.ts2_ds_off, (unsigned long long)p.ts2_gscnt_off, (unsigned long long)p.ts2_result_off,
           (unsigned long long)p.ts2_gsout_off, (unsigned long long)p.ts2_gsib_off, (unsigned long long)p.ts2_bytes);
    return 0;
}
