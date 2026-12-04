/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* T6050 cluster data and checks; see cpuperf_t6050.h. Shim reason: Windows has no Apple DVFS or
 * SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a native Windows
 * driver. */
#include "cpuperf_t6050.h"

/* PROVEN: /arm-io/pmgr properties voltage-states22-sram, voltage-states23-sram and
 * voltage-states5-sram of adt.runtime.bin, 8-byte rows, first u32 LE = kHz. Table-to-cluster
 * mapping PROVEN in macOS code (see cpuperf_t6050_ids below); device-index link INFERRED. PSC words PROVEN (design D§2 F1). */
const struct cpuperf_cluster_desc cpuperf_t6050[CPUPERF_NCLUSTERS] = {
    {0x210e20020ULL, 15, false, "voltage-states22-sram",
     {1344000, 1644000, 1992000, 2304000, 2652000, 2964000, 3240000, 3504000, 3696000, 3876000,
      4044000, 4176000, 4284000, 4308000, 4380000}},
    {0x211e20020ULL, 15, false, "voltage-states23-sram",
     {1344000, 1644000, 1992000, 2304000, 2652000, 2964000, 3240000, 3504000, 3696000, 3876000,
      4044000, 4176000, 4284000, 4308000, 4380000}},
    {0x212e20020ULL, 20, true, "voltage-states5-sram",
     {1308000, 1620000, 1980000, 2292000, 2580000, 2880000, 3180000, 3432000, 3648000, 3828000,
      3984000, 4104000, 4188000, 4236000, 4284000, 4308000, 4332000, 4428000, 4512000, 4608000}},
};

const struct cpuperf_cluster_ids cpuperf_t6050_ids[CPUPERF_NCLUSTERS] = {
    {0x210e20020ULL, 22, 0, 0x15, "voltage-states22-sram", 20},
    {0x211e20020ULL, 23, 1, 0x16, "voltage-states23-sram", 20},
    {0x212e20020ULL, 5, 2, 0x07, "voltage-states5-sram", 22},
};

static bool ids_streq(const char *a, const char *b)
{
    if (!a || !b)
        return false;
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

int cpuperf_ids_check(const struct cpuperf_cluster_ids *ids, const struct cpuperf_cluster_desc *desc, u32 n)
{
    if (!ids || !desc || n > CPUPERF_NCLUSTERS)
        return -1;
    for (u32 i = 0; i < n; i++) {
        if (ids[i].psc_pa != desc[i].psc_pa || !ids_streq(ids[i].adt_table, desc[i].adt_table) ||
            (u32)desc[i].nstates + 2u > ids[i].n_limit)
            return -(int)(10 + i);
    }
    return 0;
}

int cpuperf_table_check(const struct cpuperf_cluster_desc *d, const u8 *prop, u32 len)
{
    if (!d || !prop || d->nstates > CPUPERF_MAX_STATES || len != (u32)d->nstates * 8u)
        return -1;
    for (u32 i = 0; i < d->nstates; i++) {
        const u8 *r = prop + i * 8u;
        u32 k = (u32)r[0] | ((u32)r[1] << 8) | ((u32)r[2] << 16) | ((u32)r[3] << 24);
        if (k != d->khz[i])
            return -2;
    }
    return 0;
}

int cpuperf_convention(const struct cpuperf_cluster_desc *c0, u64 psc0, u64 iters, u64 ticks, u64 cntfrq_hz, u32 *mhz_out)
{
    int rc;
    u64 mhz = 0;
    if (mhz_out)
        *mhz_out = 0;
    if (psc0 & ((1ULL << 31) | (1ULL << 7)))
        return CPUPERF_CONV_BUSY;
    u64 f = psc0 & 0x1f;
    if (!c0 || c0->nstates > CPUPERF_MAX_STATES || f < 2 || f > (u64)c0->nstates + 1)
        return CPUPERF_CONV_INDEX;
    if (cntfrq_hz == 0 || cntfrq_hz % 1000000ULL != 0 || ticks == 0)
        return CPUPERF_CONV_CLOCK;
    u64 mul = cntfrq_hz / 1000000ULL;
    u64 want = c0->khz[f - 2] / 1000u;
    if (iters > UINT64_MAX / mul) {
        return CPUPERF_CONV_FREQ; /* implausibly large; mhz_out stays 0 */
    }
    mhz = iters * mul / ticks;
    u64 d = mhz > want ? mhz - want : want - mhz;
    rc = (d > UINT64_MAX / 100 || 100 * d > 3 * want) ? CPUPERF_CONV_FREQ : CPUPERF_CONV_OK;
    if (mhz_out)
        *mhz_out = mhz > 0xffffffffULL ? 0xffffffffu : (u32)mhz;
    return rc;
}

bool cpuperf_p_raise_allowed(bool have_mcx_key, u32 mcx_value, bool have_mcc_ctrl)
{
    return have_mcx_key && mcx_value == 0 && !have_mcc_ctrl;
}

const struct cpuperf_sensor cpuperf_sensors[8] = {{0}};
const u32 cpuperf_nsensors = 0;

void cpuperf_guard_cfg_t6050(struct guard_cfg *c)
{
    guard_cfg_default(c, CPUPERF_NCLUSTERS);
    /* LTS voltage cap (ioreg lts-clpc-voltage {978 mV, 102.0 C, "PACC"}): P idx GUARD_LTS_IDX_P (idx 11 = 978 mV, derived). OFF in this commit (cpuperf-r2): the guard's
     * temperature decode still reads 14-28 C hot, so a 102 C line would cap P at a real die of 75-90 C. cl[2].lts_idx stays GUARD_CAP_NONE until the decode is fixed. */
}
