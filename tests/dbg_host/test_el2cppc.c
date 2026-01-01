// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* cppc_model.c: the stage-2 CPPC register model (design-stage2-cppc.md S§4, S§5, S§15 B5-B9; ).
 * The fixture is T6050 with the image defaults: ceiling = CppcMaxIndex = 4, CPUs 0-5 -> cluster 0, 6-11 -> 1,
 * 12-15 -> 2. The kHz rows mirror cpuperf_t6050.c (PROVEN /arm-io/pmgr voltage-states22/23/5-sram); the group
 * does not link that file, so the copy is local. */
#include "dbg_test.h"
#include "cppc_ctr.h"
#include "cppc_model.h"
#include "cpuperf_guard.h"
#include <string.h>

static const u32 khz_m[15] = {1344000, 1644000, 1992000, 2304000, 2652000, 2964000, 3240000, 3504000,
                              3696000, 3876000, 4044000, 4176000, 4284000, 4308000, 4380000};
static const u32 khz_p[20] = {1308000, 1620000, 1980000, 2292000, 2580000, 2880000, 3180000,
                              3432000, 3648000, 3828000, 3984000, 4104000, 4188000, 4236000,
                              4284000, 4308000, 4332000, 4428000, 4512000, 4608000};

static void t6050(struct cppc_model *m)
{
    struct cppc_cluster cl[3];
    memset(cl, 0, sizeof(cl));
    for (int c = 0; c < 2; c++) {
        cl[c].nstates = 15;
        memcpy(cl[c].khz, khz_m, sizeof(khz_m));
    }
    cl[2].nstates = 20;
    memcpy(cl[2].khz, khz_p, sizeof(khz_p));
    for (int c = 0; c < 3; c++)
        cl[c].ceil_idx = cl[c].max_idx = 4;
    u8 map[16];
    for (int i = 0; i < 16; i++)
        map[i] = i < 6 ? 0 : i < 12 ? 1 : 2;
    memset(m, 0xa5, sizeof(*m)); /* init must not depend on a zeroed model */
    cppc_model_init(m, cl, 3, map, 16);
}

/* The same fixture with all 18 guest CPUs of the M5 Pro: CPUs 12-17 are the P cluster. */
static void t6050_18(struct cppc_model *m)
{
    struct cppc_cluster cl[3];
    memset(cl, 0, sizeof(cl));
    for (int c = 0; c < 2; c++) {
        cl[c].nstates = 15;
        memcpy(cl[c].khz, khz_m, sizeof(khz_m));
    }
    cl[2].nstates = 20;
    memcpy(cl[2].khz, khz_p, sizeof(khz_p));
    for (int c = 0; c < 3; c++)
        cl[c].ceil_idx = cl[c].max_idx = 4;
    u8 map[18];
    for (int i = 0; i < 18; i++)
        map[i] = i < 6 ? 0 : i < 12 ? 1 : 2;
    memset(m, 0xa5, sizeof(*m));
    cppc_model_init(m, cl, 3, map, 18);
}

static u64 rd(const struct cppc_model *m, u32 off, u8 width)
{
    u64 v = 0xdeadbeefULL;
    CHECK_EQ(cppc_reg_read(m, NULL, 0, off, width, &v), CPPC_OK);
    return v;
}

static void wr(struct cppc_model *m, u32 off, u64 v)
{
    CHECK_EQ(cppc_reg_write(m, off, 4, v), CPPC_OK);
}

static u32 blk(u32 cpu, u32 reg) { return cpu * CPPC_CPU_STRIDE + reg; }

static void enable(struct cppc_model *m, u32 cpu, u32 desired)
{
    wr(m, blk(cpu, CPPC_ENABLE), 1);
    wr(m, blk(cpu, CPPC_DESIRED), desired);
}

static const u8 caps_all[5][4] = {{0, 0, 0, 0}, {1, 1, 1, 1}, {2, 2, 2, 2}, {3, 3, 3, 3}, {4, 4, 4, 4}};

TEST(cppc_units)
{
    struct cppc_model m;
    t6050(&m);
    CHECK_EQ(cppc_lowest(&m.cl[0]), 1344);
    CHECK_EQ(cppc_nominal(&m.cl[0]), 2652);
    CHECK_EQ(cppc_highest(&m.cl[0]), 2652);
    CHECK_EQ(cppc_lowest(&m.cl[1]), 1344);
    CHECK_EQ(cppc_nominal(&m.cl[1]), 2652);
    CHECK_EQ(cppc_highest(&m.cl[1]), 2652);
    CHECK_EQ(cppc_lowest(&m.cl[2]), 1308);
    CHECK_EQ(cppc_nominal(&m.cl[2]), 2580);
    CHECK_EQ(cppc_highest(&m.cl[2]), 2580);
    /* reset values: MINIMUM = Lowest, MAXIMUM = Highest, ENABLE 0, DESIRED 0, PERF_LIMITED 0, GUARANTEED = Nominal */
    CHECK_EQ(m.ncl, 3);
    CHECK_EQ(m.ncpu, 16);
    CHECK_EQ(rd(&m, blk(0, CPPC_MINIMUM), 4), 1344);
    CHECK_EQ(rd(&m, blk(0, CPPC_MAXIMUM), 4), 2652);
    CHECK_EQ(rd(&m, blk(15, CPPC_MINIMUM), 4), 1308);
    CHECK_EQ(rd(&m, blk(15, CPPC_MAXIMUM), 4), 2580);
    CHECK_EQ(rd(&m, blk(7, CPPC_ENABLE), 4), 0);
    CHECK_EQ(rd(&m, blk(7, CPPC_DESIRED), 4), 0);
    CHECK_EQ(rd(&m, blk(7, CPPC_PERF_LIMITED), 4), 0);
    CHECK_EQ(rd(&m, blk(3, CPPC_GUARANTEED), 4), 2652);
    CHECK_EQ(rd(&m, blk(12, CPPC_GUARANTEED), 4), 2580);
    CHECK_EQ(m.dirty_mask, 0);
    CHECK_EQ(m.ctr.ro_writes + m.ctr.bad_access + m.ctr.perf_limited_wr_nz + m.ctr.guaranteed_held, 0);
    CHECK_EQ(rd(&m, CPPC_GUARD_MODE, 4), GUARD_DISARMED);
}

TEST(cppc_perf_to_idx_edges)
{
    struct cppc_model m;
    t6050(&m);
    CHECK_EQ(cppc_perf_to_idx(&m.cl[0], 0), 0);
    CHECK_EQ(cppc_perf_to_idx(&m.cl[0], 1343), 0);
    CHECK_EQ(cppc_perf_to_idx(&m.cl[0], 1344), 0);
    CHECK_EQ(cppc_perf_to_idx(&m.cl[0], 1345), 1);
    CHECK_EQ(cppc_perf_to_idx(&m.cl[0], 1992), 2);
    CHECK_EQ(cppc_perf_to_idx(&m.cl[0], 1993), 3);
    CHECK_EQ(cppc_perf_to_idx(&m.cl[0], 2652), 4);
    CHECK_EQ(cppc_perf_to_idx(&m.cl[0], 2653), 4); /* above Highest -> CppcMaxIndex, not idx 5 */
    CHECK_EQ(cppc_perf_to_idx(&m.cl[0], 9999), 4);
    CHECK_EQ(cppc_perf_to_idx(&m.cl[0], 0xffffffffu), 4);
    CHECK_EQ(cppc_perf_to_idx(&m.cl[2], 1309), 1);
    CHECK_EQ(cppc_perf_to_idx(&m.cl[2], 2581), 4);
    /* a cluster without states maps everything to 0 and reports 0 MHz */
    struct cppc_cluster empty;
    memset(&empty, 0, sizeof(empty));
    empty.ceil_idx = empty.max_idx = 4;
    CHECK_EQ(cppc_perf_to_idx(&empty, 2000), 0);
    CHECK_EQ(cppc_highest(&empty), 0);
    CHECK_EQ(cppc_nominal(&empty), 0);
}

TEST(cppc_access_rules)
{
    struct cppc_model m;
    t6050(&m);
    u64 v = 0;
    /* unaligned and wrong width on a 32-bit register */
    CHECK_EQ(cppc_reg_write(&m, 0x02, 4, 1), CPPC_FAULT);
    CHECK_EQ(cppc_reg_write(&m, CPPC_DESIRED, 8, 1), CPPC_FAULT);
    CHECK_EQ(cppc_reg_write(&m, CPPC_DESIRED, 2, 1), CPPC_FAULT);
    CHECK_EQ(cppc_reg_write(&m, CPPC_DESIRED, 1, 1), CPPC_FAULT);
    /* outside the window */
    CHECK_EQ(cppc_reg_write(&m, CPPC_WIN_SIZE, 4, 1), CPPC_FAULT);
    CHECK_EQ(cppc_reg_write(&m, 0xffffffffu, 4, 1), CPPC_FAULT);
    CHECK_EQ(m.ctr.bad_access, 6);
    CHECK_EQ(rd(&m, CPPC_DESIRED, 4), 0); /* none of them stored */
    CHECK_EQ(m.dirty_mask, 0);
    CHECK_EQ(cppc_reg_read(&m, NULL, 0, CPPC_WIN_SIZE, 4, &v), CPPC_FAULT);
    CHECK_EQ(cppc_reg_read(&m, NULL, 0, 0xff8, 8, &v), CPPC_OK); /* reserved, last aligned qword */
    CHECK_EQ(cppc_reg_read(&m, NULL, 0, 0xffc, 8, &v), CPPC_FAULT);
    CHECK_EQ(cppc_reg_read(&m, NULL, 0, CPPC_MINIMUM + 1, 4, &v), CPPC_FAULT);
    CHECK_EQ(cppc_reg_read(&m, NULL, 0, CPPC_MINIMUM, 8, &v), CPPC_FAULT);
    CHECK_EQ(cppc_reg_read(&m, NULL, 0, CPPC_MINIMUM, 4, NULL), CPPC_FAULT);
    /* 64-bit counters: width 8 only, read 0 without a counter block (test_el2cppcctr.c has them), writes ignored and counted */
    CHECK_EQ(rd(&m, blk(3, CPPC_REF_CTR), 8), 0);
    CHECK_EQ(rd(&m, blk(3, CPPC_DEL_CTR), 8), 0);
    CHECK_EQ(cppc_reg_read(&m, NULL, 0, blk(3, CPPC_REF_CTR), 4, &v), CPPC_FAULT);
    CHECK_EQ(cppc_reg_read(&m, NULL, 0, blk(3, CPPC_DEL_CTR) + 4, 4, &v), CPPC_FAULT);
    CHECK_EQ(cppc_reg_write(&m, blk(3, CPPC_REF_CTR), 4, 1), CPPC_FAULT);
    CHECK_EQ(m.ctr.bad_access, 7);
    CHECK_EQ(m.ctr.ro_writes, 0);
    /* RO registers ignore a correct-width write and count it */
    CHECK_EQ(cppc_reg_write(&m, CPPC_GUARANTEED, 4, 1000), CPPC_OK);
    CHECK_EQ(m.ctr.ro_writes, 1);
    CHECK_EQ(rd(&m, CPPC_GUARANTEED, 4), 2652);
    CHECK_EQ(cppc_reg_write(&m, blk(3, CPPC_REF_CTR), 8, 5), CPPC_OK);
    CHECK_EQ(cppc_reg_write(&m, blk(3, CPPC_DEL_CTR), 8, 5), CPPC_OK);
    CHECK_EQ(cppc_reg_write(&m, CPPC_TMP_DK, 4, 1), CPPC_OK);
    CHECK_EQ(cppc_reg_write(&m, CPPC_GUARD_MODE, 4, GUARD_EMERG), CPPC_OK);
    CHECK_EQ(m.ctr.ro_writes, 5);
    CHECK_EQ(rd(&m, CPPC_TMP_DK, 4), CPPC_TMP_INVALID_DK);
    CHECK_EQ(rd(&m, CPPC_GUARD_MODE, 4), GUARD_DISARMED);
    CHECK_EQ(cppc_reg_write(&m, CPPC_TMP_DK, 8, 1), CPPC_FAULT);
    CHECK_EQ(m.ctr.bad_access, 8);
    /* reserved offsets: read 0, ignore writes (no counter), at width 4 or 8 when aligned */
    CHECK_EQ(rd(&m, 0x28, 4), 0);
    CHECK_EQ(rd(&m, 0x28, 8), 0);
    CHECK_EQ(rd(&m, 0x3c, 4), 0);
    CHECK_EQ(rd(&m, 0x400, 4), 0);
    CHECK_EQ(rd(&m, 0x808, 4), 0);
    CHECK_EQ(cppc_reg_write(&m, 0x28, 4, 7), CPPC_OK);
    CHECK_EQ(cppc_reg_write(&m, 0x7f8, 8, 7), CPPC_OK);
    CHECK_EQ(rd(&m, 0x28, 4), 0);
    CHECK_EQ(cppc_reg_write(&m, 0x2a, 4, 7), CPPC_FAULT); /* unaligned reserved access still faults */
    CHECK_EQ(m.ctr.bad_access, 9);
    CHECK_EQ(m.ctr.ro_writes, 5);
    CHECK_EQ(m.dirty_mask, 0);
    /* a 32-bit register keeps the low 32 bits of the access value */
    wr(&m, blk(1, CPPC_DESIRED), 0x100000a00ULL);
    CHECK_EQ(rd(&m, blk(1, CPPC_DESIRED), 4), 0xa00);
}

TEST(cppc_absent_cpu_block_is_reserved)
{
    struct cppc_model m;
    struct cppc_cluster cl;
    memset(&cl, 0, sizeof(cl));
    cl.nstates = 15;
    memcpy(cl.khz, khz_m, sizeof(khz_m));
    cl.ceil_idx = cl.max_idx = 4;
    const u8 map[2] = {0, 0};
    cppc_model_init(&m, &cl, 1, map, 2);
    CHECK_EQ(m.ncpu, 2);
    CHECK_EQ(rd(&m, blk(1, CPPC_MAXIMUM), 4), 2652);
    CHECK_EQ(cppc_reg_write(&m, blk(2, CPPC_DESIRED), 4, 2652), CPPC_OK);
    CHECK_EQ(rd(&m, blk(2, CPPC_DESIRED), 4), 0);
    CHECK_EQ(rd(&m, blk(2, CPPC_GUARANTEED), 4), 0);
    CHECK_EQ(m.dirty_mask, 0);
    CHECK_EQ(m.ctr.ro_writes, 0);
    CHECK_EQ(cppc_reg_write(&m, blk(2, CPPC_DESIRED) + 1, 4, 1), CPPC_FAULT);
    /* a CPU mapped to a cluster the model does not have takes part in nothing */
    const u8 bad[2] = {0, 3};
    cppc_model_init(&m, &cl, 1, bad, 2);
    CHECK_EQ(cppc_reg_write(&m, blk(1, CPPC_ENABLE), 4, 1), CPPC_OK);
    CHECK_EQ(cppc_reg_write(&m, blk(1, CPPC_DESIRED), 4, 2652), CPPC_OK);
    CHECK_EQ(m.dirty_mask, 0);
    CHECK_EQ(cppc_cluster_target(&m, 0, 4), CPPC_NO_TARGET);
    CHECK_EQ(cppc_cluster_target(&m, 3, 4), CPPC_NO_TARGET);
}

TEST(cppc_aggregate_max)
{
    struct cppc_model m;
    t6050(&m);
    enable(&m, 6, 1992);
    enable(&m, 7, 2652);
    CHECK_EQ(cppc_cluster_target(&m, 1, 4), 4);
    wr(&m, blk(7, CPPC_DESIRED), 1700);
    CHECK_EQ(cppc_cluster_target(&m, 1, 4), 2);
    /* a disabled CPU's request does not count */
    wr(&m, blk(8, CPPC_DESIRED), 2652);
    CHECK_EQ(cppc_cluster_target(&m, 1, 4), 2);
    /* CPU 0's cluster is independent of cluster 1 */
    CHECK_EQ(cppc_cluster_target(&m, 0, 4), CPPC_NO_TARGET);
    enable(&m, 0, 0); /* DESIRED 0 = Lowest */
    CHECK_EQ(cppc_cluster_target(&m, 0, 4), 0);
    enable(&m, 12, 2000);
    CHECK_EQ(cppc_cluster_target(&m, 2, 4), 3); /* 1980 < 2000 <= 2292 */
    CHECK_EQ(cppc_cluster_target(&m, 3, 4), CPPC_NO_TARGET); /* no such cluster */
}

TEST(cppc_min_max_clamp)
{
    struct cppc_model m;
    t6050(&m);
    enable(&m, 0, 1344);
    wr(&m, blk(0, CPPC_MINIMUM), 2304);
    CHECK_EQ(cppc_cluster_target(&m, 0, 4), 3);
    wr(&m, blk(0, CPPC_MINIMUM), 1344);
    wr(&m, blk(0, CPPC_DESIRED), 2652);
    wr(&m, blk(0, CPPC_MAXIMUM), 1992);
    CHECK_EQ(cppc_cluster_target(&m, 0, 4), 2);
    wr(&m, blk(0, CPPC_DESIRED), 0); /* no request: Lowest, raised by MINIMUM */
    CHECK_EQ(cppc_cluster_target(&m, 0, 4), 0);
    wr(&m, blk(0, CPPC_MINIMUM), 1644);
    CHECK_EQ(cppc_cluster_target(&m, 0, 4), 1);
    /* MINIMUM above MAXIMUM: MAXIMUM wins (the lower, cooler grant) */
    wr(&m, blk(0, CPPC_MINIMUM), 2652);
    wr(&m, blk(0, CPPC_MAXIMUM), 1644);
    CHECK_EQ(cppc_cluster_target(&m, 0, 4), 1);
    /* MAXIMUM above Highest: CppcMaxIndex still bounds the index */
    wr(&m, blk(0, CPPC_MINIMUM), 1344);
    wr(&m, blk(0, CPPC_MAXIMUM), 9999);
    wr(&m, blk(0, CPPC_DESIRED), 9999);
    CHECK_EQ(cppc_cluster_target(&m, 0, 4), 4);
}

TEST(cppc_enable_gates)
{
    struct cppc_model m;
    t6050(&m);
    for (u32 i = 0; i < 16; i++)
        wr(&m, blk(i, CPPC_DESIRED), 2652);
    for (u8 c = 0; c < 3; c++)
        CHECK_EQ(cppc_cluster_target(&m, c, 4), CPPC_NO_TARGET);
    wr(&m, blk(13, CPPC_ENABLE), 2); /* bit0 clear: still disabled */
    CHECK_EQ(rd(&m, blk(13, CPPC_ENABLE), 4), 2);
    CHECK_EQ(cppc_cluster_target(&m, 2, 4), CPPC_NO_TARGET);
    wr(&m, blk(13, CPPC_ENABLE), 1);
    CHECK_EQ(cppc_cluster_target(&m, 2, 4), 4);
    wr(&m, blk(13, CPPC_ENABLE), 0);
    CHECK_EQ(cppc_cluster_target(&m, 2, 4), CPPC_NO_TARGET);
}

TEST(cppc_disarmed_no_target)
{
    struct cppc_model m;
    t6050(&m);
    for (u32 i = 0; i < 16; i++)
        enable(&m, i, 2652);
    for (u8 c = 0; c < 3; c++) {
        CHECK_EQ(cppc_cluster_target(&m, c, GUARD_CAP_NONE), CPPC_NO_TARGET);
        CHECK_EQ(cppc_cluster_target(&m, c, 0xff), CPPC_NO_TARGET);
        CHECK_EQ(cppc_cluster_target(&m, c, 4), 4);
    }
}

TEST(cppc_cap_clamps)
{
    struct cppc_model m;
    t6050(&m);
    enable(&m, 0, 2652);
    CHECK_EQ(cppc_cluster_target(&m, 0, 2), 2);
    CHECK_EQ(cppc_cluster_target(&m, 0, 0), 0);
    CHECK_EQ(cppc_cluster_target(&m, 0, 4), 4);
    CHECK_EQ(cppc_cluster_target(&m, 0, 9), 4); /* a cap above CppcMaxIndex does not lift the index */
    wr(&m, blk(0, CPPC_DESIRED), 1500);
    CHECK_EQ(cppc_cluster_target(&m, 0, 2), 1); /* the cap only lowers */
}

TEST(cppc_perf_limited_clear_rule)
{
    struct cppc_model m;
    t6050(&m);
    enable(&m, 0, 2652);
    enable(&m, 1, 1344); /* already at the grant: no bit */
    cppc_guard_update(&m, GUARD_EMERG, caps_all[0], 101000, 0);
    CHECK_EQ(rd(&m, blk(0, CPPC_PERF_LIMITED), 4), 1);
    CHECK_EQ(rd(&m, blk(1, CPPC_PERF_LIMITED), 4), 0);
    CHECK_EQ(rd(&m, blk(2, CPPC_PERF_LIMITED), 4), 0); /* disabled */
    /* a nonzero write is ignored and counted */
    CHECK_EQ(cppc_reg_write(&m, blk(0, CPPC_PERF_LIMITED), 4, 5), CPPC_OK);
    CHECK_EQ(m.ctr.perf_limited_wr_nz, 1);
    CHECK_EQ(rd(&m, blk(0, CPPC_PERF_LIMITED), 4), 1);
    CHECK_EQ(cppc_reg_write(&m, blk(0, CPPC_PERF_LIMITED), 4, 1), CPPC_OK);
    CHECK_EQ(m.ctr.perf_limited_wr_nz, 2);
    CHECK_EQ(rd(&m, blk(0, CPPC_PERF_LIMITED), 4), 1);
    /* writing 0 clears both bits at once */
    wr(&m, blk(0, CPPC_MINIMUM), 2000);
    cppc_guard_update(&m, GUARD_EMERG, caps_all[0], 101000, 1000);
    CHECK_EQ(rd(&m, blk(0, CPPC_PERF_LIMITED), 4), 3);
    m.dirty_mask = 0;
    CHECK_EQ(cppc_reg_write(&m, blk(0, CPPC_PERF_LIMITED), 4, 0), CPPC_OK);
    CHECK_EQ(rd(&m, blk(0, CPPC_PERF_LIMITED), 4), 0);
    CHECK_EQ(m.dirty_mask, 0); /* PERF_LIMITED is not a request */
    CHECK_EQ(m.ctr.ro_writes, 0);
    /* while HARD persists the next evaluation sets the bits again (U-G4-4 ruled) */
    cppc_guard_update(&m, GUARD_EMERG, caps_all[0], 101000, 2000);
    CHECK_EQ(rd(&m, blk(0, CPPC_PERF_LIMITED), 4), 3);
    CHECK_EQ(cppc_reg_write(&m, blk(0, CPPC_PERF_LIMITED), 4, 0), CPPC_OK);
    /* PASSIVE and NORMAL never set a bit: the cap goes to GUARANTEED (B6) */
    cppc_guard_update(&m, GUARD_CTRL, caps_all[2], 92000, 3000);
    cppc_guard_update(&m, GUARD_NORMAL, caps_all[2], 80000, 4000);
    CHECK_EQ(rd(&m, blk(0, CPPC_PERF_LIMITED), 4), 0);
    /* CppcMaxIndex never sets a bit: a request above Highest under a HARD cap that is not below CppcMaxIndex */
    wr(&m, blk(0, CPPC_MINIMUM), 9999);
    wr(&m, blk(0, CPPC_MAXIMUM), 9999);
    wr(&m, blk(0, CPPC_DESIRED), 9999);
    cppc_guard_update(&m, GUARD_EMERG, caps_all[4], 101000, 5000);
    CHECK_EQ(rd(&m, blk(0, CPPC_PERF_LIMITED), 4), 0);
    /* DISARMED (cap NONE) sets nothing even with mode HARD passed by mistake */
    const u8 none[4] = {GUARD_CAP_NONE, GUARD_CAP_NONE, GUARD_CAP_NONE, GUARD_CAP_NONE};
    wr(&m, blk(0, CPPC_MINIMUM), 1344);
    wr(&m, blk(0, CPPC_MAXIMUM), 2652);
    cppc_guard_update(&m, GUARD_EMERG, none, 101000, 6000);
    CHECK_EQ(rd(&m, blk(0, CPPC_PERF_LIMITED), 4), 0);
}

TEST(cppc_guaranteed_rate)
{
    struct cppc_model m;
    t6050(&m);
    /* first change is applied at once (no earlier change to space it from) */
    cppc_guard_update(&m, GUARD_CTRL, caps_all[2], 91000, 0);
    CHECK_EQ(rd(&m, blk(0, CPPC_GUARANTEED), 4), 1992);
    CHECK_EQ(rd(&m, blk(6, CPPC_GUARANTEED), 4), 1992);
    CHECK_EQ(rd(&m, blk(12, CPPC_GUARANTEED), 4), 1980);
    CHECK_EQ(m.ctr.guaranteed_held, 0);
    /* a second change inside the 1000 ms window is held (one count per cluster) */
    cppc_guard_update(&m, GUARD_NORMAL, caps_all[4], 80000, 400);
    CHECK_EQ(rd(&m, blk(0, CPPC_GUARANTEED), 4), 1992);
    CHECK_EQ(rd(&m, blk(12, CPPC_GUARANTEED), 4), 1980);
    CHECK_EQ(m.ctr.guaranteed_held, 3);
    cppc_guard_update(&m, GUARD_NORMAL, caps_all[4], 80000, 999);
    CHECK_EQ(rd(&m, blk(0, CPPC_GUARANTEED), 4), 1992);
    CHECK_EQ(m.ctr.guaranteed_held, 3); /* the same held value is not counted again */
    /* and applied at the 1000 ms mark */
    cppc_guard_update(&m, GUARD_NORMAL, caps_all[4], 80000, 1000);
    CHECK_EQ(rd(&m, blk(0, CPPC_GUARANTEED), 4), 2652);
    CHECK_EQ(rd(&m, blk(12, CPPC_GUARANTEED), 4), 2580);
    CHECK_EQ(m.pending_guaranteed[0], 0);
    /* a held change that reverts inside the window is dropped */
    cppc_guard_update(&m, GUARD_CTRL, caps_all[2], 91000, 1500);
    CHECK_EQ(rd(&m, blk(0, CPPC_GUARANTEED), 4), 2652);
    CHECK_EQ(m.ctr.guaranteed_held, 6);
    cppc_guard_update(&m, GUARD_NORMAL, caps_all[4], 80000, 1700);
    cppc_guard_update(&m, GUARD_NORMAL, caps_all[4], 80000, 2000);
    CHECK_EQ(rd(&m, blk(0, CPPC_GUARANTEED), 4), 2652);
    CHECK_EQ(m.pending_guaranteed[0], 0);
    /* the latched ceiling (NORMAL with cap = passive index) lowers GUARANTEED like PASSIVE */
    cppc_guard_update(&m, GUARD_NORMAL, caps_all[2], 80000, 3000);
    CHECK_EQ(rd(&m, blk(0, CPPC_GUARANTEED), 4), 1992);
    /* a cap above the image ceiling never raises GUARANTEED above Nominal */
    cppc_guard_update(&m, GUARD_NORMAL, caps_all[4], 80000, 4000);
    const u8 high[4] = {9, 9, 9, 9};
    cppc_guard_update(&m, GUARD_NORMAL, high, 80000, 5000);
    CHECK_EQ(rd(&m, blk(0, CPPC_GUARANTEED), 4), 2652);
    /* HARD is short-term: it goes to PERF_LIMITED and leaves GUARANTEED alone */
    cppc_guard_update(&m, GUARD_EMERG, caps_all[0], 101000, 6000);
    CHECK_EQ(rd(&m, blk(0, CPPC_GUARANTEED), 4), 2652);
    CHECK_EQ(rd(&m, blk(12, CPPC_GUARANTEED), 4), 2580);
    /* a clock that goes backwards never releases a held value early */
    cppc_guard_update(&m, GUARD_CTRL, caps_all[1], 92000, 7000);
    CHECK_EQ(rd(&m, blk(0, CPPC_GUARANTEED), 4), 1644);
    cppc_guard_update(&m, GUARD_NORMAL, caps_all[4], 80000, 6500);
    CHECK_EQ(rd(&m, blk(0, CPPC_GUARANTEED), 4), 1644);
    cppc_guard_update(&m, GUARD_NORMAL, caps_all[4], 80000, 8000);
    CHECK_EQ(rd(&m, blk(0, CPPC_GUARANTEED), 4), 2652);
}

TEST(cppc_hard_sets_bit1_below_min)
{
    struct cppc_model m;
    t6050(&m);
    enable(&m, 12, 0);
    wr(&m, blk(12, CPPC_MINIMUM), 2000); /* r = 2000, grant under HARD = 1308 */
    enable(&m, 13, 0);                    /* r = Lowest = grant: no bit */
    wr(&m, blk(14, CPPC_MINIMUM), 2000);  /* disabled: no bit */
    cppc_guard_update(&m, GUARD_EMERG, caps_all[0], 100000, 0);
    CHECK_EQ(rd(&m, blk(12, CPPC_PERF_LIMITED), 4), 3);
    CHECK_EQ(rd(&m, blk(13, CPPC_PERF_LIMITED), 4), 0);
    CHECK_EQ(rd(&m, blk(14, CPPC_PERF_LIMITED), 4), 0);
    /* bit1 alone: the request is held by MAXIMUM at the grant, MINIMUM is above it (MAXIMUM wins the clamp) */
    CHECK_EQ(cppc_reg_write(&m, blk(12, CPPC_PERF_LIMITED), 4, 0), CPPC_OK);
    wr(&m, blk(12, CPPC_MAXIMUM), 1308);
    cppc_guard_update(&m, GUARD_EMERG, caps_all[0], 100000, 1000);
    CHECK_EQ(rd(&m, blk(12, CPPC_PERF_LIMITED), 4), 2);
    /* the bits are ORed: an earlier bit0 stays until the guest writes 0 */
    wr(&m, blk(12, CPPC_MAXIMUM), 2580);
    wr(&m, blk(12, CPPC_MINIMUM), 1308);
    wr(&m, blk(12, CPPC_DESIRED), 2580);
    cppc_guard_update(&m, GUARD_EMERG, caps_all[0], 100000, 2000);
    CHECK_EQ(rd(&m, blk(12, CPPC_PERF_LIMITED), 4), 3);
}

TEST(cppc_tmp_dk)
{
    struct cppc_model m;
    t6050(&m);
    CHECK_EQ(rd(&m, CPPC_TMP_DK, 4), CPPC_TMP_INVALID_DK); /* before the first round */
    CHECK_EQ(CPPC_TMP_INVALID_DK, 3642);
    cppc_guard_update(&m, GUARD_NORMAL, caps_all[4], 90000, 0);
    CHECK_EQ(rd(&m, CPPC_TMP_DK, 4), 3632);
    CHECK_EQ(rd(&m, CPPC_GUARD_MODE, 4), GUARD_NORMAL);
    cppc_guard_update(&m, GUARD_EMERG, caps_all[0], INT32_MAX, 1000);
    CHECK_EQ(rd(&m, CPPC_TMP_DK, 4), 3642);
    CHECK_EQ(rd(&m, CPPC_GUARD_MODE, 4), GUARD_EMERG);
    cppc_guard_update(&m, GUARD_NORMAL, caps_all[4], 4000, 2000);
    CHECK_EQ(rd(&m, CPPC_TMP_DK, 4), 3642);
    cppc_guard_update(&m, GUARD_NORMAL, caps_all[4], 5000, 3000);
    CHECK_EQ(rd(&m, CPPC_TMP_DK, 4), 2782);
    cppc_guard_update(&m, GUARD_NORMAL, caps_all[4], 130000, 4000);
    CHECK_EQ(rd(&m, CPPC_TMP_DK, 4), 4032);
    cppc_guard_update(&m, GUARD_NORMAL, caps_all[4], 130001, 5000);
    CHECK_EQ(rd(&m, CPPC_TMP_DK, 4), 3642);
    cppc_guard_update(&m, GUARD_NORMAL, caps_all[4], INT32_MIN, 6000);
    CHECK_EQ(rd(&m, CPPC_TMP_DK, 4), 3642);
    cppc_guard_update(&m, GUARD_NORMAL, caps_all[4], 45550, 7000);
    CHECK_EQ(rd(&m, CPPC_TMP_DK, 4), 3187); /* 45550 / 100 = 455 (truncated) + 2732 */
}

TEST(cppc_dirty_mask)
{
    struct cppc_model m;
    t6050(&m);
    wr(&m, blk(0, CPPC_DESIRED), 2000);
    CHECK_EQ(m.dirty_mask, 1u << 0);
    wr(&m, blk(6, CPPC_MINIMUM), 1644);
    CHECK_EQ(m.dirty_mask, (1u << 0) | (1u << 1));
    m.dirty_mask = 0;
    wr(&m, blk(12, CPPC_ENABLE), 1);
    CHECK_EQ(m.dirty_mask, 1u << 2);
    m.dirty_mask = 0;
    wr(&m, blk(11, CPPC_MAXIMUM), 2000);
    CHECK_EQ(m.dirty_mask, 1u << 1);
    m.dirty_mask = 0;
    /* PERF_LIMITED, RO, reserved and faulting accesses leave it alone */
    wr(&m, blk(0, CPPC_PERF_LIMITED), 0);
    wr(&m, blk(0, CPPC_PERF_LIMITED), 3);
    wr(&m, blk(0, CPPC_GUARANTEED), 3);
    wr(&m, blk(0, 0x28), 3);
    wr(&m, CPPC_TMP_DK, 3);
    CHECK_EQ(cppc_reg_write(&m, blk(0, CPPC_DESIRED), 8, 3), CPPC_FAULT);
    CHECK_EQ(cppc_reg_write(&m, blk(0, CPPC_DESIRED) + 2, 4, 3), CPPC_FAULT);
    CHECK_EQ(m.dirty_mask, 0);
    /* the guard update is not a guest request: it marks nothing dirty */
    cppc_guard_update(&m, GUARD_CTRL, caps_all[2], 91000, 0);
    CHECK_EQ(m.dirty_mask, 0);
    /* a write of the same value still marks the cluster (the service core recomputes) */
    wr(&m, blk(15, CPPC_DESIRED), 0);
    CHECK_EQ(m.dirty_mask, 1u << 2);
}

/* The _OSC trace words 0xfc0..0xfcf: plain storage, accepted at 4 and 8 bytes, never bad_access; cppc_acct_note counts accepted accesses
 * (osc_n for the words, a slot per register otherwise) and nothing for refused or reserved offsets. */
TEST(cppc_osc_trace_words)
{
    struct cppc_model m;
    u64 v;

    t6050(&m);
    /* reset: all zero, readable */
    for (u32 w = 0; w < 4; w++)
        CHECK_EQ(rd(&m, CPPC_OSC_BASE + 4 * w, 4), 0);
    /* the AML of one evaluation: read the count, write count + 1, then OSCQ, OSC2, OSC3 */
    CHECK_EQ(cppc_reg_write(&m, CPPC_OSC_BASE + 0x0, 4, 1), CPPC_OK);
    CHECK_EQ(cppc_reg_write(&m, CPPC_OSC_BASE + 0xc, 4, 0x1), CPPC_OK);
    CHECK_EQ(cppc_reg_write(&m, CPPC_OSC_BASE + 0x4, 4, 0xffffffffu), CPPC_OK);
    CHECK_EQ(cppc_reg_write(&m, CPPC_OSC_BASE + 0x8, 4, 0x4060), CPPC_OK);
    CHECK_EQ(m.acct.osc_w[0], 1);
    CHECK_EQ(m.acct.osc_w[1], 0xffffffffu);
    CHECK_EQ(m.acct.osc_w[2], 0x4060);
    CHECK_EQ(m.acct.osc_w[3], 1);
    CHECK_EQ(rd(&m, CPPC_OSC_BASE + 0x8, 4), 0x4060); /* a read returns the last write: OSCN += 1 counts in the guest */
    CHECK_EQ(m.ctr.bad_access, 0);
    CHECK_EQ(m.ctr.ro_writes, 0);
    CHECK_EQ(m.dirty_mask, 0); /* the trace words steer nothing */
    /* 8-byte accesses cover two words (0xfc0, 0xfc8); 0xfc4 and 0xfcc are misaligned for 8 bytes and refused as such */
    CHECK_EQ(cppc_reg_write(&m, CPPC_OSC_BASE, 8, 0x0000000200000007ULL), CPPC_OK);
    CHECK_EQ(m.acct.osc_w[0], 7);
    CHECK_EQ(m.acct.osc_w[1], 2);
    CHECK_EQ(rd(&m, CPPC_OSC_BASE + 8, 8), 0x0000000100004060ULL);
    CHECK_EQ(cppc_reg_write(&m, CPPC_OSC_BASE + 4, 8, 1), CPPC_FAULT);
    CHECK_EQ(m.ctr.bad_access, 1);
    CHECK_EQ(cppc_reg_read(&m, NULL, 0, CPPC_OSC_BASE + 0xc, 8, &v), CPPC_FAULT);
    /* the word after the last one is reserved: ignored, not counted, reads 0 */
    CHECK_EQ(cppc_reg_write(&m, CPPC_OSC_BASE + 0x10, 4, 5), CPPC_OK);
    CHECK_EQ(rd(&m, CPPC_OSC_BASE + 0x10, 4), 0);
    CHECK_EQ(rd(&m, CPPC_OSC_BASE - 4, 4), 0);
    CHECK_EQ(m.ctr.bad_access, 1);
    /* a width other than 4 or 8 is refused like anywhere else */
    CHECK_EQ(cppc_reg_write(&m, CPPC_OSC_BASE, 2, 1), CPPC_FAULT);
    CHECK_EQ(m.ctr.bad_access, 2);
}

TEST(cppc_acct_counts)
{
    struct cppc_model m;

    t6050(&m);
    /* nothing counts until cppc_acct_note is called: the model itself only records bad accesses */
    wr(&m, blk(0, CPPC_DESIRED), 3000);
    CHECK_EQ(m.acct.wr[CPPC_ACCT_DESIRED], 0);
    /* _OSC words: osc_n counts reads and writes, no register slot moves */
    for (u32 i = 0; i < 5; i++)
        cppc_acct_note(&m, CPPC_OSC_BASE + 4 * (i & 3), 4, (i & 1) != 0);
    CHECK_EQ(m.acct.osc_n, 5);
    for (u32 s = 0; s < CPPC_ACCT_N; s++)
        CHECK_EQ(m.acct.rd[s] + m.acct.wr[s], 0);
    /* every register of a CPU block, over different CPUs, lands in its own slot; reads and writes apart */
    static const struct { u32 reg, slot; u8 width; } regs[] = {
        {CPPC_DESIRED, CPPC_ACCT_DESIRED, 4}, {CPPC_MINIMUM, CPPC_ACCT_MINIMUM, 4}, {CPPC_MAXIMUM, CPPC_ACCT_MAXIMUM, 4},
        {CPPC_PERF_LIMITED, CPPC_ACCT_PERF_LIMITED, 4}, {CPPC_REF_CTR, CPPC_ACCT_REF_CTR, 8}, {CPPC_DEL_CTR, CPPC_ACCT_DEL_CTR, 8},
        {CPPC_GUARANTEED, CPPC_ACCT_GUARANTEED, 4}, {CPPC_ENABLE, CPPC_ACCT_ENABLE, 4}};
    for (u32 i = 0; i < 8; i++) {
        cppc_acct_note(&m, blk(i, regs[i].reg), regs[i].width, false);
        cppc_acct_note(&m, blk(15 - i, regs[i].reg), regs[i].width, false);
        cppc_acct_note(&m, blk(3, regs[i].reg), regs[i].width, true);
    }
    for (u32 i = 0; i < 8; i++) {
        CHECK_EQ(m.acct.rd[regs[i].slot], 2);
        CHECK_EQ(m.acct.wr[regs[i].slot], 1);
    }
    cppc_acct_note(&m, CPPC_TMP_DK, 4, false);
    cppc_acct_note(&m, CPPC_GUARD_MODE, 4, false);
    cppc_acct_note(&m, CPPC_GUARD_MODE, 4, false);
    CHECK_EQ(m.acct.rd[CPPC_ACCT_TMP_DK], 1);
    CHECK_EQ(m.acct.rd[CPPC_ACCT_GUARD_MODE], 2);
    CHECK_EQ(m.acct.osc_n, 5);
    /* refused or reserved: nothing moves (wrong width, misaligned, past the window, reserved block bytes, an absent CPU's block) */
    u32 before[2 * CPPC_ACCT_N + 1];
    memcpy(before, &m.acct.osc_n, sizeof before);
    cppc_acct_note(&m, blk(0, CPPC_DESIRED), 8, false);
    cppc_acct_note(&m, blk(0, CPPC_DESIRED) + 2, 4, true);
    cppc_acct_note(&m, blk(0, CPPC_REF_CTR), 4, false);
    cppc_acct_note(&m, CPPC_WIN_SIZE, 4, false);
    cppc_acct_note(&m, blk(0, 0x28), 4, true);
    cppc_acct_note(&m, 0x400, 4, false);
    cppc_acct_note(&m, CPPC_OSC_BASE + 0x10, 4, true);
    cppc_acct_note(&m, CPPC_OSC_BASE + 4, 8, true);
    cppc_acct_note(&m, blk(0, CPPC_DESIRED), 3, false);
    cppc_acct_note(NULL, blk(0, CPPC_DESIRED), 4, false);
    CHECK(!memcmp(before, &m.acct.osc_n, sizeof before));
}

#define NS_S 1000000000ull

/* CPU 17's block sits at 0x440: a DESIRED write is recorded for it (and marks its cluster dirty), and the counter at 0x450 is its own. */
TEST(cppc_block_17_emulated)
{
    struct cppc_model m;
    struct cppc_ctrs c;
    u32 nom[18], fr[18];
    u64 v = 0;

    t6050_18(&m);
    CHECK_EQ(m.ncpu, 18);
    CHECK_EQ(m.cpu[16].cluster, 2);
    CHECK_EQ(m.cpu[17].cluster, 2);
    for (int i = 0; i < 18; i++) {
        nom[i] = 2580;
        fr[i] = 1308 + 100u * (u32)i; /* every CPU its own rate, so a counter read of the wrong block shows */
    }
    cppc_ctr_init(&c, 18, nom, fr, 0);
    CHECK_EQ(c.n, 18);
    CHECK_EQ(blk(17, CPPC_DESIRED), 0x440);
    CHECK_EQ(blk(17, CPPC_REF_CTR), 0x450);
    wr(&m, blk(17, CPPC_ENABLE), 1);
    wr(&m, 0x440, 4000);
    CHECK_EQ(m.cpu[17].desired, 4000);
    CHECK_EQ(m.cpu[17].enable, 1);
    CHECK_EQ(m.cpu[16].desired, 0);
    CHECK_EQ(rd(&m, 0x440, 4), 4000);
    CHECK_EQ(rd(&m, blk(17, CPPC_MAXIMUM), 4), 2580); /* the fixture advertises idx 4 as Highest */
    CHECK_EQ(m.dirty_mask, 1u << 2);
    CHECK_EQ(m.ctr.bad_access, 0);
    CHECK_EQ(cppc_reg_read(&m, &c, 2 * NS_S, 0x450, 8, &v), CPPC_OK);
    CHECK_EQ(v, 2 * 2580ull * 1000000ull);
    CHECK_EQ(cppc_reg_read(&m, &c, 2 * NS_S, 0x458, 8, &v), CPPC_OK);
    CHECK_EQ(v, 2 * (u64)fr[17] * 1000000ull);
    CHECK_EQ(cppc_reg_read(&m, &c, 2 * NS_S, blk(16, CPPC_DEL_CTR), 8, &v), CPPC_OK);
    CHECK_EQ(v, 2 * (u64)fr[16] * 1000000ull);
    /* the access accounting counts CPU 17's block like any other */
    cppc_acct_note(&m, 0x440, 4, true);
    CHECK_EQ(m.acct.wr[CPPC_ACCT_DESIRED], 1);
}

/* The model serves 18 blocks: 0x480.. is reserved (reads 0, writes ignored, not a bad access), up to the thermal block, and the CPU count
 * of a model is clamped to 18. */
TEST(cppc_block_18_reserved)
{
    struct cppc_model m;
    struct cppc_ctrs c;
    u32 nom[18], fr[18];
    u64 v = 0xdeadbeefull;

    t6050_18(&m);
    for (int i = 0; i < 18; i++)
        nom[i] = fr[i] = 2580;
    cppc_ctr_init(&c, 18, nom, fr, 0);
    CHECK_EQ(rd(&m, 0x480, 4), 0);
    CHECK_EQ(rd(&m, 0x4c0, 4), 0);
    CHECK_EQ(rd(&m, 0x7f8, 8), 0);
    CHECK_EQ(cppc_reg_write(&m, 0x480, 4, 3000), CPPC_OK);
    CHECK_EQ(cppc_reg_write(&m, 0x484, 4, 3000), CPPC_OK);
    CHECK_EQ(cppc_reg_write(&m, 0x4a4, 4, 1), CPPC_OK);
    CHECK_EQ(rd(&m, 0x480, 4), 0);
    CHECK_EQ(rd(&m, 0x484, 4), 0);
    CHECK_EQ(cppc_reg_read(&m, &c, 2 * NS_S, 0x490, 8, &v), CPPC_OK); /* block 18's REF counter: reserved, 0 */
    CHECK_EQ(v, 0);
    CHECK_EQ(m.ctr.bad_access, 0);
    CHECK_EQ(m.ctr.ro_writes, 0);
    CHECK_EQ(m.dirty_mask, 0);
    for (int i = 0; i < 18; i++)
        CHECK_EQ(m.cpu[i].desired, 0);
    CHECK_EQ(cppc_reg_write(&m, 0x482, 4, 1), CPPC_FAULT); /* an unaligned access still faults */
    CHECK_EQ(m.ctr.bad_access, 1);
    cppc_acct_note(&m, 0x480, 4, true);
    cppc_acct_note(&m, 0x4a4, 4, false);
    CHECK_EQ(m.acct.wr[CPPC_ACCT_DESIRED] + m.acct.rd[CPPC_ACCT_DESIRED] + m.acct.wr[CPPC_ACCT_ENABLE] + m.acct.rd[CPPC_ACCT_ENABLE], 0);
    /* a model asked for more CPUs than the window holds takes 18 */
    {
        struct cppc_cluster cl;
        u8 map[20];

        memset(&cl, 0, sizeof(cl));
        cl.nstates = 15;
        memcpy(cl.khz, khz_m, sizeof(khz_m));
        cl.ceil_idx = cl.max_idx = 4;
        memset(map, 0, sizeof(map));
        cppc_model_init(&m, &cl, 1, map, 20);
        CHECK_EQ(m.ncpu, 18);
        CHECK_EQ(rd(&m, 0x480, 4), 0);
    }
}
