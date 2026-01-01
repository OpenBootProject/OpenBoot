// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* test_prerast.c - GG6SPEC 8 GG6F: the prerast planner and heap (agxumd_prerast.c) for 12 draw shapes: kernel list, grids, sizes, slot tables, the final draw. */
#include <string.h>
#include "agx_test.h"
#include "agxumd_prerast.h"

static agx_prerast_in base_in(uint32_t shape, uint32_t topo, uint32_t count)
{
    agx_prerast_in in;

    memset(&in, 0, sizeof in);
    in.shape = shape;
    in.topology = topo;
    in.count = count;
    in.instances = 1;
    in.vs_nout = 2;
    return in;
}

static agx_prerast_in gs_in(uint32_t topo, uint32_t count, uint32_t out_topo, uint32_t maxvert)
{
    agx_prerast_in in = base_in(AGX_PR_VS_GS, topo, count);

    in.gs_nout = 3;
    in.gs_maxvert = maxvert;
    in.gs_out_topo = out_topo;
    return in;
}

TEST(prerast_vs_so_point_list)            /* shape 1: VS + SO, the app's draw follows */
{
    agx_prerast_in in = base_in(AGX_PR_VS_SO, 1, 100);
    agx_prerast_plan p;

    CHECK_EQ(agx_prerast_plan_make(&in, &p), 0);
    CHECK_EQ(p.nlaunch, 1);                                     /* GG6S: no so_advance (static counts are the CPU's) */
    CHECK_EQ(p.l[0].kernel, AGX_PRK_VS_CS);
    CHECK_EQ(p.l[0].groups, 2);
    CHECK_EQ(p.l[0].threads, 100);
    CHECK_EQ(p.l[0].nslot, 3);
    CHECK_EQ(p.l[0].slot[0], AGX_PRS_HEAP);
    CHECK_EQ(p.l[0].slot[1], AGX_PRS_VB0);
    CHECK_EQ(p.l[0].slot[2], AGX_PRS_NONE);
    CHECK(p.final_app_vs);
    CHECK_EQ(p.final_count, 100);
    CHECK_EQ(p.final_topology, 1);
    CHECK_EQ(p.vsout_bytes, 100u * 16u * in.vs_nout);            /* the records the SO stores read back */
}

TEST(prerast_vs_so_indexed_with_base_vertex_and_cbs)   /* shape 2 */
{
    agx_prerast_in in = base_in(AGX_PR_VS_SO, 4, 36);
    agx_prerast_plan p;

    in.indexed = 1; in.index_bytes = 2; in.base_vertex = -5; in.first = 6; in.vs_ncb = 2;
    CHECK_EQ(agx_prerast_plan_make(&in, &p), 0);
    CHECK_EQ(p.l[0].nslot, 5);
    CHECK_EQ(p.l[0].slot[2], AGX_PRS_IB);
    CHECK_EQ(p.l[0].slot[3], AGX_PRS_CB0);
    CHECK_EQ(p.l[0].slot[4], AGX_PRS_CB0 + 1);
    CHECK(p.final_indexed);
    in.vs_ncb = 6;                                        /* 3 + 6 slots > 8 */
    CHECK_EQ(agx_prerast_plan_make(&in, &p), -1);
    CHECK(p.why != NULL);
}

TEST(prerast_gs_point_list_to_triangle_strip)           /* shape 3: Wine geometry_shader's form (a strip of 4 per point) */
{
    agx_prerast_in in = gs_in(1, 7, 3, 4);
    agx_prerast_plan p;

    CHECK_EQ(agx_prerast_plan_make(&in, &p), 0);
    CHECK_EQ(p.nlaunch, 2);
    CHECK_EQ(p.l[0].kernel, AGX_PRK_VS_CS);
    CHECK_EQ(p.l[1].kernel, AGX_PRK_GS_CS);
    CHECK_EQ(p.l[1].threads, 7);
    CHECK_EQ(p.vsout_bytes, 7u * 2u * 16u);
    CHECK_EQ(p.gsout_bytes, 64u * 4u * 3u * 16u);          /* GG6G: areas for whole groups (threads past the count write the spare tail) */
    CHECK_EQ(agx_prerast_gs_index_window(3, 4), 5);       /* 4 + 4 / 3 (Mesa calculate_max_indices) */
    CHECK_EQ(p.ib_bytes, 64u * 5u * 4u);
    CHECK_EQ(p.bytes, p.counts_off + 1280u);              /* GG6G2: the counters (64 * 16 + 128, 256-aligned) end the area: no per-thread state area (the GS state is in registers) */
    CHECK_EQ(p.gs_win, 5); CHECK_EQ(p.gs_maxv, 4); CHECK_EQ(p.gs_threads, 7);
    CHECK_EQ(p.final_count, 35);
    CHECK_EQ(p.final_topology, 5);
    CHECK(p.final_indexed);
    CHECK_EQ(p.final_stride, 48);
    CHECK_EQ(p.final_vb_off, p.gsout_off);
    CHECK_EQ(p.vsout_off % 256u, 0);
    CHECK_EQ(p.ib_off % 256u, 0);
}

TEST(prerast_gs_line_list_and_line_strip_inputs)        /* shapes 4, 5 */
{
    agx_prerast_in in = gs_in(2, 10, 2, 2);
    agx_prerast_plan p;

    CHECK_EQ(agx_prerast_plan_make(&in, &p), 0);
    CHECK_EQ(p.l[1].threads, 5);
    CHECK_EQ(p.final_topology, 3);
    in = gs_in(3, 10, 2, 2);
    CHECK_EQ(agx_prerast_plan_make(&in, &p), 0);
    CHECK_EQ(p.l[1].threads, 9);
}

TEST(prerast_gs_triangle_list_and_strip_inputs)         /* shapes 6, 7 */
{
    agx_prerast_in in = gs_in(4, 12, 3, 3);
    agx_prerast_plan p;

    CHECK_EQ(agx_prerast_plan_make(&in, &p), 0);
    CHECK_EQ(p.l[1].threads, 4);
    in = gs_in(5, 12, 3, 3);
    CHECK_EQ(agx_prerast_plan_make(&in, &p), 0);
    CHECK_EQ(p.l[1].threads, 10);
}

TEST(prerast_gs_adjacency_inputs)                       /* shape 8 */
{
    CHECK_EQ(agx_prerast_prims(10, 8), 2);
    CHECK_EQ(agx_prerast_prims(11, 6), 3);
    CHECK_EQ(agx_prerast_prims(12, 12), 2);
    CHECK_EQ(agx_prerast_prims(13, 10), 3);
    CHECK_EQ(agx_prerast_prims(33, 9), 9);
    CHECK_EQ(agx_prerast_prims(35, 9), 3);
}

TEST(prerast_gs_instanced_draw_and_gs_instances)        /* shape 9 */
{
    agx_prerast_in in = gs_in(4, 6, 3, 3);
    agx_prerast_plan p;

    in.instances = 3; in.gs_instances = 2;
    CHECK_EQ(agx_prerast_plan_make(&in, &p), 0);
    CHECK_EQ(p.l[0].threads, 18);
    CHECK_EQ(p.l[1].threads, 2u * 3u);                     /* GG6G: [instance(n)] is a loop inside the thread (Mesa lower_gs_instancing) */
    CHECK_EQ(p.gs_maxv, 6);
    CHECK_EQ(p.final_instances, 1);
    CHECK_EQ(p.final_count, 6u * agx_prerast_gs_index_window(3, 6));
}

TEST(prerast_gs_with_so_adds_count_prefix_pre_gs)       /* shape 10 */
{
    agx_prerast_in in = gs_in(1, 64, 1, 1);
    agx_prerast_plan p;

    in.so = 1;
    CHECK_EQ(agx_prerast_plan_make(&in, &p), 0);
    CHECK_EQ(p.nlaunch, 2);                                 /* GG6G: static counts need no chain */
    in.gs_dynamic = 1;
    CHECK_EQ(agx_prerast_plan_make(&in, &p), 0);
    CHECK_EQ(p.nlaunch, 5);
    CHECK_EQ(p.result_off, p.counts_off + p.counts_bytes - 64u);
    CHECK(p.result_off >= p.counts_off + 64u * 16u + 64u);
    CHECK_EQ(p.l[1].kernel, AGX_PRK_GS_COUNT);
    CHECK_EQ(p.l[2].kernel, AGX_PRK_PREFIX_SUM);
    CHECK_EQ(p.l[3].kernel, AGX_PRK_PRE_GS);
    CHECK_EQ(p.l[4].kernel, AGX_PRK_GS_CS);
    CHECK(p.counts_bytes > 0);
    in.gs_nout = 9;                                     /* GG6G2: an SO-only record may have more than 8 cells (the d11 layer refuses a rasterised one) */
    CHECK_EQ(agx_prerast_plan_make(&in, &p), 0);
    in.gs_nout = 33;
    CHECK_EQ(agx_prerast_plan_make(&in, &p), -1);
}

TEST(prerast_hs_split_plan)                             /* HSSPLIT: the hull shader as hs_ncp_out control-point launches + one patch-constant launch, in order, the rest of the chain unchanged */
{
    agx_prerast_in in = base_in(AGX_PR_VS_TESS, 36, 8);
    agx_prerast_plan p, q;
    uint32_t i;

    in.hs_ncp_out = 4; in.ds_nout = 2; in.hs_stride = 160; in.ts_domain = 1;
    CHECK_EQ(agx_prerast_plan_make(&in, &q), 0);
    in.hs_split = 5;
    CHECK_EQ(agx_prerast_plan_make(&in, &p), 0);
    CHECK_EQ(p.nlaunch, q.nlaunch + 4);
    CHECK_EQ(p.l[0].kernel, AGX_PRK_VS_CS);
    for (i = 1; i <= 5; i++) {
        CHECK_EQ(p.l[i].kernel, AGX_PRK_HS_CS);
        CHECK_EQ(p.l[i].chain, 1);
        CHECK_EQ(p.l[i].threads, 2);
        CHECK_EQ(p.l[i].groups, 2);                      /* one group per patch for every part */
        CHECK_EQ(p.l[i].sub, i == 5 ? 0xffffu : i);      /* control points 0..3 (sub 1..4), then the patch constants */
    }
    CHECK_EQ(p.l[6].kernel, AGX_PRK_TESS_COUNT);
    CHECK_EQ(p.l[7].kernel, AGX_PRK_PREFIX_SUM);
    CHECK_EQ(q.l[1].sub, 0);                             /* unsplit: one launch, sub 0 */
    CHECK_EQ(p.gsout_bytes, q.gsout_bytes);              /* the heap layout is the same */
    CHECK_EQ(p.counts_bytes, q.counts_bytes);
    in.hs_split = 4;                                     /* must be hs_ncp_out + 1 */
    CHECK_EQ(agx_prerast_plan_make(&in, &p), -1);
    in.hs_ncp_out = 32; in.hs_split = 33; in.ds_nout = 2; in.hs_stride = 4096;   /* 16 SubD11-like control points fit the plan; 32 + the rest as well */
    CHECK_EQ(agx_prerast_plan_make(&in, &p), 0);
    CHECK_EQ(p.nlaunch, q.nlaunch + 32);
}

TEST(prerast_tessellation_two_chains)                   /* shape 11: VS + HS + DS on a 4-point patch list (GG6T: one HS group per patch, the second area after the CPU read) */
{
    agx_prerast_in in = base_in(AGX_PR_VS_TESS, 36, 8);
    agx_prerast_plan p;
    uint32_t i, chain2 = 0;

    in.hs_ncp_out = 4; in.ds_nout = 2; in.hs_stride = 160; in.ts_domain = 1;
    CHECK_EQ(agx_prerast_plan_make(&in, &p), 0);
    CHECK(p.cpu_read);
    CHECK_EQ(p.ts_patches, 2);
    CHECK_EQ(p.l[1].kernel, AGX_PRK_HS_CS);
    CHECK_EQ(p.l[1].threads, 2);
    CHECK_EQ(p.l[1].groups, 2);                          /* groups = patches (hs_ncp_out threads each) */
    CHECK_EQ(p.l[2].kernel, AGX_PRK_TESS_COUNT);
    CHECK_EQ(p.l[2].threads, 2);
    CHECK_EQ(p.l[3].kernel, AGX_PRK_PREFIX_SUM);
    CHECK_EQ(p.gsout_bytes, 320);                        /* the HS outputs */
    CHECK_EQ(p.counts_bytes, 2 * 16 + 64);
    CHECK_EQ(p.final_topology, 4);
    for (i = 0; i < p.nlaunch; i++)
        if (p.l[i].chain == 2)
            chain2++;
    CHECK_EQ(chain2, 3);                                 /* the quad domain: tess_emit, tess_emit2 (points, indices; GEO2), ds_cs */
    CHECK_EQ(p.l[4].kernel, AGX_PRK_TESS_EMIT);
    CHECK_EQ(p.l[4].groups, 1);
    CHECK_EQ(p.l[5].kernel, AGX_PRK_TESS_EMIT2);
    CHECK_EQ(p.l[5].groups, 1);
    CHECK_EQ(p.l[6].kernel, AGX_PRK_DS_CS);
    CHECK_EQ(p.l[6].groups, 0);                          /* sized by agx_prerast_tess_chain2 */
    CHECK_EQ(agx_prerast_tess_chain2(&p, 48, 18, 2), 0);   /* e.g. two 2x2 quads: 2 x 24 indices, 2 x 9 points */
    CHECK_EQ(p.l[6].threads, 18);
    CHECK_EQ(p.l[6].groups, 1);
    CHECK_EQ(p.final_count, 48);
    CHECK_EQ(p.ts2_pts_off, 0);
    CHECK_EQ(p.ts2_ib_off, 512);                         /* 18 x 16 bytes, 256-aligned */
    CHECK_EQ(p.ts2_ds_off, 512 + 256);
    CHECK_EQ(p.ts2_bytes, 512 + 256 + 64 * 16 * 2);      /* DS records for whole groups */
    in.ts_points = 1;
    CHECK_EQ(agx_prerast_plan_make(&in, &p), 0);
    CHECK_EQ(p.final_topology, 1);
    in.ts_points = 0; in.ts_domain = 2;
    CHECK_EQ(agx_prerast_plan_make(&in, &p), 0);
    CHECK_EQ(p.final_topology, 2);
    in.hs_stride = 0;
    CHECK_EQ(agx_prerast_plan_make(&in, &p), -1);
    in.hs_stride = 160; in.topology = 4;
    CHECK_EQ(agx_prerast_plan_make(&in, &p), -1);
}

/* GG6T2: VS + HS + DS + GS (+ SO): chain 1 as VS_TESS; chain 2 = tess_emit, ds_cs over the INDICES (records = a plain triangle list), then the GS chain over them, every chain-2 grid and
 * the GS areas sized by agx_prerast_tess_chain2; the final draw is the GS's strips */
TEST(prerast_tessellation_into_a_geometry_shader)
{
    agx_prerast_in in = base_in(AGX_PR_VS_TESS_GS, 36, 4);
    agx_prerast_plan p;
    static const uint32_t kst[] = {AGX_PRK_VS_CS, AGX_PRK_HS_CS, AGX_PRK_TESS_COUNT, AGX_PRK_PREFIX_SUM, AGX_PRK_TESS_EMIT, AGX_PRK_DS_CS, AGX_PRK_GS_CS};
    static const uint32_t kdy[] = {AGX_PRK_VS_CS, AGX_PRK_HS_CS, AGX_PRK_TESS_COUNT, AGX_PRK_PREFIX_SUM, AGX_PRK_TESS_EMIT, AGX_PRK_DS_CS, AGX_PRK_GS_COUNT, AGX_PRK_PREFIX_SUM,
                                   AGX_PRK_PRE_GS, AGX_PRK_GS_CS};
    uint32_t i;

    in.hs_ncp_out = 4; in.ds_nout = 2; in.hs_stride = 160; in.ts_domain = 0;
    in.gs_nout = 2; in.gs_maxvert = 3; in.gs_out_topo = 3; in.gs_nrs = 1; in.so = 1;     /* Wine quad_tessellation's passthrough triangle GS with SO */
    CHECK_EQ(agx_prerast_plan_make(&in, &p), 0);
    CHECK_EQ(p.nlaunch, 7);
    for (i = 0; i < 7; i++) {
        CHECK_EQ(p.l[i].kernel, kst[i]);
        CHECK_EQ(p.l[i].chain, i < 4 ? 1u : 2u);
    }
    CHECK(p.cpu_read && p.ts_gs);
    CHECK_EQ(p.ts_gs_topo, 4);
    CHECK_EQ(p.l[6].groups, 0);
    CHECK_EQ(p.gs_maxv, 3);
    CHECK_EQ(p.gs_win, 4);
    CHECK_EQ(p.final_topology, 5);
    CHECK_EQ(p.final_nout, 2);
    CHECK_EQ(agx_prerast_tess_chain2(&p, 6, 4, 2), 0);   /* factors 1: 2 triangles, 4 points */
    CHECK_EQ(p.l[5].threads, 6);                         /* a DS thread per index */
    CHECK_EQ(p.l[5].groups, 1);
    CHECK_EQ(p.l[6].threads, 2);
    CHECK_EQ(p.l[6].groups, 1);
    CHECK_EQ(p.gs_threads, 2);
    CHECK_EQ(p.final_count, 8);                          /* 2 windows of 3 vertices + a restart */
    CHECK_EQ(p.ts2_ib_off, 256);
    CHECK_EQ(p.ts2_ds_off, 512);
    CHECK_EQ(p.ts2_gscnt_off, 512 + 64 * 16 * 2);
    CHECK_EQ(p.ts2_result_off, p.ts2_gscnt_off + 64 * 16 + 64);
    CHECK_EQ(p.ts2_gsout_off, p.ts2_gscnt_off + 64 * 16 + 256);
    CHECK_EQ(p.ts2_gsib_off, p.ts2_gsout_off + 64 * 3 * 16 * 2);
    CHECK_EQ(p.ts2_bytes, p.ts2_gsib_off + 64 * 4 * 4);
    /* data-dependent SO: gs_count, prefix_sum (its second launch: 64 threads), pre_gs in chain 2 */
    in.gs_dynamic = 1;
    CHECK_EQ(agx_prerast_plan_make(&in, &p), 0);
    CHECK_EQ(p.nlaunch, 10);
    for (i = 0; i < 10; i++)
        CHECK_EQ(p.l[i].kernel, kdy[i]);
    CHECK_EQ(agx_prerast_tess_chain2(&p, 6 * 300, 4 * 300, 2), 0);
    CHECK_EQ(p.l[6].threads, 600); CHECK_EQ(p.l[6].groups, 10);
    CHECK_EQ(p.l[7].threads, 64); CHECK_EQ(p.l[7].groups, 1);
    CHECK_EQ(p.l[8].threads, 1); CHECK_EQ(p.l[8].groups, 1);
    CHECK_EQ(p.l[9].threads, 600); CHECK_EQ(p.l[9].groups, 10);
    CHECK_EQ(p.l[3].threads, 64); CHECK_EQ(p.l[3].groups, 1);   /* chain 1's prefix_sum is untouched */
    /* refusals: DS records of 9..32 cells are fine before a GS (only the final record has the passthrough limit), a GS shape without its declarations is not */
    in.ds_nout = 20;
    CHECK_EQ(agx_prerast_plan_make(&in, &p), 0);
    in.ds_nout = 33;
    CHECK_EQ(agx_prerast_plan_make(&in, &p), -1);
    in.ds_nout = 2; in.gs_maxvert = 0;
    CHECK_EQ(agx_prerast_plan_make(&in, &p), -1);
    in.gs_maxvert = 600; in.gs_instances = 2;
    CHECK_EQ(agx_prerast_plan_make(&in, &p), -1);
    /* the tessellator's list topologies */
    CHECK_EQ(agx_prerast_tess_topology(0, 0), 4); CHECK_EQ(agx_prerast_tess_topology(2, 0), 2); CHECK_EQ(agx_prerast_tess_topology(1, 1), 1);
}

TEST(prerast_grid_above_65535_groups_is_split)          /* shape 12 */
{
    agx_prerast_in in = base_in(AGX_PR_VS_SO, 1, 5000000);
    agx_prerast_plan p;
    const uint32_t per = AGX_PR_MAX_GROUPS * AGX_PR_LOCAL;

    CHECK_EQ(agx_prerast_plan_make(&in, &p), 0);
    CHECK_EQ(p.nlaunch, 2);
    CHECK_EQ(p.l[0].groups, AGX_PR_MAX_GROUPS);
    CHECK_EQ(p.l[0].base, 0);
    CHECK_EQ(p.l[1].base, per);
    CHECK_EQ(p.l[1].threads, 5000000u - per);
    CHECK_EQ(p.l[1].groups, (5000000u - per + 63u) / 64u);
    CHECK_EQ(p.l[1].param_off, AGX_PR_PARAM_BYTES);
}

TEST(prerast_heap_grows_by_doubling_and_refuses_past_256_mib)
{
    agx_prerast_heap h;

    memset(&h, 0, sizeof h);
    CHECK_EQ(agx_prerast_heap_size_for(&h, 1000), AGX_PR_HEAP_MIN);
    CHECK_EQ(agx_prerast_heap_size_for(&h, 40ull << 20), 64ull << 20);
    CHECK_EQ(agx_prerast_heap_size_for(&h, 300ull << 20), 0);
    h.size = AGX_PR_HEAP_MIN;
    CHECK_EQ(agx_prerast_heap_take(&h, 100), 0);
    CHECK_EQ(agx_prerast_heap_take(&h, 300), 256);
    CHECK_EQ(h.used, 768);
    CHECK_EQ(agx_prerast_heap_take(&h, AGX_PR_HEAP_MIN), ~0ull);
    CHECK_EQ(h.refusals, 1);
    agx_prerast_heap_reset(&h);
    CHECK_EQ(h.used, 0);
}

/* ---------------- GG6S: the SO declaration parse (every declaration of Wine 11.0's d3d11 stream-output tests, as the runtime hands them to the DDI) ---------------- */
/* the runtime resolves {Stream, SemanticName, SemanticIndex, StartComponent, ComponentCount, OutputSlot} to {stream, slot, register, mask}; a NULL semantic is a gap (register 0xffffffff, mask = count from x) */
#define GAP 0xffffffffu
TEST(so_parse_wine_stream_output_vs)                    /* test_stream_output_vs: all_so_decl / position_so_decl / position2_so_decl; registers POSITION 0, COLOR0 1, COLOR1 2 */
{
    static const agx_prerast_so_in all[] = {{0, 0, 0, 0xf}, {0, 0, 1, 0x7}, {0, 0, 2, 0x3}}, pos[] = {{0, 0, 0, 0xf}}, pos2[] = {{0, 0, 0, 0x3}};
    agx_d11_so_decl d;
    const char *why;

    CHECK_EQ(agx_prerast_so_parse(all, 3, NULL, 0, AGX_D11_SO_NO_RAST, &d, &why), 0);
    CHECK_EQ(d.nent, 3);
    CHECK_EQ(d.ent[1].reg, 1); CHECK_EQ(d.ent[1].ncomp, 3); CHECK_EQ(d.ent[1].off, 16);
    CHECK_EQ(d.ent[2].ncomp, 2); CHECK_EQ(d.ent[2].off, 28);
    CHECK_EQ(d.stride[0], 36);                           /* no strides given: the packed size */
    CHECK_EQ(d.rast_stream, AGX_D11_SO_NO_RAST);
    CHECK_EQ(agx_prerast_so_parse(pos, 1, NULL, 0, AGX_D11_SO_NO_RAST, &d, &why), 0);
    CHECK_EQ(d.stride[0], 16);
    CHECK_EQ(agx_prerast_so_parse(pos2, 1, NULL, 0, AGX_D11_SO_NO_RAST, &d, &why), 0);
    CHECK_EQ(d.stride[0], 8); CHECK_EQ(d.ent[0].comp0, 0); CHECK_EQ(d.ent[0].ncomp, 2);
}

TEST(so_parse_wine_vertex_id_index_buffer_offset_so_statistics)
{
    static const agx_prerast_so_in vid[] = {{0, 0, 0, 0xf}};                    /* test_vertex_id: OUTPUT, stride 16, rasterised stream 0 */
    static const agx_prerast_so_in ibo[] = {{0, 0, 0, 0xf}, {0, 0, 1, 0xf}};    /* test_index_buffer_offset: SV_Position, COLOR (stride 32) */
    static const agx_prerast_so_in sos[] = {{0, 0, 0, 0xf}};                    /* test_so_statistics_query: SV_Position of stream 0 */
    static const uint32_t s16 = 16, s32 = 32;
    agx_d11_so_decl d;
    const char *why;

    CHECK_EQ(agx_prerast_so_parse(vid, 1, &s16, 1, 0, &d, &why), 0);
    CHECK_EQ(d.stride[0], 16); CHECK_EQ(d.rast_stream, 0);
    CHECK_EQ(agx_prerast_so_parse(ibo, 2, &s32, 1, 0, &d, &why), 0);
    CHECK_EQ(d.ent[1].off, 16); CHECK_EQ(d.stride[0], 32);
    CHECK_EQ(agx_prerast_so_parse(sos, 1, NULL, 0, AGX_D11_SO_NO_RAST, &d, &why), 0);
}

TEST(so_parse_wine_stream_output_gaps_slots_streams)    /* test_stream_output / fl10_stream_output_desc / stream_output_components / stream_output_resume shapes */
{
    /* {0,"SV_POSITION",0,0,4,0}, {0,"COLOR",0,0,3,0}, {0,"TEXCOORD",0,0,2,0}: registers 0 / 1 / 2 */
    static const agx_prerast_so_in basic[] = {{0, 0, 0, 0xf}, {0, 0, 1, 0x7}, {0, 0, 2, 0x3}};
    /* a gap of 3 components, then COLOR.yzw (StartComponent 1), slot 1 TEXCOORD.x, stream 1 entries in slot 2, a gap of 1 in slot 2 */
    static const agx_prerast_so_in mixed[] = {{0, 0, GAP, 0x7}, {0, 0, 1, 0xe}, {0, 1, 2, 0x1}, {1, 2, 3, 0xf}, {1, 2, GAP, 0x1}, {1, 2, 4, 0x3}};
    static const agx_prerast_so_in noncontig[] = {{0, 0, 1, 0x5}}, badslot[] = {{0, 4, 1, 0xf}}, badstream[] = {{4, 0, 1, 0xf}};
    static const uint32_t strides[4] = {64, 8, 32, 0}, small[1] = {8};
    agx_d11_so_decl d;
    const char *why;

    CHECK_EQ(agx_prerast_so_parse(basic, 3, NULL, 0, 0, &d, &why), 0);
    CHECK_EQ(d.stride[0], 36);
    CHECK_EQ(agx_prerast_so_parse(mixed, 6, strides, 4, 1, &d, &why), 0);
    CHECK(d.ent[0].gap); CHECK_EQ(d.ent[0].ncomp, 3); CHECK_EQ(d.ent[0].off, 0);
    CHECK_EQ(d.ent[1].comp0, 1); CHECK_EQ(d.ent[1].ncomp, 3); CHECK_EQ(d.ent[1].off, 12);
    CHECK_EQ(d.ent[2].slot, 1); CHECK_EQ(d.ent[2].off, 0);
    CHECK_EQ(d.ent[3].stream, 1); CHECK_EQ(d.ent[3].slot, 2); CHECK_EQ(d.ent[3].off, 0);
    CHECK(d.ent[4].gap); CHECK_EQ(d.ent[4].off, 16);
    CHECK_EQ(d.ent[5].off, 20); CHECK_EQ(d.ent[5].ncomp, 2);
    CHECK_EQ(d.stride[1], 8); CHECK_EQ(d.stride[2], 32); CHECK_EQ(d.rast_stream, 1);
    CHECK_EQ(agx_prerast_so_parse(noncontig, 1, NULL, 0, 0, &d, &why), -1);
    CHECK_STR(why, "stream output: an entry's component mask is empty or not contiguous");
    CHECK_EQ(agx_prerast_so_parse(badslot, 1, NULL, 0, 0, &d, &why), -1);
    CHECK_EQ(agx_prerast_so_parse(badstream, 1, NULL, 0, 0, &d, &why), -1);
    CHECK_EQ(agx_prerast_so_parse(basic, 3, small, 1, 0, &d, &why), -1);   /* 36 bytes of entries in an 8-byte stride */
    CHECK_EQ(agx_prerast_so_parse(basic, 3, NULL, 0, 7, &d, &why), -1);
}

/* ---------------- GG6S: offsets, append, overflow of a static-count draw; DrawAuto ---------------- */
TEST(so_static_offsets_append_overflow)
{
    agx_prerast_so_buf b[4];
    agx_prerast_so_res r;

    memset(b, 0, sizeof b);
    b[0].used = b[0].bound = 1; b[0].size = 1024; b[0].stride = 16;
    CHECK_EQ(agx_prerast_so_static(1, 4, 1, b, &r), 0);                 /* 4 points: 64 bytes */
    CHECK_EQ(r.written, 4); CHECK_EQ(r.needed, 4); CHECK_EQ(r.off[0], 0); CHECK_EQ(r.filled[0], 64); CHECK_EQ(r.overflow, 0);
    b[0].filled = r.filled[0];                                          /* append: the next draw starts at 64 */
    CHECK_EQ(agx_prerast_so_static(5, 6, 2, b, &r), 0);                 /* triangle strip of 6: 4 triangles x 2 instances */
    CHECK_EQ(r.ppi, 4); CHECK_EQ(r.written, 8); CHECK_EQ(r.off[0], 64); CHECK_EQ(r.filled[0], 64 + 8 * 3 * 16);
    b[0].filled = 1000;                                                 /* 24 bytes left: one point fits, no line */
    CHECK_EQ(agx_prerast_so_static(2, 6, 1, b, &r), 0);
    CHECK_EQ(r.written, 0); CHECK_EQ(r.needed, 3); CHECK(r.overflow); CHECK_EQ(r.filled[0], 1000);
    /* two buffers: the smaller fit decides for both (D3D11: a primitive that does not fit in every buffer is written to none) */
    b[0].filled = 0; b[1].used = b[1].bound = 1; b[1].size = 100; b[1].stride = 12;
    CHECK_EQ(agx_prerast_so_static(4, 9, 1, b, &r), 0);                 /* 3 triangles; buffer 1 holds 100 / 36 = 2 */
    CHECK_EQ(r.written, 2); CHECK_EQ(r.needed, 3); CHECK(r.overflow); CHECK_EQ(r.filled[0], 96); CHECK_EQ(r.filled[1], 72);
    b[1].bound = 0;                                                     /* an unbound slot does not limit */
    CHECK_EQ(agx_prerast_so_static(4, 9, 1, b, &r), 0);
    CHECK_EQ(r.written, 3);
    CHECK_EQ(agx_prerast_so_static(10, 9, 1, b, &r), -1);               /* adjacency without a GS */
    CHECK_EQ(agx_prerast_so_static(3, 1, 1, b, &r), 0);                 /* a line strip of 1 vertex: nothing */
    CHECK_EQ(r.needed, 0);
}

TEST(so_drawauto_count)
{
    CHECK_EQ(agx_prerast_drawauto_count(160, 0, 16), 10);
    CHECK_EQ(agx_prerast_drawauto_count(160, 32, 16), 8);
    CHECK_EQ(agx_prerast_drawauto_count(36 * 4, 0, 36), 4);
    CHECK_EQ(agx_prerast_drawauto_count(160, 200, 16), 0);              /* negative */
    CHECK_EQ(agx_prerast_drawauto_count(160, 0, 0), 0);
    CHECK_EQ(agx_prerast_drawauto_count(170, 0, 16), 10);               /* a partial vertex is not drawn */
}

/* GG6G: the declarations of Wine's GS programs (tokenised SM4 / SM5, as the runtime hands them to CreateGeometryShader) */
TEST(prerast_gs_parse_declarations)
{
    /* vs_4_0-style header of a gs_4_0 program: dcl_inputprimitive point, dcl_outputtopology trianglestrip, dcl_maxout 4 */
    static const uint32_t gs1[] = {0x00020040u, 7u, 0x0100085du, 0x0100285cu, 0x0200005eu, 4u, 0x0100003eu};
    static const uint32_t gs5[] = {0x00020050u, 11u, 0x0100385du, 0x0100085cu, 0x020000ceu, 2u, 0x0200005eu, 3u, 0x0300008fu, 0x00110000u, 1u};
    static const uint32_t vs[] = {0x00010040u, 2u};
    agx_prerast_gs_info gi;

    CHECK_EQ(agx_prerast_gs_parse(gs1, sizeof gs1, &gi), 0);
    CHECK_EQ(gi.in_verts, 1); CHECK_EQ(gi.out_topo, 3); CHECK_EQ(gi.maxvert, 4); CHECK_EQ(gi.instances, 1); CHECK_EQ(gi.streams, 1);
    CHECK_EQ(agx_prerast_gs_parse(gs5, sizeof gs5, &gi), 0);
    CHECK_EQ(gi.in_verts, 6); CHECK_EQ(gi.out_topo, 1); CHECK_EQ(gi.maxvert, 3); CHECK_EQ(gi.instances, 2); CHECK_EQ(gi.streams, 2);
    CHECK_EQ(agx_prerast_gs_parse(vs, sizeof vs, &gi), -1);
    CHECK_EQ(agx_prerast_topo_verts(13), 6); CHECK_EQ(agx_prerast_topo_verts(5), 3); CHECK_EQ(agx_prerast_topo_verts(33), 0);
}

/* GG6G: static-count SO of a 4-stream GS (Wine so_statistics_query's shape with constant counts): stream 1 overflows its buffer, stream 2 has no buffer */
TEST(prerast_gs_so_static_streams)
{
    const int32_t stat[4] = {1, 2, 1, 0};
    const uint32_t bs[4] = {0, 1, 3, 0xffffffffu};
    agx_prerast_so_buf buf[4] = {{1, 1, 256, 0, 16}, {1, 1, 160, 16, 16}, {1, 1, 64, 0, 16}, {0, 0, 0, 0, 0}};
    agx_prerast_gs_so r;

    agx_prerast_gs_so_static(10, stat, 1, bs, buf, &r);
    CHECK_EQ(r.generated[0], 10); CHECK_EQ(r.written[0], 10); CHECK_EQ(r.overflow[0], 0);
    CHECK_EQ(r.generated[1], 20); CHECK_EQ(r.written[1], 9); CHECK_EQ(r.overflow[1], 1);
    CHECK_EQ(r.generated[2], 10); CHECK_EQ(r.written[2], 10);
    CHECK_EQ(r.generated[3], 0);  CHECK_EQ(r.written[3], 0);
    CHECK_EQ(r.off[1], 16); CHECK_EQ(r.filled[0], 160); CHECK_EQ(r.filled[1], 16 + 9 * 16); CHECK_EQ(r.filled[2], 0);
}
