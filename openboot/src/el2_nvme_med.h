/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The EL2 side of the vANS mediator: the trap on the 256 KiB window, the one lock, the guest accessor, the completion polls and
 * the proven shutdown. The pure mediator is nvme_med*.c; the hardware is nvme_hw_* of nvme.c.
 *
 * Lock order (outermost first): med_lock, then nvme_hw_lock (inside nvme_hw_submit/reap/rtkit_drain, each takes it itself), then el2_vm_vgic_lock
 * (inside el2_vgic_spi_line, called from the mediator's spi callback). Nothing takes them the other way round, and no trap or poll holds a
 * proxy or stage-2 lock. med_lock is never nested: no entry point below calls another one. EL2 runs with interrupts masked.
 * Every nvme_med_* call is under med_lock, and so is the sequence reap, free the tag, submit that the mediator makes inside one call.
 *
 * Exit paths of what this holds: the mediator owns the real ANS until the machine reset (plan "Exit paths"); el2_nvme_med_system_off is the
 * proven nvme_shutdown before a guest-requested reset or power off. The shadow pages are heap memory EL2 keeps for the boot.
 */

#ifndef EL2_NVME_MED_H
#define EL2_NVME_MED_H

#include "el2_guest.h"
#include "el2_vgic.h"
#include "nvme_med.h"
#include "types.h"

/* G2b run 2: the controller's DMA snoops the CPU caches (nvme-coh: snoop=1), so the guest maps its buffers cacheable. Handoff Cca and the pre-launch line. */
#define EL2_NVME_CCA 1u

/* uefi_launch, NVME_MED=1 and S1 up: guest RAM ranges, EL2 reservations. false (the mediator is off and the vANS window reads CSTS.CFS=1)
 * when the S1 record, the shadow pages or the cfg are not there. Prints the pre-launch lines; silences nvme.c and rtkit.c for the guest. */
bool el2_nvme_med_prepare(const struct med_range *ram, u32 n_ram, const struct med_range *resv, u32 n_resv);

/* The window check of the last prepare: true when it accepted the GPT (a no-write build's "ok (not enabled)" counts), else false with the reason
 * (the first failed rule of med_window_check, or "off" when the mediator is off, or "not prepared"). */
bool el2_nvme_med_window_ok(const char **reason);

/* Any vCPU. EL2_VGIC_NOT_MINE outside the window or for a load/store that cannot be decoded; EL2_VGIC_EMULATED once the register file answered and
 * ELR moved past the access; EL2_VGIC_GUEST_FAULT only for a stage-1 fault the guest owns. */
enum el2_vgic_abort_result el2_nvme_med_handle_dabort(struct el2_frame *f);

/* Every exit tail before ERET: one nvme_med_poll if a hardware tag is in flight and the lock is free (a busy lock means another core is polling). */
void el2_nvme_med_exit_poll(void);

/* A vCPU in guest_wfi with tags in flight: spin on nvme_med_poll until a completion or CNTPCT reaches deadline_ticks. true = a completion was
 * handled (the SPI may be pending for this vCPU). It reads memory and the counter; it never executes wfi. false at once with nothing in flight. */
bool el2_nvme_med_wfi_poll(u64 deadline_ticks);
bool el2_nvme_med_busy(void); /* a hardware tag is in flight (lock-free hint, refreshed after every locked call) */

/* Every vCPU's 10 ms tick: nvme_hw_rtkit_drain(); a latched nvme_hw_crashed() -> nvme_med_dead(); publishes the counters for `monitor nvme`.
 * Try-lock: a busy lock skips this tick. */
void el2_nvme_med_tick(void);

/* Every exit but an SError's, before its handler: forgets the real ANS access (breadcrumb) this core made in an earlier exit. */
void el2_nvme_med_exit_begin(void);
/* el2_guest_serr: an SError (EC 0x2f) on a core that did a real ANS access (nvme_hw_submit, nvme_hw_reap or the tick's mailbox drain; the breadcrumb is set only
 * there, not by a window trap the mediator answers itself) in its previous exit. The SOURCE of the SError is NOT established: it is asynchronous with ISS 0
 * (AET 0, architecturally uncontainable; Apple has no RAS record), and the access is only the last thing EL2 did on that core. Resuming the guest after it
 * (ELR is the next guest instruction) is a containment that is unproven on this SoC; the rule is one-shot, a second SError is FATAL. The mediator goes dead
 * (CFS=1, guest tags complete with an error), no poll, tick drain or shutdown touches the coprocessor afterwards (the polls test the flag under the lock), the
 * counter `serr` and the access (`last-hw=`) show in `monitor nvme`. false: not ours, the caller stays fatal. */
bool el2_nvme_med_serr(const struct el2_frame *f);
/* The FATAL dump: mediator state and the last trapped access. Best effort, no lock. */
void el2_nvme_med_dump(void);

/* PSCI SYSTEM_OFF/RESET/RESET2: the vANS goes dead (every guest tag completes with an error) and the proven nvme_shutdown runs once, before the reset. */
void el2_nvme_med_system_off(void);

#endif
