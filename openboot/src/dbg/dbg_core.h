/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The debug-core runtime (spec 5.2): entry, polled loop, crash restart. */

#ifndef DBG_CORE_H
#define DBG_CORE_H

#include "dbg/dbg_mbox.h"
#include "types.h"

/* MPIDR_EL1 & 0xffffff of the debug core, 0 = none. In .data.smp_shared, so a core with the MMU
 * off reads what the main core wrote. */
extern u64 dbg_core_mpidr;
/* MPIDR_EL1 & 0xffffff as the debug core itself reads it, written and cleaned by dbg_core_entry; 0 before it ran. The ADT-derived
 * dbg_core_mpidr above is what the main core computed; this is the measured one the handoff publishes. */
extern u64 dbg_core_hw_mpidr;
/* &spin_table[dbg_cpu].flag, filled by dbg_prepare: no debug-core object references smp.c. */
extern volatile u32 *dbg_spin_flag;
/* &spin_table[dbg_cpu].mmu_ready, filled the same way: smp_online_count counts a core only with it set. */
extern volatile u64 *dbg_mmu_ready;

bool dbg_core_is_me(void);
void dbg_core_entry(void *stack) __attribute__((noreturn));
void dbg_runtime_init(u64 now);
void dbg_poll_once(u64 now);
void dbg_run(void) __attribute__((noreturn));

/* Also the frame dbg_vectors.S builds: keep the field order. */
struct dbg_crash_rec {
    u64 esr, elr, far, spsr, x[31], t;
    u32 count;
};

/* Stores the record at DBG_CRASH_OFF and bumps its count; returns the restart backoff in ms. */
u32 dbg_crash_record(const struct dbg_crash_rec *f, u64 now);

/* The main-core stall detector's state (spec 5.4 watchdog item 7). hb_changed_at is also the
 * heartbeat age the monitor and the mailbox timeout text report. */
struct dbg_stall {
    u64 last_hb, hb_changed_at;
    bool stalled;
};

/*
 * One call per poll with the mailbox's main_hb and main_stage. When main_hb has not changed for
 * thresh_ticks while the stage is MAINLOOP, or IN_UEFI with el2_resident (the EL2 layer's tick
 * keeps main_hb moving under a guest), it traces "main core stalled" once, and "main core
 * resumed" when main_hb moves again. Returns whether the main core is stalled now.
 */
bool dbg_stall_check(struct dbg_stall *s, u64 now, u64 main_hb, u32 stage, bool el2_resident, u64 thresh_ticks);

volatile struct dbg_mbox *dbg_mbox(void);

struct dbg_dwc3;
/* The debug core's controller, valid after dbg_runtime_init; and the DMA window it was given. */
struct dbg_dwc3 *dbg_usb(void);
/* The link's event log (dbg_usb_evlog.h): the DWC3 driver writes it, the main loop reads it (usb_ev.c). Valid from the start of the DBG region's use. */
struct dwc3_evlog;
struct dwc3_evlog *dbg_usb_evlog(void);
void *dbg_dma_window(void);

struct dbg_link;
struct dbg_link *dbg_link_state(void);

#endif
