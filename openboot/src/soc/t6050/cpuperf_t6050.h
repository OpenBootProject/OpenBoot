/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* T6050 cluster data, ADT table check, PSC convention check, P-raise rule and the (empty) guard
 * sensor table (design D§5.3.3, D§5.4.3, A2; ). Pure: types.h and cpuperf_guard.h
 * only, reads no clock, touches no MMIO, no printf, no floating point.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with
 * EL2-backed registers), later a native Windows driver.
 *
 * Labels: the PSC addresses, state counts and kHz values are PROVEN from /arm-io/pmgr in
 * <repo>/out/adt.runtime.bin (read 2026-11-11). The mapping of a voltage-states table to a cluster is PROVEN in macOS code
 * (design 25.1 Z6, Z7: AppleT6050PMGR getPerfDomainIDToComplex / getComplexToVoltageRail, ApplePMGR initDriver); the link from a
 * PMGR device index to the IODeviceMemory index stays INFERRED, which is why cpuperf_table_check and cpuperf_convention still
 * refuse on a mismatch. */
#ifndef CPUPERF_T6050_H
#define CPUPERF_T6050_H

#include "types.h"
#include "cpuperf_guard.h"

#define CPUPERF_NCLUSTERS 3
#define CPUPERF_MAX_STATES 24
#define CPUPERF_CEIL_IDX 4 /* D§5.3.3; also OPENBOOT_EXT_CPUPERF CeilingIndex */

struct cpuperf_cluster_desc {
    u64 psc_pa;
    u8 nstates;
    bool is_p;
    const char *adt_table;
    u32 khz[CPUPERF_MAX_STATES];
};

extern const struct cpuperf_cluster_desc cpuperf_t6050[CPUPERF_NCLUSTERS];

/* Chain macOS domain -> physical complex -> voltage rail -> PSC word -> voltage-states table (plan BU4-8). PROVEN in
 * AppleT6050PMGR: getPerfDomainIDToComplex <kext address>, getPerfDomainIDToVoltageRail <kext address>,
 * getComplexToVoltageRail <kext address> (constant 0x71615), ACC tables <kext address>; table name from ApplePMGR
 * initDriver <kext address>-0x98448bc; n limits from getCPUPerfCounter 0x24a8/0x262c/0x2548 (design 25.1 Z1, Z6, Z7).
 * INFERRED: the device-index link (initRegMap index = IODeviceMemory index) and the perf-domains array identity.
 * The second cluster's domain is the decimal 23 (rule 3 of check_cpuperf_nowrite bans the hex spelling). */
struct cpuperf_cluster_ids {
    u64 psc_pa;
    u8 domain, phys, rail;
    const char *adt_table;
    u8 n_limit;
};
extern const struct cpuperf_cluster_ids cpuperf_t6050_ids[CPUPERF_NCLUSTERS];
/* 0 ok; -1 ids == NULL or desc == NULL or n > CPUPERF_NCLUSTERS; -(10 + i) cluster i differs: psc_pa, adt_table (strcmp-equal),
 * or nstates + 2 > n_limit. */
int cpuperf_ids_check(const struct cpuperf_cluster_ids *ids, const struct cpuperf_cluster_desc *desc, u32 n);

/* 0 ok; -1 len != nstates * 8 (or prop NULL); -2 a row's first little-endian u32 != khz[i]. */
int cpuperf_table_check(const struct cpuperf_cluster_desc *d, const u8 *prop, u32 len);

enum { CPUPERF_CONV_OK = 0, CPUPERF_CONV_BUSY = -1, CPUPERF_CONV_INDEX = -2, CPUPERF_CONV_FREQ = -3, CPUPERF_CONV_CLOCK = -4 };

/* D§5.4.3. psc0 is the PSC word, iters/ticks a counted loop of one iteration per core cycle
 * measured against the generic counter at cntfrq_hz. Order of checks: BUSY (bit 31 or bit 7) ->
 * BUSY; psc0[4:0] outside [2, nstates + 1] (or c0 NULL) -> INDEX; cntfrq_hz not a multiple of
 * 1000000 or ticks == 0 -> CLOCK; mhz = iters * (cntfrq_hz / 1000000) / ticks; more than 3 percent
 * from khz[idx] / 1000 (or the product overflows) -> FREQ. *mhz_out (may be NULL) is the measured
 * MHz on OK and FREQ and 0 on every other result. */
int cpuperf_convention(const struct cpuperf_cluster_desc *c0, u64 psc0, u64 iters, u64 ticks, u64 cntfrq_hz, u32 *mhz_out);

/* A2: the P cluster may be raised only when the ADT key (mcx) is present AND 0 AND the node has
 * no function-mcc_ctrl. Anything else, including an unknown key, refuses. */
bool cpuperf_p_raise_allowed(bool have_mcx_key, u32 mcx_value, bool have_mcc_ctrl);

struct cpuperf_sensor {
    u32 key;
    u32 type;
    u8 size;
    bool swap;
};
extern const struct cpuperf_sensor cpuperf_sensors[8];
/* 0: UNRESOLVED U-B1. The SMC temperature key, type and byte order are unknown until
 * hardware gate H2 names them; filled only by data follow-up D1 (Q-BD3). With 0 sensors the
 * guard never arms. */
extern const u32 cpuperf_nsensors;

/* guard_cfg_default(c, 3): the design thresholds (not Apple facts). */
void cpuperf_guard_cfg_t6050(struct guard_cfg *c);

#endif
