/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The EL2 side of the virtual xHCI: the trap on the 64 KiB window, the lock, the vinput page and prepare. The register file is
 * vxhci.c; the pump runs from every vCPU's tick.
 */

#ifndef EL2_VXHCI_H
#define EL2_VXHCI_H

#include "el2_guest.h"
#include "el2_vgic.h"
#include "types.h"

struct input_status;

/* main core, EL1 launch, before the clean: initialises the page and the model, publishes the page in the debug mailbox and
 * prints the one pre-jump `vxhci: window ...` line. keys is the input core's status page when it has one, else NULL. */
void el2_vxhci_prepare(u64 ram_base, u64 ram_size, struct input_status *keys);

/* Any vCPU. EL2_VGIC_NOT_MINE for anything outside the window (or not a decodable load/store); EL2_VGIC_EMULATED once the
 * register file answered and ELR moved past the access; EL2_VGIC_GUEST_FAULT only for a stage-1 fault the guest owns. */
enum el2_vgic_abort_result el2_vxhci_handle_dabort(struct el2_frame *f);

/* Any vCPU, after the vGIC accepted a guest write to its distributor (off into the GICD window): the irq_enable milestone. */
void el2_vxhci_gicd_write(u32 off, u32 size, u64 val);

/* Any vCPU, from its 10 ms tick: reads the key and inject rings into the keyboard and completes waiting interrupt-IN transfers.
 * Takes the lock with a try-lock and never spins: a busy lock counts pump_busy and returns; the next tick of any vCPU retries. */
void el2_vxhci_tick(void);

#endif
