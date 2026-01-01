/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Stage-2 CPPC reference and delivered counters, one pair per guest CPU (design-stage2-cppc.md S§6, S§15 B4; plan
 * ). They back the REFERENCE (+0x10) and DELIVERED (+0x18) registers of the cppc_model.h window.
 * Pure: types.h and cppc_model.h only (CPPC_MAX_CPUS), reads no clock (times are arguments, or come from the clock
 * function a caller installs with cppc_ctr_set_clock), no global, no MMIO, no printf, no floating point.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers),
 * later a native Windows driver.
 *
 * Rates (S§6): REFERENCE counts at the CPU's Nominal (MHz), DELIVERED at the frequency EL2 last granted its
 * cluster (MHz), both in counts per microsecond: count += dt_ns * MHz / 1000, computed exactly (the fraction of a
 * count is carried in ref_rem/del_rem, in thousandths, so many short segments do not drift; dt is split so dt * MHz
 * never needs more than 64 bits for about 127 years of uptime). Times are ns: S§6 records CNTPCT at 1 GHz (cntfrq
 * 1000000000) as PROVEN; the conversion is the caller's. CounterWraparoundTime is 0: no wrap handling.
 * Both counters move only while `running`, i.e. outside an EL2-held WFI (B4: "any time the processor is active",
 * INFERRED, medium). UNRESOLVED U-G4-1 (B4): whether Windows expects the counters to move in a WFI inside C0 with
 * no declared sleep state; Q-BD8 (H-S1) answers it. Limitation (S§6): f is the PSC target, not a measurement;
 * UNRESOLVED U-C2 decides whether stage 2b may use the Apple cycle counter instead.
 *
 * Concurrency: writers are the vCPU's own core (WFI entry and exit) and the service core (a frequency change of the
 * vCPU's cluster). A writer takes the per-vCPU `lock` (spin, __atomic), makes `seq` odd, updates, makes `seq` even
 * and unlocks. Readers (any vCPU) never lock and never write: they take a snapshot between two equal even `seq`
 * values and add (now_ns - last_ns) at the snapshot's rates when running; after CPPC_CTR_READ_TRIES unstable
 * snapshots cppc_ctr_read returns false.
 * Monotonic reads need one ordering rule: a writer's time must not be earlier than the `now_ns` of a reader that
 * still saw the previous snapshot. A time sampled by the caller before the writer call cannot promise that (a reader
 * may sample a later time and read the old snapshot before the writer takes the lock), so a multi-core caller
 * installs a clock function with cppc_ctr_set_clock: writers then call it inside their critical section, after
 * `seq` is odd, and ignore their now_ns argument. Readers sample now_ns before cppc_ctr_read loads `seq`. Without a
 * clock function, writers use their argument (single-threaded use and host tests). A writer time earlier than
 * last_ns folds nothing and leaves last_ns as it is.
 *
 * AArch64 recipe for the two time samples (stage 2b must follow it; final-review S-7, T20 review S1). INFERRED
 * from the Arm ordering model, no local source cited: a CNTPCT_EL0 read is not a memory access, so neither a DMB
 * nor load-acquire/store-release orders it against `seq`.
 * - Writer: the installed clock makes the odd `seq` store complete before it samples: `dsb ish; isb; mrs
 *   cntpct_el0`. begin()'s fence is a DMB (`dmb ish`), which orders memory accesses only; a bare `mrs` such as
 *   get_ticks() (utils.h) may sample before other cores see the odd `seq`. A reader can then sample a later time,
 *   still see the old even `seq` twice and return a value that the next read undercuts: a negative DELIVERED delta
 *   when the frequency drops.
 * - Reader: the sample is taken before cppc_ctr_read's first `seq` load and ordered on both sides: `isb; mrs
 *   cntpct_el0; isb`, or `isb; mrs` followed by an address dependency of the later loads on the sampled value. The
 *   ISB before the MRS orders it after earlier instructions only; without the ISB or dependency after it, the
 *   sample may be taken after the `seq` loads (the load-acquire orders later accesses, not an earlier MRS), with the
 *   same result. */
#ifndef CPPC_CTR_H
#define CPPC_CTR_H

#include "types.h"
#include "cppc_model.h"

#define CPPC_CTR_READ_TRIES 8u   /* snapshots cppc_ctr_read takes before it gives up */

/* ref_rem, del_rem: thousandths of a count not yet in ref, del (< 1000). */
struct cppc_vctr { u32 seq; u32 lock; u64 last_ns, ref, del; u32 f_mhz, nominal_mhz; bool running; u32 ref_rem, del_rem; };
/* clock: NULL, or the time source writers call inside their critical section (cppc_ctr_set_clock). */
struct cppc_ctrs { struct cppc_vctr v[CPPC_MAX_CPUS]; u8 n; u64 (*clock)(void); };

/* n is clamped to CPPC_MAX_CPUS; nominal_mhz[i] and f_mhz[i] are CPU i's rates (a NULL array reads as 0 MHz).
 * All running, counters 0, last_ns = now_ns, no clock function. */
void cppc_ctr_init(struct cppc_ctrs *c, u8 n, const u32 *nominal_mhz, const u32 *f_mhz, u64 now_ns);  /* all running */
/* Installs (or with NULL removes) the writers' clock; call it before other cores use the block. */
void cppc_ctr_set_clock(struct cppc_ctrs *c, u64 (*clock_ns)(void));
/* Writers: a CPU at or above n, or a NULL block, is ignored. */
void cppc_ctr_wfi_enter(struct cppc_ctrs *c, u8 cpu, u64 now_ns);
void cppc_ctr_wfi_exit(struct cppc_ctrs *c, u8 cpu, u64 now_ns);
void cppc_ctr_set_freq(struct cppc_ctrs *c, u8 cpu, u32 f_mhz, u64 now_ns);
/* Lock-free reader: false (outputs untouched) for a bad argument or after CPPC_CTR_READ_TRIES unstable snapshots. */
bool cppc_ctr_read(const struct cppc_ctrs *c, u8 cpu, u64 now_ns, u64 *ref, u64 *del);  /* false after 8 unstable retries */

#endif
