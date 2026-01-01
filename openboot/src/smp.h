/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Portions derived from m1n1, MIT, see openboot/LICENSE.MIT */

#ifndef __SMP_H__
#define __SMP_H__

#include "smp_asm.h"
#include "types.h"
#include "utils.h"

extern u8 secondary_stacks[MAX_CPUS][SECONDARY_STACK_SIZE];
extern u8 secondary_stacks_el3[MAX_EL3_CPUS][SECONDARY_STACK_SIZE];
// start.S stores MPIDR_EL1 at [core | cluster << 4] when a core reaches the reset vector
extern u64 smp_probe_mbox[64];

void smp_secondary_entry(void);
void smp_secondary_prep_el3(void);

int smp_init(void);
void smp_start_secondaries(void);
int smp_stop_secondaries(bool deep_sleep);

#define smp_call0(i, f)          smp_call4(i, f, 0, 0, 0, 0)
#define smp_call1(i, f, a)       smp_call4(i, f, a, 0, 0, 0)
#define smp_call2(i, f, a, b)    smp_call4(i, f, a, b, 0, 0)
#define smp_call3(i, f, a, b, c) smp_call4(i, f, a, b, c, 0)

void smp_call4(int cpu, void *func, u64 arg0, u64 arg1, u64 arg2, u64 arg3);
/* Like smp_call4, but gives up after timeout_ms (false; the call stays posted and the cpu may still start it). False at once for the boot cpu
 * and for a cpu out of range. */
bool smp_call4_bounded(int cpu, void *func, u64 a0, u64 a1, u64 a2, u64 a3, u32 timeout_ms);
/* True when the cpu is in range and has no call posted or running. */
bool smp_cpu_idle(int cpu);
/* The call in the cpu's spin-table slot, posted or running, read and left in place (nothing is cleared). False when the slot holds none. The function is
 * read first and the arguments after a barrier, the order smp_post stores them in reversed, so arguments read for a function are that function's. */
bool smp_posted(int cpu, u64 *func, u64 *a0, u64 *a1);

u64 smp_wait(int cpu);

bool smp_is_alive(int cpu);
bool smp_cpu_mmu_ready(int cpu);
bool smp_cpu_valid(int cpu);
bool smp_cpu_reserved(int cpu);
int smp_dbg_cpu(void);
/* Gives the reserved debug core back to the guest's pool (a boot nobody debugs, dbg_core_wanted): clears the reservation, so smp_start_secondaries starts it
 * with the rest, and registers it with PSCI under its ADT MPIDR (the guest's table is rebuilt from the started cores at launch). Returns the cpu, or -1 when
 * none is reserved or the core waits in its park slot (smp_dbg_in_slot: it stays held). Before smp_start_secondaries; for the give, with the core parked
 * and its slot staged (sideload_park_debug_core), then smp_set_parked and smp_start_released. */
int smp_release_dbg(void);
/* The cpu smp_release_dbg gave away, -1 if none (the debug core's absence is a choice of this boot, not a failure). */
int smp_released_dbg(void);
/* True when a debug core exists that nobody started: the core smp_release_dbg gave away (no start was made for it, its spin-table flag is down, it does not wait in a park slot) or
 * one that is still reserved and in its reset state (DBG_CORE=keep, a dark boot). The condition for smp_reclaim_dbg. */
bool smp_dbg_core_startable(void);
/* The inverse of smp_release_dbg for such a core (a dark boot whose debug core is wanted after all, hold_ondemand.h): reserves a released core again, forgets the released cpu and
 * takes it out of the PSCI table; smp_start_reserved then starts it (dbg_prepare_late). A core that is still reserved is returned as it is. The cpu, or -1 when
 * smp_dbg_core_startable says no. */
int smp_reclaim_dbg(void);
/* dbgcore=give (all-cores test launches): start the core smp_release_dbg gave away, from its park slot when smp_set_parked named one; 0 when its spin-table flag is up.
 * The debug core's own flag and mmu_ready are cleared first (the core is parked, it no longer runs). */
int smp_start_released(int cpu);
/* True when cpu waits in its park slot for a go word: the previous image parked it and this image has not started it yet (a successful start clears it, so a core that
 * the previous image handed over and this image started is not "in the slot"), or the give parked it and has not started it again. smp_release_dbg refuses such a core. */
bool smp_dbg_in_slot(int cpu);
int smp_start_reserved(int cpu);
/* Clean and invalidate the file-backed image and the probe table to the point of coherency (smp_start_reserved does it first; a chainloaded image may be dirty in this core's caches). */
void smp_image_to_poc(void);
u64 smp_reserved_status(int cpu);
u64 smp_reserved_rvbar(int cpu);
void smp_set_parked(int cpu, u64 slot);
bool smp_secondaries_alive(void);
u32 *smp_spin_flag_ptr(int cpu);
u64 *smp_mmu_ready_ptr(int cpu);
u64 smp_cpu_mpidr(int cpu);
u32 smp_cpu_count(void);
u32 smp_online_count(void);
uint64_t smp_get_mpidr(int cpu);
u64 smp_get_release_addr(int cpu);
void smp_set_wfe_mode(bool new_mode);
void smp_send_ipi(int cpu);
void smp_ipi_ack(void);
void smp_post(int cpu, void *func, u64 arg0, u64 arg1);
void smp_target_done(void);

// PSCI glue (see psci_plat.c)
void smp_psci_register_all(void);
void smp_psci_register_guest(int guest_cpus);
int smp_psci_cpu_on(int index, u64 entry, u64 context_id);
void smp_psci_park_this_cpu(void) __attribute__((noreturn));

static inline int smp_id(void)
{
    if (in_el3())
        return mrs(TPIDR_EL3);
    else if (in_el2())
        return mrs(TPIDR_EL2);
    else
        return mrs(TPIDR_EL1);
}

extern int boot_cpu_idx;
#endif
