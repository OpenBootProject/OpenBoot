/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Which physical cores the guest gets. Pure, so the host tests link it. */

#ifndef SMP_CFG_H
#define SMP_CFG_H

#include "types.h"

/* Number of vCPUs: the alive prefix [0, n) below the first held core (dbg_idx, svc_idx; -1 = none), capped by limit (<= 0 = no cap).
 * -1 when boot_idx != 0, cpu0 is dead or there is no alive table. The held cores (the debug core, the EL2 service core) are temporary:
 * they sit at the end of the numbering, so giving one to the guest later renumbers nothing. */
int smp_guest_cpus(int ncpus, int boot_idx, int dbg_idx, int svc_idx, const bool *alive, int limit);

/* The most vCPUs smp_guest_cpus can return before the cores are started: ncpus cores that exist, capped by limit (<= 0 = no cap).
 * uefi_prepare reserves the heap block of the vCPU structs for this many (the alive prefix below the held
 * cores can only be shorter), so nothing allocates after it. */
int smp_guest_cpus_bound(int ncpus, int limit);

/* dbgcore=give: whether the running debug core can be parked in its own slot and started again as a guest core. reserved = the core is still the reservation of this boot,
 * in_slot = it waits in its park slot for a go word (it was handed over by the previous image and this image has not started it, or a give parked it and has not started it
 * again), core_up = its monitor runs (mailbox DBG_STATE_STARTED/RUNNING), alive = its spin flag is up (smp_is_alive: what the real debug core raises; in a DBG_INLINE build a
 * reserved-but-never-started core is core_up without being alive), serror = its monitor published a recorded SError (mailbox serror_seen: the restarted core would unmask A in
 * exception_initialize and take the pending error). A core that was started from a previous image's slot is not in the slot any more: it runs this
 * image's monitor like a cold-started one, and the same park and start apply. */
enum smp_give {
    SMP_GIVE_OK,
    SMP_GIVE_NO_CORE, /* no reserved core: a DARK boot gave it to the guest already, or nobody reserved one */
    SMP_GIVE_IN_SLOT, /* parked and not started by this image: there is no monitor to quiesce and the slot is occupied, so the slot is not staged again */
    SMP_GIVE_NOT_UP,  /* the monitor does not run (its start failed, it is restarting, or DBG_INLINE never started it): nothing answers a quiesce, nothing can be told to park */
    SMP_GIVE_SERROR,  /* the monitor recorded an SError: restarting the core would take the pending error in exception_initialize (A unmasked) and reboot the machine */
};
enum smp_give smp_dbg_give_check(bool reserved, bool in_slot, bool core_up, bool alive, bool serror);
/* The refusal of a verdict, for the console (the core's number is the caller's); NULL for SMP_GIVE_OK. */
const char *smp_give_reason(enum smp_give v);

/* A cold start of a secondary (PMGR start, smp.c smp_start_cpu) enters at the core's RVBAR (cpu-impl-reg + 0: bits 47:12 the address, bit 0 the lock), which iBoot sets
 * before this image runs. MATCH: it is this image's vectors, start. WRITE: it differs and can be written (bit 0 clear, or a chip whose Apple registers are unlocked):
 * write the vectors, then start. REFUSE: it differs and is locked: the core would execute whatever lies there (a plain image sideloaded into a kernel-collection install
 * finds every RVBAR at the KC's __TEXT_EXEC page, object base + 0x194000, inside its own .rodata), so it is not started. */
enum smp_rvbar { SMP_RVBAR_MATCH, SMP_RVBAR_WRITE, SMP_RVBAR_REFUSE };
#define SMP_RVBAR_LOCK BIT(0)
#define SMP_RVBAR_ADDR GENMASK(47, 12)
enum smp_rvbar smp_rvbar_plan(u64 rvbar, u64 vectors, bool sysregs_unlocked);

#endif
