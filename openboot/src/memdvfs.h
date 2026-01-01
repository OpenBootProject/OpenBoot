/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* MEMDVFS=1: memory/fabric DVFS of the T6050 from the AP side, the way macOS does it.
 *
 * The PMC resolves per-rail performance floors from voter words, but only from voters whose enable bit is set per
 * rail. iBoot leaves every enable bit 0, so the memory controller and the fabric stay at their boot state (about
 * 41 GB/s of STREAM bandwidth where macOS has 245). macOS sets the bits in ApplePMC::restorePMC
 * (_enableStaticVoterInterface, AppleT6050PMC::writeEnableRegister) and AppleCLPC then moves its floor word with the
 * load (0x24 -> 0x25 -> 0x26 seen under an all-thread memory load). Hardware runs pmc-voter-load1/pmc-voter-nopmp1
 * (2026-11-16): the floor 0x26 plus the DCS and SOC enables give 115.5 GB/s single-thread and 182 GB/s all-thread
 * with no PMP firmware, 245 GB/s with the PMP started.
 *
 *   memdvfs_boot: main core, once, before the guest launch. Writes the CLPC floor, then sets the PMP, CLPC and AP
 *                 voter bits on the DCS and SOC rails (the display rails and the RMBS enable are left alone).
 *   memdvfs_tick: any vCPU's tick (el2_work.c). Every 100 ms it counts the vCPUs that are running guest code (and how
 *                 many of them are P cores) and moves the floor: up at once, down one step at a time after a quiet
 *                 second. One busy vCPU alone gets the middle floor 0x25 on an M core and the busy floor 0x26 on a P core
 *                 (cpuperf-r2: macOS keeps the memory fast for one active P core; hardware: the single-thread triad at
 *                 0x26 equals macOS, 115.5 vs 113.8 GB/s, and a P core is the one that waits on memory most). Gate, one
 *                 compare-and-swap, no lock, no print, no wait.
 *   Cost of 0x26 over 0x25 (INFERRED: the memory nibble indexes the DCS ladder, ADT voltage-states2 605/670/740/805/805/880/945/1015 mV; nibble 5 -> 6):
 *                 the DCS rail goes 880 -> 945 mV (V^2 x 1.15 on that rail, plus the memory clock step); the SOC nibble is 2 in
 *                 every floor word, so the SOC rail (780 mV) does not move. It lasts only while a P vCPU is awake and one quiet
 *                 second after it (then 0x25, after another second 0x24): an idle machine is unchanged. The watts are not
 *                 measured (no power sensor read exists for the DCS rail).
 *   memdvfs_stop: the exit path. The tick stops moving the floor and it is left at the busy value (a guest driver
 *                 that owns the CLPC word takes over from there).
 * A build without MEMDVFS=1 has none of it. */
#ifndef MEMDVFS_H
#define MEMDVFS_H

#include "types.h"

#define MEMDVFS_PMC_CLPC_FLOOR 0x286704000ULL /* PMC base 0x286700000 + (CLPC voter 1 << 14): mem bits 3:0, soc bits 7:4 */
#define MEMDVFS_PMC_EN_DCS 0x286808000ULL     /* voter enables, rail 0 (DCS) */
#define MEMDVFS_PMC_EN_SOC 0x286808004ULL     /* voter enables, rail 1 (SOC) */
#define MEMDVFS_PMC_STATE_DCS 0x286806000ULL  /* resolved state, rail 0 (read only) */
#define MEMDVFS_PMC_STATE_SOC 0x286806004ULL
#define MEMDVFS_VOTERS 0x0bu                  /* bit 0 PMP, bit 1 CLPC, bit 3 AP */
#define MEMDVFS_FLOOR_IDLE 0x24u
#define MEMDVFS_FLOOR_MID 0x25u
#define MEMDVFS_FLOOR_BUSY 0x26u
#define MEMDVFS_PERIOD_MS 100u
#define MEMDVFS_HOLD_MS 1000u /* quiet time before each step down */

/* Pure policy: the level wanted for the vCPUs in guest code now (`running`) of which `p_running` are P cores: two or more vCPUs, or any
 * P vCPU, want 2 (busy); one M vCPU wants 1 (mid); none wants 0. */
u32 memdvfs_level_of(u32 running, u32 p_running);
/* Pure policy: the level (0 idle, 1 mid, 2 busy) after one evaluation. `want` is memdvfs_level_of (a count above 2 reads as 2); a higher
 * wanted level is taken at once, a lower one a step at a time once now_ms has reached *hold_ms. */
u32 memdvfs_step(u32 level, u32 want, u64 now_ms, u64 *hold_ms);
u32 memdvfs_floor_of(u32 level);

/* MEMDVFS_GPU (PERF.md section 10): GPU interrupts forwarded in one period at or above this count make the period busy */
#define MEMDVFS_GPU_IRQS 10u
/* Pure: the running count the policy sees, given the forwarded GPU interrupts of the period */
u32 memdvfs_gpu_running(u32 running, u32 gpu_irqs);
/* the forwarder's counter (el2_agx_fwd.c, MEMDVFS_GPU builds only) */
extern volatile u32 memdvfs_gpu_irq_count;

#if defined(MEMDVFS) && !defined(DBG_HOST)
void memdvfs_boot(void);
void memdvfs_tick(u64 now_ms);
void memdvfs_stop(void);
#else
#define memdvfs_boot() ((void)0)
#define memdvfs_tick(now_ms) ((void)0)
#define memdvfs_stop() ((void)0)
#endif

#endif
