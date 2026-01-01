/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Stage-2 CPPC register model: the EL2-backed register window that `_CPC` points Windows at
 * (design-stage2-cppc.md S§4, S§5, S§15 B5-B9; rulings R-C1, R-C3, R-C6..R-C8; ).
 * Pure: types.h and cpuperf_guard.h only (enum guard_mode, GUARD_CAP_NONE; cppc_model.c also includes
 * cppc_ctr.h for the counter reads), reads no clock (now_ms and now_ns are arguments), no global, no MMIO, no printf, no floating point. Nothing here writes a PSC
 * word: the trap side only records requests, and the service core (stage 2b, next plan) is the
 * only PSC writer (R-C5).
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with
 * EL2-backed registers), later a native Windows driver.
 *
 * Window (R-C1): IPA CPPC_WIN_BASE, CPPC_WIN_SIZE bytes, offsets below are relative to the base.
 * Per guest CPU i a 0x40 block at 0x40 * i (CPPC_MAX_CPUS = 18 blocks, up to 0x47f); a block of a CPU at or above ncpu is reserved.
 *   +0x00 DESIRED 32 RW, +0x04 MINIMUM 32 RW (reset Lowest), +0x08 MAXIMUM 32 RW (reset Highest),
 *   +0x0c PERF_LIMITED 32 RW (bit0 desired excursion, bit1 minimum excursion; a write of 0 clears
 *   both in one atomic exchange, a nonzero write is ignored and counted: B5),
 *   +0x10 REFERENCE counter 64 RO, +0x18 DELIVERED counter 64 RO (from cppc_ctr.h; ),
 *   +0x20 GUARANTEED 32 RO, +0x24 CPPC_ENABLE 32 RW (bit0 gates the CPU's requests),
 *   +0x28..+0x3f reserved.
 * Thermal block: +0x800 TMP_DK 32 RO (t_eff in tenths of K, or CPPC_TMP_INVALID_DK),
 *   +0x804 GUARD_MODE 32 RO (enum guard_mode); every other offset is reserved.
 * Access rules: a naturally aligned 4-byte access to a 32-bit register or 8-byte access to a
 * 64-bit register inside the window is emulated; a reserved offset takes a naturally aligned
 * 4- or 8-byte access (reads 0, writes ignored, not counted); anything else is CPPC_FAULT (a
 * faulting write counts bad_access; reads take a const model and count nothing, the EL2 caller
 * counts them). A correct-width write to an RO register is ignored and counts ro_writes.
 *
 * Unit (R-C3): MHz. Lowest = khz[0] / 1000, Nominal = khz[ceil_idx] / 1000, Highest =
 * khz[max_idx] / 1000 (max_idx = CppcMaxIndex of the image). An index beyond the cluster's
 * states (or beyond 24) reads as the last valid state; a cluster with no states reads 0 MHz.
 *
 * `_OSC` is not modelled here (it is AML in the firmware's second SSDT, OpenBootAcpiDxe CpuSsdt.c: \_SB._OSC grants CPPC, CPPC v2 and
 * the flexible address space, bits 5, 6, 14). Its four DWORD trace words sit in the window at CPPC_OSC_BASE: {evaluation count, last request
 * DWORD2, last returned DWORD2, last request DWORD1}. They are plain storage (a read returns the last value written, reset 0), a naturally
 * aligned 4- or 8-byte access inside them is accepted and never counts bad_access, and every accepted access (read or write) is counted
 * in acct.osc_n by cppc_acct_note. The same function counts reads and writes per CPPC register (acct.rd / acct.wr, summed over the CPUs),
 * so a hardware run shows which registers Windows touched. Both are accounting only: they steer nothing. */
#ifndef CPPC_MODEL_H
#define CPPC_MODEL_H

#include "types.h"
#include "cpuperf_guard.h"

#define CPPC_WIN_BASE 0x1F001200000ULL
#define CPPC_WIN_SIZE 0x1000u
#define CPPC_CPU_STRIDE 0x40u
#define CPPC_MAX_CPUS 18u                    /* every guest CPU of the M5 Pro: blocks 0..17 at 0x000..0x47f; 0x480..0x7ff is reserved */
enum { CPPC_DESIRED = 0x00, CPPC_MINIMUM = 0x04, CPPC_MAXIMUM = 0x08, CPPC_PERF_LIMITED = 0x0c, CPPC_REF_CTR = 0x10,
       CPPC_DEL_CTR = 0x18, CPPC_GUARANTEED = 0x20, CPPC_ENABLE = 0x24, CPPC_TMP_DK = 0x800, CPPC_GUARD_MODE = 0x804 };
#define CPPC_OSC_BASE 0xfc0u                 /* the \_SB._OSC trace words (see above): 4 DWORDs at 0xfc0..0xfcf, past the CPU blocks and the thermal block */
#define CPPC_OSC_WORDS 4u
_Static_assert(CPPC_MAX_CPUS * CPPC_CPU_STRIDE <= CPPC_TMP_DK, "the CPU blocks must end below the thermal block");
_Static_assert(CPPC_TMP_DK + 8u <= CPPC_OSC_BASE, "the thermal words end below the _OSC trace words");
#define CPPC_TMP_INVALID_DK 3642u            /* _PSV 3632 + 10 tenths (B9) */
#define CPPC_NO_TARGET 0xffu
/* CPPC_RETRY: a counter read found no stable snapshot (cppc_ctr_read false); the caller re-executes the guest
 * access (ELR not advanced) instead of faulting it. */
enum { CPPC_OK = 0, CPPC_FAULT = -1, CPPC_RETRY = -2 };

#define CPPC_MAX_CLUSTERS 4u
#define CPPC_MAX_STATES 24u
#define CPPC_GUARANTEED_MIN_MS 1000u         /* B7: GUARANTEED changes at most once per 1000 ms */
#define CPPC_GUARANTEED_NEVER UINT64_MAX     /* guaranteed_t_ms before the first change */
#define CPPC_PL_DESIRED 0x1u                 /* PERF_LIMITED bit0: granted < desired (B6) */
#define CPPC_PL_MINIMUM 0x2u                 /* PERF_LIMITED bit1: granted < MINIMUM (B6) */

/* guar_idx: the index GUARANTEED is held to (khz[min(cap, guar_idx)] / 1000), a conservative sustained level below Highest; 0 = ceil_idx
 * (the original behaviour). In the padding after max_idx, so the size is unchanged. */
struct cppc_cluster { u8 nstates, ceil_idx, max_idx, guar_idx; u32 khz[24]; };
struct cppc_cpu { u32 desired, minimum, maximum, enable; u32 perf_limited; u8 cluster; };
struct cppc_ctr_model { u32 ro_writes, bad_access, perf_limited_wr_nz, guaranteed_held; };
/* Accounting slots of cppc_acct (one per register offset inside a CPU block, plus the two thermal words): the order is the one of the
 * `cppc regs:` line. */
enum { CPPC_ACCT_DESIRED, CPPC_ACCT_MINIMUM, CPPC_ACCT_MAXIMUM, CPPC_ACCT_PERF_LIMITED, CPPC_ACCT_REF_CTR, CPPC_ACCT_DEL_CTR,
       CPPC_ACCT_GUARANTEED, CPPC_ACCT_ENABLE, CPPC_ACCT_TMP_DK, CPPC_ACCT_GUARD_MODE, CPPC_ACCT_N };
/* osc_w: the last value written to each _OSC trace word; osc_n: accepted accesses (reads and writes) to them; rd / wr: accepted reads and
 * writes per register slot, summed over CPUs. */
struct cppc_acct { u32 osc_w[CPPC_OSC_WORDS]; u32 osc_n; u32 rd[CPPC_ACCT_N], wr[CPPC_ACCT_N]; };
/* guaranteed_t_ms[c]: when GUARANTEED of cluster c last changed (CPPC_GUARANTEED_NEVER before the
 * first change); pending_guaranteed[c]: a held value in MHz, 0 = nothing held (no state is 0 MHz).
 * dirty_mask bit c: a guest wrote a request register of a CPU of cluster c; the service core
 * (stage 2b) clears it. */
struct cppc_model { struct cppc_cluster cl[4]; u8 ncl; struct cppc_cpu cpu[CPPC_MAX_CPUS]; u8 ncpu;
                    u32 guaranteed_mhz[4]; u64 guaranteed_t_ms[4]; u32 pending_guaranteed[4]; u32 dirty_mask;
                    s32 t_eff_mc; u32 guard_mode; struct cppc_ctr_model ctr; struct cppc_acct acct; };

u32  cppc_lowest(const struct cppc_cluster *c);     /* khz[0] / 1000 */
u32  cppc_nominal(const struct cppc_cluster *c);    /* khz[ceil_idx] / 1000 */
u32  cppc_guaranteed(const struct cppc_cluster *c, u8 cap);  /* khz[min(cap, guar_idx or ceil_idx)] / 1000 */
u32  cppc_highest(const struct cppc_cluster *c);    /* khz[max_idx] / 1000 */
u8   cppc_perf_to_idx(const struct cppc_cluster *c, u32 perf);   /* smallest idx with khz/1000 >= perf; > Highest -> max_idx; 0 or < Lowest -> 0 */
/* Zeroes the model, copies min(ncl, 4) clusters and min(ncpu, CPPC_MAX_CPUS) CPUs (cpu_cluster[i] is CPU i's
 * cluster; a CPU whose cluster is >= ncl takes part in no target and marks nothing dirty).
 * MIN = Lowest, MAX = Highest, ENABLE 0, GUARANTEED = Nominal, guard DISARMED, t_eff INT32_MAX. */
void cppc_model_init(struct cppc_model *m, const struct cppc_cluster *cl, u8 ncl, const u8 *cpu_cluster, u8 ncpu);  /* MIN = Lowest, MAX = Highest, ENABLE 0 */
int  cppc_reg_write(struct cppc_model *m, u32 off, u8 width, u64 v);
/* Counts one ACCEPTED access (the caller makes the call after cppc_reg_read / cppc_reg_write returned CPPC_OK; a CPPC_RETRY read is
 * counted when it finally completes): an _OSC trace word bumps acct.osc_n, a register of a present CPU block or a thermal word bumps
 * its slot of acct.rd or acct.wr; reserved offsets and refused accesses count nothing. Atomic, any core. */
void cppc_acct_note(struct cppc_model *m, u32 off, u8 width, bool write);
struct cppc_ctrs; /* cppc_ctr.h */
/* The two counter offsets (8-byte reads only) return cppc_ctr_read(ctrs, cpu, now_ns) of that CPU, or CPPC_RETRY
 * when it returns false; with ctrs == NULL, or a CPU the counter block does not hold, they read 0. now_ns is
 * sampled before the call (cppc_ctr.h ordering rule); every other offset ignores ctrs and now_ns. */
int  cppc_reg_read(const struct cppc_model *m, const struct cppc_ctrs *ctrs, u64 now_ns, u32 off, u8 width, u64 *v);
/* S§5: over the cluster's CPUs with ENABLE bit0 set, r_i = clamp(DESIRED_i or Lowest when 0,
 * MINIMUM_i, MAXIMUM_i) (MAXIMUM wins when MINIMUM > MAXIMUM), request = max r_i, idx =
 * min(cppc_perf_to_idx(request), guard_cap, max_idx). */
u8   cppc_cluster_target(const struct cppc_model *m, u8 cl, u8 guard_cap);   /* CPPC_NO_TARGET when guard_cap == GUARD_CAP_NONE or no enabled CPU */
/* B6, B7, B9, once per guard round. Stores guard_mode and t_eff (TMP_DK). GUARANTEED of cluster c
 * = khz[min(caps[c], ceil_idx)] / 1000 under NORMAL and PASSIVE (latched ceiling included); under
 * DISARMED and HARD the wanted value is unchanged (HARD is short-term and goes to PERF_LIMITED). A
 * change is applied when 1000 ms have passed since the last change (or none happened yet);
 * otherwise it is held (guaranteed_held counts each new held value) and applied by the first
 * update at or after the 1000 ms mark; a held change that reverts is dropped. Under HARD, for each
 * enabled CPU of a cluster with a target, granted = khz[target] / 1000: bit0 is ORed in when
 * min(r_i, Highest) > granted, bit1 when granted < min(MINIMUM_i, Highest), so CppcMaxIndex never
 * sets a bit. caps == NULL reads as GUARD_CAP_NONE for every cluster. No dirty bit is set. */
void cppc_guard_update(struct cppc_model *m, u32 guard_mode, const u8 caps[4], s32 t_eff_mc, u64 now_ms);

#endif
