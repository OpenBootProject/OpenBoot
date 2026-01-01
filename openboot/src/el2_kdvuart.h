/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * KD_VUART=1: the EL2 side of the guest's virtual PL011 for Windows kernel debugging (kdvuart.h has the model and the data path). The window (KDV_BASE,
 * 4 KiB) lies above DRAM, stage 2 leaves it unmapped and every guest access faults to EL2, where the model answers it. The transport to the host is the
 * debug core's `kd` monitor command (dbg_mon.c), which reads and writes the page published in the mailbox (kd_vuart).
 * Shim reason: Windows has no serial path to this machine's debug link; exit path: a KDNET-class network debug transport on a native NIC driver.
 */
#ifndef EL2_KDVUART_H
#define EL2_KDVUART_H

#include "el2_guest.h"
#include "el2_vgic.h"
#include "types.h"

/* main core, EL1 launch, before the guest runs: initialises the page, publishes it in the debug mailbox, prints one `kdvuart: window ...` line. */
void el2_kdvuart_prepare(void);

/* Any vCPU. EL2_VGIC_NOT_MINE for anything outside the window (or not a decodable load/store); EL2_VGIC_EMULATED once the model answered and ELR moved
 * past the access; EL2_VGIC_GUEST_FAULT only for a stage-1 fault the guest owns. */
enum el2_vgic_abort_result el2_kdvuart_handle_dabort(struct el2_frame *f);

#endif
